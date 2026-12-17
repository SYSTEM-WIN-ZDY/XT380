#include "html.h"
#include "css_length.h"
#include <limits>

namespace litehtml
{

// The tree is immutable and shared by specified/computed style copies. No
// document, font, or viewport reference survives unit conversion.
struct css_math_expression
{
	enum operation { literal, add, subtract, multiply, divide, minimum, maximum, clamp };
	enum category { number, length, percentage, length_percentage };
	using ptr = std::shared_ptr<const css_math_expression>;
	operation op = literal;
	category type = number;
	float value = 0;
	css_units unit = css_units_none;
	bool percentages = false;
	vector<ptr> arguments;
};

namespace
{
using expression = css_math_expression;
using expr_ptr = expression::ptr;
constexpr unsigned max_math_nodes = 256;
constexpr unsigned max_math_depth = 32;
// Keep resolved math finite and within the renderer's signed coordinate range.
constexpr double max_math_coordinate = 1000000000.0;

bool finite_number(double value)
{
	return value == value && value <= std::numeric_limits<float>::max() &&
		value >= -std::numeric_limits<float>::max();
}

bool combine_types(expression::category left, expression::category right, expression::category& result)
{
	if (left == right) { result = left; return true; }
	if (left == expression::number || right == expression::number) return false;
	result = expression::length_percentage;
	return true;
}

bool evaluate_expression(const expr_ptr& node, pixel_t base, const css_length::unit_converter& converter,
	double& result)
{
	if (node->op == expression::literal)
	{
		if (node->unit == css_units_percentage) result = double(base) * node->value / 100;
		else if (node->unit != css_units_none && converter) result = converter(node->value, node->unit);
		else result = node->value;
		return finite_number(result);
	}
	double first;
	if (!evaluate_expression(node->arguments[0], base, converter, first)) return false;
	if (node->op == expression::minimum || node->op == expression::maximum)
	{
		result = first;
		for (size_t i = 1; i < node->arguments.size(); ++i)
		{
			double value;
			if (!evaluate_expression(node->arguments[i], base, converter, value)) return false;
			result = node->op == expression::minimum ? std::min(result, value) : std::max(result, value);
		}
		return true;
	}
	double second;
	if (!evaluate_expression(node->arguments[1], base, converter, second)) return false;
	switch (node->op)
	{
	case expression::add: result = first + second; break;
	case expression::subtract: result = first - second; break;
	case expression::multiply: result = first * second; break;
	case expression::divide:
		if (second == 0) return false;
		result = first / second;
		break;
	case expression::clamp:
	{
		double third;
		if (!evaluate_expression(node->arguments[2], base, converter, third)) return false;
		result = std::max(first, std::min(second, third));
		break;
	}
	default: return false;
	}
	return finite_number(result);
}

float finish_math(double value, int options)
{
	value = std::max(-max_math_coordinate, std::min(value, max_math_coordinate));
	if (options & f_positive) value = std::max(0.0, value);
	if (options & f_integer)
	{
		// CSS integer math rounds ties toward positive infinity. Avoid a new
		// dependency on the freestanding runtime's platform libm ABI.
		const auto integer = static_cast<long long>(value);
		const double fraction = value - integer;
		value = double(integer) + (fraction >= 0.5 ? 1 : fraction < -0.5 ? -1 : 0);
	}
	return float(value);
}

class math_parser
{
	unsigned nodes = 0;

	expr_ptr make(expression value)
	{
		if (++nodes > max_math_nodes) return {};
		return std::make_shared<const expression>(std::move(value));
	}

	expr_ptr binary(expression::operation op, expr_ptr left, expr_ptr right)
	{
		if (!left || !right) return {};
		expression value;
		value.op = op;
		if (op == expression::multiply)
		{
			if (left->type != expression::number && right->type != expression::number) return {};
			value.type = left->type == expression::number ? right->type : left->type;
		}
		else if (op == expression::divide)
		{
			if (right->type != expression::number) return {};
			double divisor;
			if (!evaluate_expression(right, 0, {}, divisor) || divisor == 0) return {};
			value.type = left->type;
		}
		else if (!combine_types(left->type, right->type, value.type)) return {};
		value.percentages = left->percentages || right->percentages;
		value.arguments = {std::move(left), std::move(right)};
		return make(std::move(value));
	}

