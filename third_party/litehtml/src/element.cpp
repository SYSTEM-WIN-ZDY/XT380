#include "html.h"
#include "element.h"
#include "document.h"
#include "render_item.h"
#include "render_flex.h"
#include "render_grid.h"
#include "render_inline.h"
#include "render_table.h"
#include "el_before_after.h"
#include "el_text.h"
#include "el_space.h"
#include "document_container.h"

namespace litehtml
{

namespace
{
// Text content remains one DOM node. Only layout tokens are split, using the
// same word/CJK/space policy as parsed HTML. Limits cover the whole render-tree
// construction; oversized text falls back to its existing single-leaf layout.
constexpr unsigned max_text_render_parts = 50000;
constexpr size_t max_text_render_bytes = 4 * 1024 * 1024;

struct text_render_scope
{
    unsigned& depth;
    text_render_scope(unsigned& depth_, unsigned& parts, size_t& bytes) : depth(depth_)
    {
        if (!depth++) { parts = 0; bytes = 0; }
    }
    ~text_render_scope() { --depth; }
};

bool append_text_runs(const element::ptr& source, const std::shared_ptr<render_item>& parent,
                      unsigned& text_render_parts, size_t& text_render_bytes)
{
    const auto text = std::dynamic_pointer_cast<el_text>(source);
    if (!text || text->is_space() || text->data().empty()) return false;
    // Preserved whitespace has separate tab/newline semantics. Keep its
    // existing single-leaf representation; this path mirrors normal/nowrap
    // HTML tokenization and does not normalize literal preformatted content.
    if (text->css().get_white_space() != white_space_normal && text->css().get_white_space() != white_space_nowrap)
        return false;
    const auto& data = text->data();
    const bool spacing = data.find_first_of(" \t\r\n\f") != string::npos;
    const bool unicode = data.size() > 3 && std::any_of(data.begin(), data.end(),
        [](unsigned char value) { return value >= 0x80; });
    if ((!spacing && !unicode) || text_render_parts >= max_text_render_parts ||
        data.size() > max_text_render_bytes - text_render_bytes) return false;
    text_render_bytes += data.size();
    struct part { string text; bool space; };
    vector<part> parts;
    bool overflow = false;
    auto save = [&](const char* value, bool space)
    {
        if (!value || !*value) return;
        if (parts.size() >= max_text_render_parts - text_render_parts) { overflow = true; return; }
        parts.push_back({value, space});
    };
    source->get_document()->container()->split_text(data.c_str(),
        [&](const char* word) { save(word, false); }, [&](const char* space) { save(space, true); });
    if (overflow) { text_render_parts = max_text_render_parts; return false; }
    if (parts.empty() || (parts.size() == 1 && !parts[0].space)) return false;
    text_render_parts += static_cast<unsigned>(parts.size());
    for (const auto& part : parts)
    {
        element::ptr token;
        if (part.space) token = std::make_shared<el_space>(part.text.c_str(), source->get_document());
        else token = std::make_shared<el_text>(part.text.c_str(), source->get_document());
        token->parent(source->parent());
        token->compute_styles(false);
        auto run = token->create_render_item(parent);
        if (run)
        {
            source->add_render(run);
            parent->add_child(run);
        }
    }
    return true;
}
}

#define LITEHTML_EMPTY_FUNC			{}
#define LITEHTML_RETURN_FUNC(ret)	{return ret;}

element::element(const document::ptr& doc) : m_doc(doc)
{
}

position element::get_placement() const
{
    position result;
    bool first = true;
    for (const auto& entry : m_renders)
    {
        const auto renderer = entry.lock();
        if (!renderer || renderer->skip()) continue;
        const auto box = renderer->get_placement();
        if (first) { result = box; first = false; }
        else
        {
            const auto left = std::min(result.left(), box.left());
            const auto top = std::min(result.top(), box.top());
            const auto right = std::max(result.right(), box.right());
            const auto bottom = std::max(result.bottom(), box.bottom());
            result = position(left, top, right - left, bottom - top);
        }
    }
    return result;
}

bool element::is_inline() const
{
	if(	css().get_display() == display_inline ||
		   css().get_display() == display_inline_table ||
		   css().get_display() == display_inline_block ||
		   css().get_display() == display_inline_text ||
		   css().get_display() == display_inline_flex ||
		   css().get_display() == display_inline_grid)
	{
		return true;
	}
	return false;
}

bool element::is_inline_box() const
{
	if(	css().get_display() == display_inline_table ||
		   css().get_display() == display_inline_block ||
		   css().get_display() == display_inline_flex ||
		   css().get_display() == display_inline_grid)
	{
		return true;
	}
	return false;
}

bool element::is_ancestor(const ptr &el) const
{
	element::ptr el_parent = parent();
	while(el_parent && el_parent != el)
	{
		el_parent = el_parent->parent();
	}
	if(el_parent)
	{
		return true;
	}
	return false;
}

bool element::is_table_skip() const
{
	return is_space() || is_comment() || css().get_display() == display_none;
}

string element::dump_get_name()
{
	return "element";
}

std::vector<std::tuple<string, string>> element::dump_get_attrs()
{
	return m_css.dump_get_attrs();
}

void element::dump(dumper& cout)
{
	cout.begin_node(dump_get_name());

	auto attrs = dump_get_attrs();
	if(!attrs.empty())
	{
		cout.begin_attrs_group("attributes");
		for (const auto &attr: attrs)
		{
			cout.add_attr(std::get<0>(attr), std::get<1>(attr));
		}
		cout.end_attrs_group();
	}

	if(!m_children.empty())
	{
		cout.begin_attrs_group("children");
		for (const auto &el: m_children)
		{
			el->dump(cout);
		}
		cout.end_attrs_group();
	}

	cout.end_node();
}

std::shared_ptr<render_item> element::create_render_item(const std::shared_ptr<render_item>& parent_ri)
{
    const auto doc = get_document();
    text_render_scope text_scope(doc->m_text_render_depth, doc->m_text_render_parts, doc->m_text_render_bytes);
	std::shared_ptr<render_item> ret;

	if(css().get_display() == display_table_column ||
	   css().get_display() == display_table_column_group ||
	   css().get_display() == display_table_footer_group ||
	   css().get_display() == display_table_header_group ||
	   css().get_display() == display_table_row_group)
	{
		ret = std::make_shared<render_item_table_part>(shared_from_this());
	} else if(css().get_display() == display_table_row)
	{
		ret = std::make_shared<render_item_table_row>(shared_from_this());
	} else if(css().get_display() == display_block ||
				css().get_display() == display_table_cell ||
				css().get_display() == display_table_caption ||
				css().get_display() == display_list_item ||
				css().get_display() == display_inline_block)
	{
		ret = std::make_shared<render_item_block>(shared_from_this());
	} else if(css().get_display() == display_table || css().get_display() == display_inline_table)
	{
		ret = std::make_shared<render_item_table>(shared_from_this());
	} else if(css().get_display() == display_inline || css().get_display() == display_inline_text)
	{
		ret = std::make_shared<render_item_inline>(shared_from_this());
	} else if(css().get_display() == display_flex || css().get_display() == display_inline_flex)
	{
		ret = std::make_shared<render_item_flex>(shared_from_this());
	} else if(css().get_display() == display_grid || css().get_display() == display_inline_grid)
	{
		ret = std::make_shared<render_item_grid>(shared_from_this());
	}
	if(ret)
	{
		if (css().get_display() == display_table ||
			css().get_display() == display_inline_table ||
			css().get_display() == display_table_caption ||
			css().get_display() == display_table_cell ||
			css().get_display() == display_table_column ||
			css().get_display() == display_table_column_group ||
			css().get_display() == display_table_footer_group ||
			css().get_display() == display_table_header_group ||
			css().get_display() == display_table_row ||
			css().get_display() == display_table_row_group)
		{
			get_document()->add_tabular(ret);
		}

        ret->parent(parent_ri);
        const string tag = get_tagName();
        const bool raw_text = tag == "script" || tag == "style" || tag == "textarea" || tag == "title";
		for(const auto& el : m_children)
		{
            if (!raw_text && !is_replaced() && append_text_runs(el, ret, doc->m_text_render_parts, doc->m_text_render_bytes)) continue;
			auto ri = el->create_render_item(ret);
			if(ri)
			{
				ret->add_child(ri);
			}
		}
	}
	return ret;
}

bool element::requires_styles_update()
{
	for (const auto& used_style : m_used_styles)
	{
		if(used_style->m_selector->is_media_valid())
		{
			int res = select(*(used_style->m_selector), true);
			if( (res == select_no_match && used_style->m_used) || (res == select_match && !used_style->m_used) )
			{
				return true;
			}
		}
	}
	return false;
}

void element::add_render(const std::shared_ptr<render_item>& ri)
{
	m_renders.push_back(ri);
}

bool element::find_styles_changes( position::vector& redraw_boxes)
{
	if(css().get_display() == display_inline_text)
	{
		return false;
	}

	bool ret = false;

	if(requires_styles_update())
	{
		auto fetch_boxes = [&](const std::shared_ptr<element>& el)
			{
				for(const auto& weak_ri : el->m_renders)
				{
					auto ri = weak_ri.lock();
					if(ri)
					{
						position::vector boxes;
						ri->get_rendering_boxes(boxes);
						for (auto &box: boxes)
						{
							redraw_boxes.push_back(box);
						}
					}
				}
			};
		fetch_boxes(shared_from_this());
		for (auto& el : m_children)
		{
			fetch_boxes(el);
		}

		refresh_styles();
		compute_styles();
		ret = true;
	}
	for (auto& el : m_children)
	{
		if(el->find_styles_changes(redraw_boxes))
		{
			ret = true;
		}
	}
	return ret;
}

element::ptr element::_add_before_after(int type, const style& /*style*/)
{
	element::ptr el;
	if(type == 0)
	{
		el = std::make_shared<el_before>(get_document());
		m_children.insert(m_children.begin(), el);
	} else
	{
		el = std::make_shared<el_after>(get_document());
		m_children.insert(m_children.end(), el);
	}
	el->parent(shared_from_this());
	return el;
}

bool element::is_block_formatting_context() const
{
	if(m_css.get_display() == display_block)
	{
		auto par = parent();
		if(par && (par->css().get_display() == display_inline_flex || par->css().get_display() == display_flex ||
			par->css().get_display() == display_grid || par->css().get_display() == display_inline_grid))
		{
			return true;
		}
	}
	if(	m_css.get_display() == display_inline_block ||
		   m_css.get_display() == display_table_cell ||
		   m_css.get_display() == display_inline_flex ||
		   m_css.get_display() == display_flex ||
		   m_css.get_display() == display_grid ||
		   m_css.get_display() == display_inline_grid ||
		   m_css.get_display() == display_table_caption ||
		   is_root() ||
		   m_css.get_float() != float_none ||
		   m_css.get_position() == element_position_absolute ||
		   m_css.get_position() == element_position_fixed ||
		   m_css.get_overflow() > overflow_visible)
	{
		return true;
	}
	return false;
}

litehtml::string litehtml::element::get_counter_value(const string& counter_name)
{
	std::map<string_id, int>::iterator i;
	if (find_counter(_id(counter_name), i))
	{
		return std::to_string(i->second);
	}
	return "0";
}

string litehtml::element::get_counters_value(const string_vector& parameters)
{
	string result;
	if (parameters.size() >= 2) {
		const string_id counter_name_id = _id(parameters[0]);
		string delims = parameters[1];
		litehtml::trim(delims, "\"'");

		string_vector values;

		element::ptr current = shared_from_this();
		while (current != nullptr)
		{
			auto map_iterator = current->m_counter_values.find(counter_name_id);
			if (map_iterator != current->m_counter_values.end()) {
				values.push_back(std::to_string(map_iterator->second));
			}
			current = current->parent();
		}
		if (values.empty()) {
			// if no counter is found, instance one with value '0'
			shared_from_this()->m_counter_values[counter_name_id] = 0;
			result = "0";
		}
		else {
			std::reverse(values.begin(), values.end());
			litehtml::join_string(result, values, delims);
		}
	}
	return result;
}


bool litehtml::element::find_counter(const string_id& counter_name_id, std::map<string_id, int>::iterator& map_iterator) {
	element::ptr current = shared_from_this();

	while (current != nullptr)
	{
		map_iterator = current->m_counter_values.find(counter_name_id);
		if (map_iterator != current->m_counter_values.end()) {
			return true;
		}

		// on each level, search previous siblings too
		std::vector<element::ptr> siblings = current->get_siblings_before();
		std::reverse(siblings.begin(), siblings.end());
		for (const element::ptr& sibling : siblings) {
			map_iterator = sibling->m_counter_values.find(counter_name_id);
			if (map_iterator != sibling->m_counter_values.end()) {
				return true;
			}
		}
		current = current->parent();
	}

	return false;
}

std::vector<element::ptr> litehtml::element::get_siblings_before() const
{
	std::vector<element::ptr> siblings;
	if (parent() != nullptr) {
		for (const element::ptr& sybling : parent()->children()) {
			if (sybling == shared_from_this()) {
				break;
			}
			siblings.push_back(sybling);
		}
	}
	return siblings;
}


void litehtml::element::parse_counter_tokens(const string_vector& tokens, const int default_value, std::function<void(const string_id&, const int)> handler) const {
	int pos = 0;
	while (pos < (int) tokens.size()) {
		const string& name = tokens[pos];
		int value = default_value;
		if (pos < (int) tokens.size() - 1 && litehtml::is_number(tokens[pos + 1], false)) {
			value = atoi(tokens[pos + 1].c_str());
			pos += 2;
		}
		else {
			pos += 1;
		}
		handler(_id(name), value);
	}
}

void litehtml::element::increment_counter(const string_id& counter_name_id, const int increment)
{
	std::map<string_id, int>::iterator i;
	if (find_counter(counter_name_id, i)) {
		i->second = i->second + increment;
	}
	else {
		// if counter is not found, initialize one on this element
		m_counter_values[counter_name_id] = increment;
	}
}

void litehtml::element::reset_counter(const string_id& counter_name_id, const int value)
{
	m_counter_values[counter_name_id] = value;
}

pixel_t litehtml::element::v_scroll(pixel_t dy) const
{
	if(m_renders.empty())
		return 0;
	auto ri_el = m_renders.front().lock();
	if(!ri_el)
		return 0;
	return ri_el->v_scroll(dy);
}

pixel_t litehtml::element::h_scroll(pixel_t dx) const
{
	if(m_renders.empty())
		return 0;
	auto ri_el = m_renders.front().lock();
	if(!ri_el)
		return 0;
	return ri_el->h_scroll(dx);
}

void litehtml::element::run_on_renderers(const std::function<bool(const std::shared_ptr<render_item>&)>& func)
{
	for(const auto& weak_ri : m_renders)
	{
		auto ri = weak_ri.lock();
		if(ri)
		{
			if(!func(ri))
			{
				break;
			}
		}
	}
}

const background* element::get_background(bool /*own_only*/)						LITEHTML_RETURN_FUNC(nullptr)
void element::add_style( const style& /*style*/)									LITEHTML_EMPTY_FUNC
void element::select_all(const css_selector& /*selector*/, elements_list& /*res*/)	LITEHTML_EMPTY_FUNC
elements_list element::select_all(const css_selector& /*selector*/)					LITEHTML_RETURN_FUNC(elements_list())
elements_list element::select_all(const string& /*selector*/)						LITEHTML_RETURN_FUNC(elements_list())
element::ptr element::select_one( const css_selector& /*selector*/ )				LITEHTML_RETURN_FUNC(nullptr)
element::ptr element::select_one( const string& /*selector*/ )						LITEHTML_RETURN_FUNC(nullptr)
element::ptr element::find_adjacent_sibling(const element::ptr& /*el*/, const css_selector& /*selector*/, bool /*apply_pseudo*/ /*= true*/, bool* /*is_pseudo*/ /*= 0*/) LITEHTML_RETURN_FUNC(nullptr)
element::ptr element::find_sibling(const element::ptr& /*el*/, const css_selector& /*selector*/, bool /*apply_pseudo*/ /*= true*/, bool* /*is_pseudo*/ /*= 0*/) LITEHTML_RETURN_FUNC(nullptr)
bool element::is_nth_last_child(const element::ptr& /*el*/, int /*num*/, int /*off*/, bool /*of_type*/, const css_selector::vector& /*selector_list*/) const LITEHTML_RETURN_FUNC(false)
bool element::is_nth_child(const element::ptr&, int /*num*/, int /*off*/, bool /*of_type*/, const css_selector::vector& /*selector_list*/) const LITEHTML_RETURN_FUNC(false)
bool element::is_only_child(const element::ptr& /*el*/, bool /*of_type*/) const		LITEHTML_RETURN_FUNC(false)
void element::get_content_size( size& /*sz*/, pixel_t /*max_width*/ )				LITEHTML_EMPTY_FUNC
bool element::appendChild(const ptr &/*el*/)										LITEHTML_RETURN_FUNC(false)
bool element::removeChild(const ptr &/*el*/)										LITEHTML_RETURN_FUNC(false)
void element::clearRecursive()
{
    for (const auto &child : m_children)
    {
        child->clearRecursive();
        child->parent(nullptr);
    }
    m_children.clear();
}
string_id element::id() const														LITEHTML_RETURN_FUNC(empty_id)
string_id element::tag() const														LITEHTML_RETURN_FUNC(empty_id)
const char* element::get_tagName() const											LITEHTML_RETURN_FUNC("")
void element::set_tagName( const char* /*tag*/ )									LITEHTML_EMPTY_FUNC
void element::set_data( const char* /*data*/ )										LITEHTML_EMPTY_FUNC
void element::set_attr( const char* /*name*/, const char* /*val*/ )					LITEHTML_EMPTY_FUNC
void element::apply_stylesheet( const litehtml::css& /*stylesheet*/ )				LITEHTML_EMPTY_FUNC
void element::refresh_styles()														LITEHTML_EMPTY_FUNC
void element::on_click()															LITEHTML_EMPTY_FUNC
void element::compute_styles( bool /*recursive*/ )									LITEHTML_EMPTY_FUNC
const char* element::get_attr( const char* /*name*/, const char* def /*= 0*/ ) const LITEHTML_RETURN_FUNC(def)
bool element::is_white_space() const												LITEHTML_RETURN_FUNC(false)
bool element::is_space() const														LITEHTML_RETURN_FUNC(false)
bool element::is_comment() const													LITEHTML_RETURN_FUNC(false)
bool element::is_body() const														LITEHTML_RETURN_FUNC(false)
bool element::is_break() const														LITEHTML_RETURN_FUNC(false)
bool element::is_text() const														LITEHTML_RETURN_FUNC(false)

bool element::on_mouse_over()														LITEHTML_RETURN_FUNC(false)
bool element::on_mouse_leave()														LITEHTML_RETURN_FUNC(false)
bool element::on_lbutton_down()														LITEHTML_RETURN_FUNC(false)
bool element::on_lbutton_up(const bool /*is_click*/)								LITEHTML_RETURN_FUNC(false)
bool element::set_pseudo_class( string_id /*cls*/, bool /*add*/ )					LITEHTML_RETURN_FUNC(false)
bool element::set_class( const char* /*pclass*/, bool /*add*/ )						LITEHTML_RETURN_FUNC(false)
bool element::is_replaced() const													LITEHTML_RETURN_FUNC(false)
void element::draw(uint_ptr /*hdc*/, pixel_t /*x*/, pixel_t /*y*/, const position */*clip*/, const std::shared_ptr<render_item> &/*ri*/) LITEHTML_EMPTY_FUNC
void element::draw_background(uint_ptr /*hdc*/, pixel_t /*x*/, pixel_t /*y*/, const position */*clip*/, const std::shared_ptr<render_item> &/*ri*/) LITEHTML_EMPTY_FUNC
void element::get_text( string& /*text*/ ) const									LITEHTML_EMPTY_FUNC
void element::parse_attributes()													LITEHTML_EMPTY_FUNC
int	element::select(const css_selector::vector& /*selector_list*/, bool /*apply_pseudo*/) LITEHTML_RETURN_FUNC(select_no_match)
int element::select(const string& /*selector*/)										LITEHTML_RETURN_FUNC(select_no_match)
int element::select(const css_selector& /*selector*/, bool /*apply_pseudo*/)		LITEHTML_RETURN_FUNC(select_no_match)
int element::select(const css_element_selector& /*selector*/, bool /*apply_pseudo*/) LITEHTML_RETURN_FUNC(select_no_match)
element::ptr element::find_ancestor(const css_selector& /*selector*/, bool /*apply_pseudo*/, bool* /*is_pseudo*/) LITEHTML_RETURN_FUNC(nullptr)

} // namespace litehtml

// XJ380: reset selector ownership before reparsing a mutated live DOM.
void litehtml::element::reset_styles()
{
    m_renders.clear();
    m_used_styles.clear();
    for (const auto &child : m_children) child->reset_styles();
}

void litehtml::element::remove_attr(const char *)
{
}
