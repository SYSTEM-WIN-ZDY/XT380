#include "html.h"
#include "css_grid.h"

namespace litehtml
{
namespace
{
// Limits include nested math/var component tokens, not only track counts.
bool bounded_tokens(const css_token_vector& tokens, unsigned depth, unsigned& work)
{
    if (depth > 16) return false;
    for (const auto& token : tokens)
    {
        if (++work > 2048) return false;
        if (token.is_component_value() && !bounded_tokens(token.value, depth + 1, work)) return false;
    }
    return true;
}

bool bounded(const css_token_vector& tokens)
{
    unsigned work = 0;
    return bounded_tokens(tokens, 0, work);
}

bool finite(float value)
{
    return value == value && value >= -1e30f && value <= 1e30f;
}

bool integer(const css_token& token, int& value, bool positive)
{
    if (token.type != NUMBER || token.n.number_type != css_number_integer || !finite(token.n.number) ||
        token.n.number == 0 || token.n.number < (positive ? 1.0f : -float(grid_max_line)) ||
        token.n.number > grid_max_line) return false;
    value = int(token.n.number);
    return true;
}

bool breadth(const css_token& token, grid_breadth& result, bool allow_flex)
{
    grid_breadth value;
    const auto ident = token.ident();
    if (ident == "auto") value.kind = grid_breadth_auto;
    else if (ident == "min-content") value.kind = grid_breadth_min_content;
    else if (ident == "max-content") value.kind = grid_breadth_max_content;
    else if (token.type == DIMENSION && lowcase(token.unit) == "fr")
    {
        if (!allow_flex || !finite(token.n.number) || token.n.number < 0) return false;
        value.kind = grid_breadth_flex;
        value.factor = token.n.number;
    }
    else
    {
        if (!value.value.from_token(token, f_length_percentage | f_positive)) return false;
        value.kind = grid_breadth_length;
    }
    result = std::move(value);
    return true;
}

bool track(const css_token& token, grid_track& result)
{
    grid_track value;
    if (token.type == CV_FUNCTION && lowcase(token.name) == "minmax")
    {
        const auto& args = token.value;
        if (args.size() != 3 || args[1].type != COMMA ||
            !breadth(args[0], value.min, false) || !breadth(args[2], value.max, true)) return false;
    }
    else
    {
        if (!breadth(token, value.max, true)) return false;
        // A bare <flex> is minmax(auto, <flex>), not minmax(0, <flex>).
        if (value.max.kind != grid_breadth_flex) value.min = value.max;
    }
    result = std::move(value);
    return true;
}

bool fixed_size(const grid_track& value)
{
    // <fixed-size>: fixed breadth, or minmax with a fixed minimum/maximum.
    // A flexible minimum was already rejected by track(). Percentages remain
    // grammar-valid here; layout decides whether its containing size is definite.
    return value.min.kind == grid_breadth_length || value.max.kind == grid_breadth_length;
}

bool gap(const css_token& token, css_length& result)
{
    if (token.ident() == "normal") { result = 0; return true; }
    return result.from_token(token, f_length_percentage | f_positive);
}
}

bool parse_grid_track_list(const css_token_vector& tokens, grid_track_list& result)
{
    if (!bounded(tokens) || tokens.empty()) return false;
    grid_track_list value;
    if (tokens.size() == 1 && tokens[0].ident() == "none") { result = value; return true; }
    for (const auto& token : tokens)
    {
        if (token.type == CV_FUNCTION && lowcase(token.name) == "repeat")
        {
            const auto& args = token.value;
            if (args.size() < 3 || args[1].type != COMMA) return false;
            grid_track_vector pattern;
            for (size_t i = 2; i < args.size(); ++i)
            {
                grid_track item;
                if (pattern.size() == grid_max_tracks || !track(args[i], item)) return false;
                pattern.push_back(std::move(item));
            }
            int count = 1;
            const auto ident = args[0].ident();
            if (ident == "auto-fill" || ident == "auto-fit")
            {
                if (value.auto_repeat != grid_repeat_none) return false;
                value.auto_repeat = ident == "auto-fill" ? grid_repeat_auto_fill : grid_repeat_auto_fit;
                value.repeat_start = value.tracks.size();
                value.repeat_length = pattern.size();
            }
            else if (!integer(args[0], count, true)) return false;
            if (pattern.size() > (grid_max_tracks - value.tracks.size()) / unsigned(count)) return false;
            for (int i = 0; i < count; ++i) value.tracks.insert(value.tracks.end(), pattern.begin(), pattern.end());
        }
        else
        {
            grid_track item;
            if (value.tracks.size() == grid_max_tracks || !track(token, item)) return false;
            value.tracks.push_back(std::move(item));
        }
    }
    if (value.auto_repeat != grid_repeat_none)
        for (const auto& item : value.tracks) if (!fixed_size(item)) return false;
    result = std::move(value);
    return true;
}

bool parse_grid_auto_tracks(const css_token_vector& tokens, grid_track_vector& result)
{
    if (!bounded(tokens) || tokens.empty() || tokens.size() > grid_max_tracks) return false;
    grid_track_vector value;
    for (const auto& token : tokens)
    {
        grid_track item;
        if (!track(token, item)) return false;
        value.push_back(std::move(item));
    }
    result = std::move(value);
    return true;
}

bool parse_grid_line(const css_token_vector& tokens, grid_line& result)
{
    if (tokens.empty() || tokens.size() > 2) return false;
    grid_line value;
    if (tokens.size() == 1)
    {
        if (tokens[0].ident() == "auto") { result = value; return true; }
        if (!integer(tokens[0], value.value, false)) return false;
        value.kind = grid_line_number;
    }
    else
    {
        const bool span_first = tokens[0].ident() == "span";
        if (!span_first && tokens[1].ident() != "span") return false;
        if (!integer(tokens[span_first ? 1 : 0], value.value, true)) return false;
        value.kind = grid_line_span;
    }
    result = value;
    return true;
}

bool parse_grid_placement(const css_token_vector& tokens, grid_line result[2])
{
    if (!bounded(tokens)) return false;
    size_t slash = tokens.size();
    for (size_t i = 0; i < tokens.size(); ++i)
        if (tokens[i].ch == '/') { if (slash != tokens.size()) return false; slash = i; }
    grid_line value[2];
    if (!parse_grid_line(css_token_vector(tokens.begin(), tokens.begin() + slash), value[0])) return false;
    if (slash != tokens.size() &&
        !parse_grid_line(css_token_vector(tokens.begin() + slash + 1, tokens.end()), value[1])) return false;
    result[0] = value[0]; result[1] = value[1];
    return true;
}

bool parse_grid_gap(const css_token_vector& tokens, css_length result[2])
{
    if (!bounded(tokens) || tokens.empty() || tokens.size() > 2) return false;
    css_length value[2];
    if (!gap(tokens[0], value[0])) return false;
    if (tokens.size() == 1) value[1] = value[0];
    else if (!gap(tokens[1], value[1])) return false;
    result[0] = value[0]; result[1] = value[1];
    return true;
}

bool parse_grid_flow(const css_token_vector& tokens, grid_auto_flow& result)
{
    if (tokens.empty() || tokens.size() > 2) return false;
    int value = grid_flow_row;
    bool axis = false, dense = false;
    for (const auto& token : tokens)
    {
        const auto ident = token.ident();
        if (ident == "dense" && !dense) { dense = true; value |= grid_flow_dense; }
        else if ((ident == "row" || ident == "column") && !axis)
        {
            axis = true;
            if (ident == "column") value |= grid_flow_column;
        }
        else return false;
    }
    result = grid_auto_flow(value);
    return true;
}

bool parse_grid_alignment(const css_token_vector& tokens, grid_alignment& result, bool allow_auto)
{
    if (tokens.size() != 1) return false;
    const auto ident = tokens[0].ident();
    if (ident == "auto" && allow_auto) result = grid_align_auto;
    else if (ident == "normal") result = grid_align_normal;
    else if (ident == "stretch") result = grid_align_stretch;
    else if (ident == "start" || ident == "flex-start" || ident == "self-start") result = grid_align_start;
    else if (ident == "end" || ident == "flex-end" || ident == "self-end") result = grid_align_end;
    else if (ident == "center") result = grid_align_center;
    else return false;
    return true;
}
}
