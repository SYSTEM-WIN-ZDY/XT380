#include "render_grid.h"
#include "css_grid.h"
#include "document.h"
#include "html_tag.h"
#include <algorithm>
#include <array>
#include <limits>
#include <new>
#include <vector>

namespace litehtml
{
namespace
{
constexpr unsigned max_items = 4096;
constexpr unsigned max_cell_tests = 1024 * 1024;
constexpr unsigned max_render_calls = 32768;
constexpr pixel_t max_measure = 16384;
constexpr pixel_t max_coordinate = 10000000;

bool finite_size(pixel_t value)
{
    return value == value && value >= 0 && value <= max_coordinate;
}

struct layout_budget
{
    unsigned depth = 0, cell_tests = 0, render_calls = 0;
};

thread_local layout_budget *active_budget = nullptr;

struct budget_scope
{
    layout_budget local;
    bool owner;
    budget_scope() : owner(active_budget == nullptr)
    {
        if (owner) active_budget = &local;
        ++active_budget->depth;
    }
    ~budget_scope()
    {
        --active_budget->depth;
        if (owner) active_budget = nullptr;
    }
};

bool out_of_flow(const std::shared_ptr<render_item> &item)
{
    return item->css().get_position() == element_position_absolute ||
           item->css().get_position() == element_position_fixed;
}

struct item_axis
{
    int start = 0, span = 1;
    bool definite = false;
};

bool resolve_axis(const grid_line &first, const grid_line &last, int explicit_tracks, item_axis &result)
{
    auto line_number = [explicit_tracks](const grid_line &line) {
        return line.value > 0 ? line.value - 1 : explicit_tracks + line.value + 1;
    };
    auto valid = [](const grid_line &line) {
        return line.kind == grid_line_auto ||
               (line.kind == grid_line_number && line.value != 0 && line.value >= -256 && line.value <= 256) ||
               (line.kind == grid_line_span && line.value > 0 && line.value <= 256);
    };
    if (!valid(first) || !valid(last)) return false;
    if (first.kind == grid_line_number && last.kind == grid_line_number)
    {
        int start = line_number(first), end = line_number(last);
        if (end < start) std::swap(start, end);
        result.start = start;
        result.span = std::max(1, end - start);
        result.definite = true;
    }
    else if (first.kind == grid_line_number)
    {
        result.start = line_number(first);
        result.span = last.kind == grid_line_span ? last.value : 1;
        result.definite = true;
    }
    else if (last.kind == grid_line_number)
    {
        result.span = first.kind == grid_line_span ? first.value : 1;
        result.start = line_number(last) - result.span;
        result.definite = true;
    }
    else
    {
        result.span = first.kind == grid_line_span ? first.value : last.kind == grid_line_span ? last.value : 1;
    }
    return result.span <= static_cast<int>(grid_max_tracks);
}

struct grid_item
{
    std::shared_ptr<render_item> element;
    item_axis column, row;
    pixel_t minimum = 0, maximum = 0, natural_height = 0;
};

struct track_state
{
    grid_track definition;
    pixel_t base = 0, limit = max_coordinate, position = 0;
    bool auto_fit = false, collapsed = false, has_following = false;
};

pixel_t resolve_length(const grid_breadth &breadth, pixel_t reference, bool definite)
{
    if (breadth.kind != grid_breadth_length) return 0;
    if (!definite && (breadth.value.units() == css_units_percentage || breadth.value.is_expression())) return 0;
    const pixel_t value = breadth.value.calc_percent(reference);
    return finite_size(value) ? value : 0;
}

pixel_t repeat_basis(const grid_track &track, pixel_t reference)
{
    const auto &breadth = track.max.kind == grid_breadth_length ? track.max : track.min;
    return std::max<pixel_t>(1, resolve_length(breadth, reference, true));
}

bool expand_tracks(const grid_track_list &list, pixel_t reference, bool definite, pixel_t gap,
                   std::vector<track_state> &result)
{
    if (list.tracks.size() > grid_max_tracks) return false;
    if (list.auto_repeat == grid_repeat_none)
    {
        for (const auto &track : list.tracks) result.push_back({track});
        return true;
    }
    const auto begin = list.repeat_start, count = list.repeat_length;
    if (!count || begin > list.tracks.size() || count > list.tracks.size() - begin) return false;
    pixel_t fixed = 0, pattern = 0;
    for (std::size_t i = 0; i < list.tracks.size(); ++i)
    {
        const auto basis = repeat_basis(list.tracks[i], reference);
        if (i >= begin && i < begin + count) pattern += basis;
        else fixed += basis;
    }
    const std::size_t fixed_count = list.tracks.size() - count;
    const unsigned maximum = static_cast<unsigned>((grid_max_tracks - fixed_count) / count);
    unsigned repeats = 1;
    if (definite && maximum > 1)
    {
        const double numerator = reference - fixed - (static_cast<double>(fixed_count) - 1) * gap;
        const double denominator = pattern + count * gap;
        const double value = denominator > 0 ? numerator / denominator : 1;
        if (value >= maximum) repeats = maximum;
        else if (value > 1) repeats = static_cast<unsigned>(value);
    }
    for (std::size_t i = 0; i < list.tracks.size(); ++i)
    {
        if (i == begin)
        {
            for (unsigned repetition = 0; repetition < repeats; ++repetition)
                for (std::size_t j = 0; j < count; ++j)
                {
                    track_state state {list.tracks[begin + j]};
                    state.auto_fit = list.auto_repeat == grid_repeat_auto_fit;
                    result.push_back(state);
                }
            i += count - 1;
        }
        else result.push_back({list.tracks[i]});
    }
    return result.size() <= grid_max_tracks;
}

// Occupancy uses bounded logical coordinates, including tracks prepended by a
// negative grid line. A shared work counter also bounds pathological dense scans.
struct placement
{
    std::vector<unsigned char> cells = std::vector<unsigned char>(grid_max_tracks * grid_max_tracks);
    int min_column = 0, min_row = 0, end_column = 0, end_row = 0;

