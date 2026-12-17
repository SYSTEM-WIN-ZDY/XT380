#include "el_script.h"
#include "document.h"


litehtml::el_script::el_script(const std::shared_ptr<document>& doc) : html_tag(doc)
{

}

void litehtml::el_script::parse_attributes()
{
	//TODO: pass script text to document container
}

bool litehtml::el_script::appendChild(const element::ptr &el)
{
	if (!el) return false;
	return html_tag::appendChild(el);
}

litehtml::string_id litehtml::el_script::tag() const
{
	return _script_;
}

const char* litehtml::el_script::get_tagName() const
{
	return "script";
}