	static void skip_space(const css_token_vector& tokens, size_t& index)
	{
		while (index < tokens.size() && tokens[index].type == WHITESPACE) ++index;
	}

	expr_ptr atom(const css_token_vector& tokens, size_t& index, unsigned depth)
	{
		skip_space(tokens, index);
		if (index == tokens.size() || depth > max_math_depth) return {};
		const auto& token = tokens[index++];
		if (token.type == CV_FUNCTION) return function(token, depth + 1);
		if (token.type == ROUND_BLOCK)
		{
			size_t inner = 0;
			auto value = sum(token.value, inner, depth + 1);
			skip_space(token.value, inner);
			return inner == token.value.size() ? value : expr_ptr{};
		}
		expression value;
		if (!is_one_of(token.type, NUMBER, DIMENSION, PERCENTAGE) || !finite_number(token.n.number)) return {};
		value.value = token.n.number;
		if (token.type == NUMBER) value.type = expression::number;
		else if (token.type == PERCENTAGE)
		{
			value.type = expression::percentage;
			value.unit = css_units_percentage;
			value.percentages = true;
		}
		else
		{
			int unit = value_index(lowcase(token.unit), css_units_strings);
			if (unit <= css_units_percentage) return {};
			value.type = expression::length;
			value.unit = css_units(unit);
		}
		return make(std::move(value));
	}

	expr_ptr product(const css_token_vector& tokens, size_t& index, unsigned depth)
	{
		auto value = atom(tokens, index, depth);
		while (value)
		{
			skip_space(tokens, index);
			if (index == tokens.size() || (tokens[index].ch != '*' && tokens[index].ch != '/')) break;
			const auto op = tokens[index++].ch == '*' ? expression::multiply : expression::divide;
			value = binary(op, value, atom(tokens, index, depth));
		}
		return value;
	}