    bool within(const grid_item &item) const
    {
        return item.column.start >= min_column && item.row.start >= min_row &&
               item.column.start + item.column.span - min_column <= static_cast<int>(grid_max_tracks) &&
               item.row.start + item.row.span - min_row <= static_cast<int>(grid_max_tracks);
    }

    bool fits(const grid_item &item)
    {
        if (!within(item)) return false;
        for (int row = item.row.start; row < item.row.start + item.row.span; ++row)
            for (int column = item.column.start; column < item.column.start + item.column.span; ++column)
            {
                if (++active_budget->cell_tests > max_cell_tests) return false;
                if (cells[(row - min_row) * grid_max_tracks + column - min_column]) return false;
            }
        return true;
    }

    bool mark(const grid_item &item)
    {
        if (!within(item)) return false;
        for (int row = item.row.start; row < item.row.start + item.row.span; ++row)
            for (int column = item.column.start; column < item.column.start + item.column.span; ++column)
            {
                if (++active_budget->cell_tests > max_cell_tests) return false;
                cells[(row - min_row) * grid_max_tracks + column - min_column] = 1;
            }
        end_column = std::max(end_column, item.column.start + item.column.span);
        end_row = std::max(end_row, item.row.start + item.row.span);
        return true;
    }
};

bool place_items(std::vector<grid_item> &items, int columns, int rows, grid_auto_flow flow, placement &occupied)
{
    occupied.end_column = columns;
    occupied.end_row = rows;
    for (const auto &item : items)
    {
        if (item.column.definite) occupied.min_column = std::min(occupied.min_column, item.column.start);
        if (item.row.definite) occupied.min_row = std::min(occupied.min_row, item.row.start);
    }
    for (const auto &item : items)
        if (item.column.definite && item.row.definite && !occupied.mark(item)) return false;
    const bool column_flow = (flow & grid_flow_column) != 0;
    const bool dense = (flow & grid_flow_dense) != 0;
    auto major = [column_flow](grid_item &item) -> item_axis & { return column_flow ? item.column : item.row; };
    auto minor = [column_flow](grid_item &item) -> item_axis & { return column_flow ? item.row : item.column; };
    int &major_end = column_flow ? occupied.end_column : occupied.end_row;
    int &minor_end = column_flow ? occupied.end_row : occupied.end_column;
    const int major_begin = column_flow ? occupied.min_column : occupied.min_row;
    const int minor_begin = column_flow ? occupied.min_row : occupied.min_column;

    // Place items fixed in the major axis before those that advance the cursor.
    std::array<int, grid_max_tracks> locked_cursor;
    locked_cursor.fill(minor_begin);
    for (auto &item : items)
    {
        auto &a = major(item), &b = minor(item);
        if (!a.definite || b.definite) continue;
        b.start = minor_begin;
        if (!dense)
            for (int i = a.start; i < a.start + a.span; ++i)
            {
                if (i - major_begin >= static_cast<int>(grid_max_tracks)) return false;
                b.start = std::max(b.start, locked_cursor[i - major_begin]);
            }
        while (!occupied.fits(item))
        {
            if (++b.start + b.span - minor_begin > static_cast<int>(grid_max_tracks) ||
                active_budget->cell_tests > max_cell_tests) return false;
        }
        if (!occupied.mark(item)) return false;
        for (int i = a.start; i < a.start + a.span; ++i)
            locked_cursor[i - major_begin] = b.start + b.span;
    }
    for (auto &item : items)
    {
        const auto &b = minor(item);
        if (b.definite) minor_end = std::max(minor_end, b.start + b.span);
        else minor_end = std::max(minor_end, minor_begin + b.span);
    }
    minor_end = std::max(minor_end, minor_begin + 1);
    int cursor_major = major_begin, cursor_minor = minor_begin;
    for (auto &item : items)
    {
        auto &a = major(item), &b = minor(item);
        if (a.definite) continue;
        if (dense) { cursor_major = major_begin; cursor_minor = minor_begin; }
        if (b.definite)
        {
            if (!dense && b.start < cursor_minor) ++cursor_major;
            a.start = cursor_major;
            while (!occupied.fits(item))
            {
                if (++a.start + a.span - major_begin > static_cast<int>(grid_max_tracks) ||
                    active_budget->cell_tests > max_cell_tests) return false;
            }
            cursor_major = a.start;
            cursor_minor = b.start;
        }
        else
        {
            a.start = cursor_major;
            b.start = cursor_minor;
            for (;;)
            {
                if (b.start + b.span > minor_end)
                {
                    b.start = minor_begin;
                    ++a.start;
                }
                if (a.start + a.span - major_begin > static_cast<int>(grid_max_tracks)) return false;
                if (occupied.fits(item)) break;
                ++b.start;
                if (active_budget->cell_tests > max_cell_tests) return false;
            }
            cursor_major = a.start;
            cursor_minor = b.start;
        }
        if (!occupied.mark(item)) return false;
    }
    major_end = std::max(major_end, major_begin + 1);
    return occupied.end_column - occupied.min_column <= static_cast<int>(grid_max_tracks) &&
           occupied.end_row - occupied.min_row <= static_cast<int>(grid_max_tracks);
}

bool add_implicit(std::vector<track_state> &tracks, const grid_track_vector &pattern, int begin, int end)
{
    const int explicit_count = static_cast<int>(tracks.size());
    if (end < begin || end - begin > static_cast<int>(grid_max_tracks)) return false;
    std::vector<track_state> result;
    result.reserve(end - begin);
    for (int index = begin; index < end; ++index)
    {
        if (index >= 0 && index < explicit_count) result.push_back(tracks[index]);
        else if (pattern.empty()) result.push_back({{}});
        else
        {
            const int count = static_cast<int>(pattern.size());
            const int logical = index < 0 ? (index % count + count) % count : (index - explicit_count) % count;
            result.push_back({pattern[logical]});
        }
    }
    tracks = std::move(result);
    return true;
}

pixel_t gutter(const std::vector<track_state> &tracks, std::size_t index, pixel_t gap)
{
    // Gutters adjoining a run of collapsed auto-fit tracks overlap into one
    // gutter between the nearest surviving tracks, with no exterior gutter.
    return !tracks[index].collapsed && tracks[index].has_following ? gap : 0;
}

pixel_t span_size(const std::vector<track_state> &tracks, int start, int span, pixel_t gap)
{
    pixel_t result = 0;
    for (int i = start; i < start + span; ++i)
    {
        result += tracks[i].base;
        if (i + 1 < start + span) result += gutter(tracks, i, gap);
    }
    return result;
}

bool intrinsic(grid_breadth_kind kind)
{
    return kind == grid_breadth_auto || kind == grid_breadth_min_content || kind == grid_breadth_max_content;
}

// Increase eligible tracks equally while respecting fixed growth limits. At most
// one track is frozen per iteration, so spanning content cannot create a cycle.
void distribute(std::vector<track_state> &tracks, int start, int span, pixel_t needed, bool maximum)
{
    for (int iteration = 0; needed > 0.01f && iteration <= span; ++iteration)
    {
        unsigned eligible = 0;
        for (int i = start; i < start + span; ++i)
            if (!tracks[i].collapsed && intrinsic(maximum ? tracks[i].definition.max.kind : tracks[i].definition.min.kind) &&
                tracks[i].base + 0.01f < tracks[i].limit) ++eligible;
        if (!eligible) break;
        const pixel_t share = needed / eligible;
        pixel_t used = 0;
        for (int i = start; i < start + span; ++i)
        {
            auto &track = tracks[i];
            if (track.collapsed || !intrinsic(maximum ? track.definition.max.kind : track.definition.min.kind)) continue;
            const pixel_t amount = std::max<pixel_t>(0, std::min(share, track.limit - track.base));
            track.base += amount;
            used += amount;
        }
        if (used <= 0) break;
        needed -= used;
    }
}

pixel_t size_tracks(std::vector<track_state> &tracks, const std::vector<grid_item> &items, bool horizontal,
                    pixel_t available, bool definite, pixel_t gap)
{
    for (auto &track : tracks)
    {
        if (track.collapsed) { track.base = track.limit = 0; continue; }
        // Cyclic track percentages participate in intrinsic sizing as auto;
        // a numeric zero would incorrectly suppress their content contribution.
        if (!definite)
        {
            for (auto *breadth : {&track.definition.min, &track.definition.max})
                if (breadth->kind == grid_breadth_length &&
                    (breadth->value.units() == css_units_percentage || breadth->value.is_expression()))
                    breadth->kind = grid_breadth_auto;
        }
        track.base = resolve_length(track.definition.min, available, definite);
        track.limit = track.definition.max.kind == grid_breadth_length ?
            std::max(track.base, resolve_length(track.definition.max, available, definite)) : max_coordinate;
    }
    // Process shorter spans first, then distribute each contribution only among
    // intrinsic tracks. minmax(0,1fr) deliberately has a zero, nonintrinsic minimum.
    for (unsigned span = 1; span <= tracks.size(); ++span)
        for (const auto &item : items)
        {
            const auto &axis = horizontal ? item.column : item.row;
            if (axis.span != static_cast<int>(span)) continue;
            const pixel_t minimum = horizontal ? item.minimum : item.natural_height;
            const pixel_t maximum = horizontal ? item.maximum : item.natural_height;
            pixel_t wanted = 0;
            bool spans_flexible = false;
            for (int i = axis.start; i < axis.start + axis.span; ++i)
                if (tracks[i].definition.max.kind == grid_breadth_flex) spans_flexible = true;
            for (int i = axis.start; i < axis.start + axis.span; ++i)
            {
                const auto kind = tracks[i].definition.min.kind;
                pixel_t contribution = kind == grid_breadth_max_content ? maximum : minimum;
                if (horizontal && kind == grid_breadth_auto)
                {
                    const auto &minimum_width = item.element->css().get_min_width();
                    if (!minimum_width.is_predefined())
                        contribution = minimum_width.units() == css_units_percentage || minimum_width.is_expression() ? 0 :
                            std::max<pixel_t>(0, minimum_width.calc_percent(available) + item.element->render_offset_width());
                    else if (axis.span > 1 && spans_flexible) contribution = 0;
                }
                if (intrinsic(kind)) wanted = std::max(wanted, contribution);
            }
            distribute(tracks, axis.start, axis.span, wanted - span_size(tracks, axis.start, axis.span, gap), false);
        }
    pixel_t total = 0;
    for (std::size_t i = 0; i < tracks.size(); ++i) total += tracks[i].base + gutter(tracks, i, gap);

    // Collect intrinsic growth targets before spending available space. Growing
    // tracks one item at a time would give earlier DOM items all the free space
    // (two identical auto columns could become 72px/28px instead of 50px/50px).
    auto maximum_tracks = tracks;
    for (const auto &item : items)
    {
        const auto &axis = horizontal ? item.column : item.row;
        const pixel_t wanted = horizontal ? item.maximum : item.natural_height;
        const pixel_t extra = wanted - span_size(maximum_tracks, axis.start, axis.span, gap);
        distribute(maximum_tracks, axis.start, axis.span, extra, true);
    }
    if (!definite)
    {
        tracks = std::move(maximum_tracks);
    }
    else
    {
        pixel_t remaining = std::max<pixel_t>(0, available - total);
        for (unsigned iteration = 0; remaining > 0.01f && iteration <= tracks.size(); ++iteration)
        {
            unsigned eligible = 0;
            for (std::size_t i = 0; i < tracks.size(); ++i)
                if (maximum_tracks[i].base > tracks[i].base + 0.01f) ++eligible;
            if (!eligible) break;
            const pixel_t share = remaining / eligible;
            pixel_t used = 0;
            for (std::size_t i = 0; i < tracks.size(); ++i)
            {
                const pixel_t amount = std::max<pixel_t>(0, std::min(share, maximum_tracks[i].base - tracks[i].base));
                tracks[i].base += amount;
                used += amount;
            }
            if (used <= 0) break;
            remaining -= used;
        }
    }
    if (definite)
    {
        std::vector<unsigned char> frozen(tracks.size());
        for (unsigned iteration = 0; iteration <= tracks.size(); ++iteration)
        {
            double factors = 0;
            pixel_t remaining = available;
            for (std::size_t i = 0; i < tracks.size(); ++i)
            {
                const auto &track = tracks[i];
                remaining -= gutter(tracks, i, gap);
                if (!track.collapsed && track.definition.max.kind == grid_breadth_flex && !frozen[i])
                    factors += std::max(0.0f, track.definition.max.factor);
                else remaining -= track.base;
            }
            if (factors <= 0) break;
            const pixel_t fraction = std::max<pixel_t>(0, remaining / std::max(1.0, factors));
            bool changed = false;
            for (std::size_t i = 0; i < tracks.size(); ++i)
                if (!tracks[i].collapsed && tracks[i].definition.max.kind == grid_breadth_flex && !frozen[i] &&
                    tracks[i].base > fraction * tracks[i].definition.max.factor)
                { frozen[i] = 1; changed = true; }
            if (changed) continue;
            for (std::size_t i = 0; i < tracks.size(); ++i)
                if (!tracks[i].collapsed && tracks[i].definition.max.kind == grid_breadth_flex && !frozen[i])
                    tracks[i].base = std::max(tracks[i].base, fraction * tracks[i].definition.max.factor);
            break;
        }
    }
    else
    {
        pixel_t fraction = 0;
        for (const auto &track : tracks)
            if (!track.collapsed && track.definition.max.kind == grid_breadth_flex && track.definition.max.factor > 0)
                fraction = std::max(fraction, track.base / std::max(1.0f, track.definition.max.factor));
        for (const auto &item : items)
        {
            const auto &axis = horizontal ? item.column : item.row;
            double factors = 0;
            pixel_t fixed = 0;
            for (int i = axis.start; i < axis.start + axis.span; ++i)
            {
                if (tracks[i].definition.max.kind == grid_breadth_flex) factors += tracks[i].definition.max.factor;
                else fixed += tracks[i].base;
                if (i + 1 < axis.start + axis.span) fixed += gutter(tracks, i, gap);
            }
            if (factors > 0)
                fraction = std::max<pixel_t>(fraction, ((horizontal ? item.maximum : item.natural_height) - fixed) /
                                                      std::max(1.0, factors));
        }
        for (auto &track : tracks)
            if (!track.collapsed && track.definition.max.kind == grid_breadth_flex)
                track.base = std::max(track.base, fraction * track.definition.max.factor);
    }
    total = 0;
    unsigned stretch = 0;
    for (std::size_t i = 0; i < tracks.size(); ++i)
    {
        total += tracks[i].base + gutter(tracks, i, gap);
        if (!tracks[i].collapsed && tracks[i].definition.max.kind == grid_breadth_auto) ++stretch;
    }
    if (definite && stretch && total < available)
    {
        const pixel_t extra = (available - total) / stretch;
        for (auto &track : tracks)
            if (!track.collapsed && track.definition.max.kind == grid_breadth_auto) track.base += extra;
        total = available;
    }
    pixel_t position = 0;
    for (std::size_t i = 0; i < tracks.size(); ++i)
    {
        tracks[i].position = position;
        position += tracks[i].base + gutter(tracks, i, gap);
    }
    return total;
}

bool render_child(const std::shared_ptr<render_item> &child, const containing_block_context &context,
                  formatting_context *formatting, pixel_t &result)
{
    if (++active_budget->render_calls > max_render_calls) return false;
    result = child->render(0, 0, context, formatting);
    return finite_size(child->width()) && finite_size(child->height()) && finite_size(std::max<pixel_t>(0, result));
}

void collapse_empty(std::vector<track_state> &tracks, const std::vector<grid_item> &items, bool horizontal)
{
    for (std::size_t i = 0; i < tracks.size(); ++i)
    {
        if (!tracks[i].auto_fit) continue;
        tracks[i].collapsed = true;
        for (const auto &item : items)
        {
            const auto &axis = horizontal ? item.column : item.row;
            if (i >= static_cast<unsigned>(axis.start) && i < static_cast<unsigned>(axis.start + axis.span))
            { tracks[i].collapsed = false; break; }
        }
    }
    bool following = false;
    for (auto it = tracks.rbegin(); it != tracks.rend(); ++it)
    {
        it->has_following = following;
        if (!it->collapsed) following = true;
    }
}

grid_alignment effective_alignment(grid_alignment value, grid_alignment inherited, bool replaced)
{
    if (value == grid_align_auto) value = inherited;
    if (value == grid_align_auto || value == grid_align_normal) return replaced ? grid_align_start : grid_align_stretch;
    return value;
}

pixel_t alignment_offset(grid_alignment align, pixel_t free)
{
    if (align == grid_align_end) return free;
    if (align == grid_align_center) return free / 2;
    return 0;
}
} // namespace

pixel_t render_item_grid::_render(pixel_t x, pixel_t y, const containing_block_context &context,
                                  formatting_context *formatting, bool second_pass)
{
    // calculate_containing_block_context intentionally starts a fresh size mode.
    // Retain whether this call measures intrinsic content for the grid algorithm.
    const bool previous = m_intrinsic_probe;
    m_intrinsic_probe = (context.size_mode & containing_block_context::size_mode_content) != 0;
    const pixel_t result = render_item_block::_render(x, y, context, formatting, second_pass);
    m_intrinsic_probe = previous;
    return result;
}

pixel_t render_item_grid::render_fallback(const containing_block_context &self_size, formatting_context *fmt_ctx)
{
    pixel_t y = 0, width = 0;
    for (const auto &child : m_children)
    {
        if (child->css().get_display() == display_none) continue;
        const pixel_t result = child->render(0, out_of_flow(child) ? 0 : y, self_size, fmt_ctx);
        if (!out_of_flow(child)) { y += child->height(); width = std::max(width, result); }
    }
    m_pos.height = y;
    return width;
}

pixel_t render_item_grid::_render_content(pixel_t, pixel_t, bool, const containing_block_context &self_size,
                                          formatting_context *fmt_ctx)
{
    budget_scope scope;
    if (active_budget->depth > 64 || !finite_size(self_size.render_width)) return render_fallback(self_size, fmt_ctx);
    try
    {
        // Painting and hit testing traverse m_children. Rebuild its stable
        // order from the original render children, keeping DOM identities and
        // equal-order document order even after a later style change.
        m_children.assign(m_source_children.begin(), m_source_children.end());
        m_children.sort([](const std::shared_ptr<render_item> &left, const std::shared_ptr<render_item> &right) {
            const int left_order = out_of_flow(left) ? 0 : left->css().get_order();
            const int right_order = out_of_flow(right) ? 0 : right->css().get_order();
            return left_order < right_order;
        });
        const bool definite_width = !m_intrinsic_probe || self_size.width.type != containing_block_context::cbc_value_type_auto;
        const bool definite_height = self_size.height.type != containing_block_context::cbc_value_type_auto;
        const pixel_t available_width = std::max<pixel_t>(0, self_size.render_width);
        const pixel_t available_height = definite_height ? std::max<pixel_t>(0, self_size.height - box_sizing_height()) : 0;
        const auto gap_value = [](const css_length &length, pixel_t reference, bool definite) {
            if (!definite && (length.units() == css_units_percentage || length.is_expression())) return pixel_t(0);
            const auto value = length.calc_percent(reference);
            return finite_size(value) ? value : pixel_t(0);
        };
        const pixel_t column_gap = gap_value(css().get_column_gap(), available_width, definite_width);
        const pixel_t row_gap = gap_value(css().get_row_gap(), available_height, definite_height);
        std::vector<track_state> columns, rows;
        if (!expand_tracks(css().get_grid_template_columns(), available_width, definite_width, column_gap, columns) ||
            !expand_tracks(css().get_grid_template_rows(), available_height, definite_height, row_gap, rows))
            return render_fallback(self_size, fmt_ctx);
        std::vector<grid_item> items;
        for (const auto &child : m_children)
        {
            if (child->css().get_display() == display_none) continue;
            if (out_of_flow(child)) { child->render(0, 0, self_size, fmt_ctx); continue; }
            if (items.size() == max_items) return render_fallback(self_size, fmt_ctx);
            grid_item item;
            item.element = child;
            if (!resolve_axis(child->css().get_grid_column_start(), child->css().get_grid_column_end(), columns.size(), item.column) ||
                !resolve_axis(child->css().get_grid_row_start(), child->css().get_grid_row_end(), rows.size(), item.row))
                return render_fallback(self_size, fmt_ctx);
            items.push_back(item);
        }
        std::stable_sort(items.begin(), items.end(), [](const grid_item &left, const grid_item &right) {
            return left.element->css().get_order() < right.element->css().get_order();
        });
        placement occupied;
        if (!place_items(items, columns.size(), rows.size(), css().get_grid_auto_flow(), occupied) ||
            !add_implicit(columns, css().get_grid_auto_columns(), occupied.min_column, occupied.end_column) ||
            !add_implicit(rows, css().get_grid_auto_rows(), occupied.min_row, occupied.end_row))
            return render_fallback(self_size, fmt_ctx);
        for (auto &item : items)
        {
            item.column.start -= occupied.min_column;
            item.row.start -= occupied.min_row;
        }
        collapse_empty(columns, items, true);
        collapse_empty(rows, items, false);
        for (auto &item : items)
        {
            auto &child = item.element;
            child->calc_outlines(available_width);
            // During an intrinsic probe, avoid recursively probing every nested
            // grid twice again. One constrained measurement gives a bounded
            // conservative contribution until its final width is known.
            const bool probing = m_intrinsic_probe;
            const pixel_t probe_width = probing && available_width >= max_measure ?
                std::max(available_width, max_measure) : 0;
            auto minimum_context = self_size.new_width(probe_width, containing_block_context::size_mode_content);
            minimum_context.percentage_width_override = {0, containing_block_context::cbc_value_type_absolute};
            minimum_context.height.type = containing_block_context::cbc_value_type_auto;
            if (!render_child(child, minimum_context, fmt_ctx, item.minimum)) return render_fallback(self_size, fmt_ctx);
            item.minimum = std::max<pixel_t>(0, item.minimum);
            item.maximum = item.minimum;
            if (!probing)
            {
                auto maximum_context = self_size.new_width(std::max(available_width, max_measure),
                                                           containing_block_context::size_mode_content);
                maximum_context.percentage_width_override = {0, containing_block_context::cbc_value_type_absolute};
                maximum_context.height.type = containing_block_context::cbc_value_type_auto;
                if (!render_child(child, maximum_context, fmt_ctx, item.maximum)) return render_fallback(self_size, fmt_ctx);
                item.maximum = std::max(item.minimum, item.maximum);
            }
        }
        const pixel_t width = size_tracks(columns, items, true, available_width, definite_width, column_gap);
        for (auto &item : items)
        {
            auto &child = item.element;
            const pixel_t area_width = span_size(columns, item.column.start, item.column.span, column_gap);
            const auto align = effective_alignment(child->css().get_grid_justify_self(), css().get_grid_justify_items(),
                                                    child->src_el()->is_replaced());
            child->calc_outlines(area_width);
            const bool stretch = align == grid_align_stretch && child->css().get_width().is_predefined() &&
                !child->css().get_margins().left.is_predefined() && !child->css().get_margins().right.is_predefined();
            const bool shrink_to_fit = !stretch && child->css().get_width().is_predefined() &&
                                       !child->src_el()->is_replaced();
            const pixel_t content_width = stretch ? area_width :
                std::max(item.minimum, std::min(area_width, item.maximum));
            auto context = self_size.new_width(area_width,
                stretch || shrink_to_fit ? containing_block_context::size_mode_exact_width : 0);
            if (stretch || shrink_to_fit)
                context.exact_width_override = {std::max<pixel_t>(0, content_width - child->content_offset_width() +
                    child->box_sizing_width()), containing_block_context::cbc_value_type_absolute};
            context.height.value = 0;
            context.height.type = containing_block_context::cbc_value_type_auto;
            pixel_t ignored;
            if (!render_child(child, context, fmt_ctx, ignored)) return render_fallback(self_size, fmt_ctx);
            item.natural_height = child->height();
        }
        const pixel_t height = size_tracks(rows, items, false, available_height, definite_height, row_gap);
        if (!finite_size(width) || !finite_size(height)) return render_fallback(self_size, fmt_ctx);
        for (auto &item : items)
        {
            auto &child = item.element;
            const pixel_t area_width = span_size(columns, item.column.start, item.column.span, column_gap);
            const pixel_t area_height = span_size(rows, item.row.start, item.row.span, row_gap);
            const auto horizontal = effective_alignment(child->css().get_grid_justify_self(), css().get_grid_justify_items(), child->src_el()->is_replaced());
            const auto vertical = effective_alignment(child->css().get_grid_align_self(), css().get_grid_align_items(), child->src_el()->is_replaced());
            const auto &margins = child->css().get_margins();
            const bool stretch_height = vertical == grid_align_stretch && child->css().get_height().is_predefined() &&
                !margins.top.is_predefined() && !margins.bottom.is_predefined();
            const auto &css_height = child->css().get_height();
            const bool percentage_height = !css_height.is_predefined() &&
                (css_height.units() == css_units_percentage || css_height.is_expression());
            if (stretch_height || percentage_height)
            {
                auto context = self_size.new_width_height(area_width, area_height,
                    containing_block_context::size_mode_exact_width |
                    (stretch_height ? containing_block_context::size_mode_exact_height : 0));
                context.exact_width_override = {child->pos().width + child->box_sizing_width(),
                    containing_block_context::cbc_value_type_absolute};
                context.height.type = containing_block_context::cbc_value_type_absolute;
                if (stretch_height)
                    context.exact_height_override = {std::max<pixel_t>(0, area_height - child->content_offset_height() +
                        child->box_sizing_height()), containing_block_context::cbc_value_type_absolute};
                pixel_t ignored;
                if (!render_child(child, context, fmt_ctx, ignored)) return render_fallback(self_size, fmt_ctx);
            }
            auto &used_margins = child->get_margins();
            const pixel_t free_x = std::max<pixel_t>(0, area_width - child->width());
            const pixel_t free_y = std::max<pixel_t>(0, area_height - child->height());
            const unsigned auto_x = margins.left.is_predefined() + margins.right.is_predefined();
            const unsigned auto_y = margins.top.is_predefined() + margins.bottom.is_predefined();
            if (auto_x)
            {
                if (margins.left.is_predefined()) used_margins.left = free_x / auto_x;
                if (margins.right.is_predefined()) used_margins.right = free_x / auto_x;
            }
            if (auto_y)
            {
                if (margins.top.is_predefined()) used_margins.top = free_y / auto_y;
                if (margins.bottom.is_predefined()) used_margins.bottom = free_y / auto_y;
            }
            child->pos().x = columns[item.column.start].position + child->content_offset_left() +
                (auto_x ? 0 : alignment_offset(horizontal, area_width - child->width()));
            child->pos().y = rows[item.row.start].position + child->content_offset_top() +
                (auto_y ? 0 : alignment_offset(vertical, area_height - child->height()));
        }
        m_pos.height = height;
        return width;
    }
    catch (const std::bad_alloc &)
    {
        return render_fallback(self_size, fmt_ctx);
    }
}

std::shared_ptr<render_item> render_item_grid::init()
{
    src_el()->add_render(shared_from_this());
    decltype(m_children) initialized, text;
    auto flush_text = [&]() {
        if (text.empty()) return;
        while (!text.empty() && text.back()->src_el()->is_white_space()) text.pop_back();
        if (!text.empty())
        {
            auto anonymous = std::make_shared<render_item_block>(std::make_shared<html_tag>(src_el()));
            for (const auto &child : text) anonymous->add_child(child);
            anonymous->parent(shared_from_this());
            initialized.push_back(anonymous->init());
        }
        text.clear();
    };
    for (const auto &child : m_children)
    {
        if (child->css().get_display() == display_inline_text)
        {
            if (!text.empty() || !child->src_el()->is_white_space()) text.push_back(child);
        }
        else
        {
            flush_text();
            child->parent(shared_from_this());
            initialized.push_back(child->init());
        }
    }
    flush_text();
    m_children = std::move(initialized);
    m_source_children.assign(m_children.begin(), m_children.end());
    return shared_from_this();
}

pixel_t render_item_grid::get_first_baseline()
{
    for (const auto &child : m_children)
        if (!out_of_flow(child) && child->css().get_display() != display_none)
            return content_offset_top() + child->top() + child->get_first_baseline();
    return height();
}

pixel_t render_item_grid::get_last_baseline()
{
    for (auto it = m_children.rbegin(); it != m_children.rend(); ++it)
        if (!out_of_flow(*it) && (*it)->css().get_display() != display_none)
            return content_offset_top() + (*it)->top() + (*it)->get_last_baseline();
    return height();
}
}