	expr_ptr sum(const css_token_vector& tokens, size_t& index, unsigned depth)
	{
		auto value = product(tokens, index, depth);
		while (value)
		{
			skip_space(tokens, index);
			if (index == tokens.size() || (tokens[index].ch != '+' && tokens[index].ch != '-')) break;
			if (index == 0 || tokens[index - 1].type != WHITESPACE || index + 1 == tokens.size() ||
				tokens[index + 1].type != WHITESPACE) return {};
			const auto op = tokens[index++].ch == '+' ? expression::add : expression::subtract;
			value = binary(op, value, product(tokens, index, depth));
		}
		return value;
	}

public:
	expr_ptr function(const css_token& token, unsigned depth = 0)
	{
		if (depth > max_math_depth || token.type != CV_FUNCTION) return {};
		const auto name = lowcase(token.name);
		expression value;
		if (name == "calc")
		{
			size_t index = 0;
			auto result = sum(token.value, index, depth);
			skip_space(token.value, index);
			return index == token.value.size() ? result : expr_ptr{};
		}
		if (name == "min") value.op = expression::minimum;
		else if (name == "max") value.op = expression::maximum;
		else if (name == "clamp") value.op = expression::clamp;
		else return {};
		size_t index = 0;
		for (;;)
		{
			auto argument = sum(token.value, index, depth);
			if (!argument) return {};
			if (value.arguments.empty()) value.type = argument->type;
			else if (!combine_types(value.type, argument->type, value.type)) return {};
			value.percentages = value.percentages || argument->percentages;
			value.arguments.push_back(std::move(argument));
			if (value.arguments.size() > max_math_nodes) return {};
			skip_space(token.value, index);
			if (index == token.value.size()) break;
			if (token.value[index++].type != COMMA) return {};
		}
		if (value.op == expression::clamp && value.arguments.size() != 3) return {};
		return make(std::move(value));
	}
};

expr_ptr convert_expression(const expr_ptr& node, const css_length::unit_converter& converter)
{
	expression converted = *node;
	if (node->op == expression::literal && node->type == expression::length)
	{
		converted.value = converter(node->value, node->unit);
		converted.unit = css_units_px;
		if (!finite_number(converted.value)) converted.value = 0;
	}
	else
	{
		for (auto& child : converted.arguments) child = convert_expression(child, converter);
	}
	return std::make_shared<const expression>(std::move(converted));
}
}

bool css_length::from_token(const css_token& token, int options, const string& keywords)
{
	if (token.type == CV_FUNCTION)
	{
		auto parsed = math_parser().function(token);
		if (!parsed) return false;
		const auto type = parsed->type;
		if (type == expression::number && !(options & (f_number | f_integer))) return false;
		if (type == expression::length && !(options & f_length)) return false;
		if (type == expression::percentage && !(options & f_percentage)) return false;
		if (type == expression::length_percentage && (options & f_length_percentage) != f_length_percentage) return false;
		double constant;
		if (type == expression::number || type == expression::percentage)
		{
			if (!evaluate_expression(parsed, 100, {}, constant)) return false;
			set_value(finish_math(constant, options), type == expression::number ? css_units_none : css_units_percentage);
			return true;
		}
		// Catch overflowing constant arithmetic without requiring a document.
		if (!parsed->percentages && !evaluate_expression(parsed, 0, {}, constant)) return false;
		m_expression = std::move(parsed);
		m_math_options = options;
		m_value = 0;
		m_units = css_units_math;
		m_is_predefined = false;
		return true;
	}
	if (is_one_of(token.type, NUMBER, DIMENSION, PERCENTAGE) &&
		(!finite_number(token.n.number) || ((options & f_positive) && token.n.number < 0))) return false;
	if (token.type == IDENT)
	{
		int index = value_index(lowcase(token.name), keywords);
		if (index == -1) return false;
		predef(index);
		return true;
	}
	if (token.type == DIMENSION)
	{
		if (!(options & f_length)) return false;
		int index = value_index(lowcase(token.unit), css_units_strings);
		if (index <= css_units_percentage) return false;
		set_value(token.n.number, css_units(index));
		return true;
	}
	if (token.type == PERCENTAGE)
	{
		if (!(options & f_percentage)) return false;
		set_value(token.n.number, css_units_percentage);
		return true;
	}
	if (token.type == NUMBER)
	{
		if (!(options & (f_number | f_integer)) && token.n.number != 0) return false;
		if (!(options & (f_number | f_integer | f_length)) && token.n.number == 0) return false;
		if ((options & f_integer) && token.n.number_type != css_number_integer) return false;
		set_value(token.n.number, css_units_none);
		return true;
	}
	return false;
}

bool css_length::has_percentage() const
{
	return !is_predefined() && (m_expression ? m_expression->percentages : m_units == css_units_percentage);
}

pixel_t css_length::evaluate(pixel_t percentage_base, const unit_converter& converter) const
{
	if (!m_expression)
	{
		if (is_predefined()) return 0;
		if (m_units == css_units_percentage) return percentage_base * m_value / 100;
		return converter && m_units != css_units_none ? converter(m_value, m_units) : m_value;
	}
	double result;
	return evaluate_expression(m_expression, percentage_base, converter, result) ? finish_math(result, m_math_options) : 0;
}

void css_length::resolve_units(const unit_converter& converter)
{
	if (!m_expression) return;
	m_expression = convert_expression(m_expression, converter);
	if (m_expression->percentages)
	{
		// Preserve this dependency even if arithmetic happens to cancel it.
		m_units = css_units_percentage;
	}
	else
	{
		const auto value = evaluate(0, {});
		set_value(value, css_units_px);
	}
}

string css_length::to_string() const
{
	if (m_is_predefined) return "def(" + std::to_string(m_predef) + ")";
	if (m_expression) return "math(<length-percentage>)";
	return std::to_string(m_value) + "{" + index_value(m_units, css_units_strings) + "}";
}

css_length css_length::predef_value(int value)
{
	css_length result;
	result.predef(value);
	return result;
}

} // namespace litehtml
