/*
 * Calculator recursive-descent parser (see launcher/calculator.h
 * for the grammar). Depth-bounded; every operation finite-checked.
 */

#include "calculator_internal.h"

#include "launcher/calculator.h"

#include <math.h>
#include <string.h>

#define MAX_DEPTH 64

typedef struct {
	const char *cursor;
	launcher_calc_token current;
	char *error_message;
	size_t error_message_size;
	int depth;
	bool failed;
} parser;

static void fail(parser *p, const char *message)
{
	if (!p->failed) {
		launcher_calc_set_error(p->error_message,
					p->error_message_size, message);
	}
	p->failed = true;
}

static void advance(parser *p)
{
	if (p->failed) {
		return;
	}
	if (!launcher_calc_lex_next(&p->cursor, &p->current, p->error_message,
				    p->error_message_size)) {
		p->failed = true;
	}
}

static bool check_finite(parser *p, double value)
{
	if (!isfinite(value)) {
		fail(p, "result out of range");
		return false;
	}
	return true;
}

static bool parse_expression(parser *p, double *out);
static bool parse_unary(parser *p, double *out);

static bool parse_primary(parser *p, double *out)
{
	if (p->current.kind == LAUNCHER_CALC_TOKEN_NUMBER) {
		double value = p->current.number;

		if (!check_finite(p, value)) {
			return false;
		}
		advance(p);
		*out = value;
		return !p->failed;
	}
	if (p->current.kind == LAUNCHER_CALC_TOKEN_LPAREN) {
		double inside;

		if (p->depth >= MAX_DEPTH) {
			fail(p, "expression nested too deeply");
			return false;
		}
		p->depth++;
		advance(p);
		if (!parse_expression(p, &inside)) {
			p->depth--;
			return false;
		}
		p->depth--;
		if (p->current.kind != LAUNCHER_CALC_TOKEN_RPAREN) {
			fail(p, "expected ')'");
			return false;
		}
		advance(p);
		*out = inside;
		return !p->failed;
	}
	fail(p, "expected a number or '('");
	return false;
}

static bool parse_power(parser *p, double *out)
{
	double base;
	double exponent;
	double result;

	if (!parse_primary(p, &base)) {
		return false;
	}
	if (p->current.kind != LAUNCHER_CALC_TOKEN_CARET) {
		*out = base;
		return true;
	}
	advance(p);
	if (!parse_unary(p, &exponent)) {
		return false;
	}
	result = pow(base, exponent);
	if (!check_finite(p, result)) {
		return false;
	}
	*out = result;
	return true;
}

static bool parse_unary(parser *p, double *out)
{
	if (p->current.kind == LAUNCHER_CALC_TOKEN_PLUS ||
	    p->current.kind == LAUNCHER_CALC_TOKEN_MINUS) {
		launcher_calc_token_kind op = p->current.kind;
		double operand;

		if (p->depth >= MAX_DEPTH) {
			fail(p, "expression nested too deeply");
			return false;
		}
		p->depth++;
		advance(p);
		if (!parse_unary(p, &operand)) {
			p->depth--;
			return false;
		}
		p->depth--;
		*out = op == LAUNCHER_CALC_TOKEN_MINUS ? -operand : operand;
		return check_finite(p, *out);
	}
	return parse_power(p, out);
}

static bool parse_multiplicative(parser *p, double *out)
{
	double left;

	if (!parse_unary(p, &left)) {
		return false;
	}
	while (!p->failed &&
	       (p->current.kind == LAUNCHER_CALC_TOKEN_STAR ||
		p->current.kind == LAUNCHER_CALC_TOKEN_SLASH ||
		p->current.kind == LAUNCHER_CALC_TOKEN_PERCENT)) {
		launcher_calc_token_kind op = p->current.kind;
		double right;

		advance(p);
		if (!parse_unary(p, &right)) {
			return false;
		}
		if (op == LAUNCHER_CALC_TOKEN_STAR) {
			left = left * right;
		} else if (op == LAUNCHER_CALC_TOKEN_SLASH) {
			if (right == 0.0) {
				fail(p, "division by zero");
				return false;
			}
			left = left / right;
		} else {
			if (right == 0.0) {
				fail(p, "modulo by zero");
				return false;
			}
			left = fmod(left, right);
		}
		if (!check_finite(p, left)) {
			return false;
		}
	}
	*out = left;
	return !p->failed;
}

static bool parse_additive(parser *p, double *out)
{
	double left;

	if (!parse_multiplicative(p, &left)) {
		return false;
	}
	while (!p->failed &&
	       (p->current.kind == LAUNCHER_CALC_TOKEN_PLUS ||
		p->current.kind == LAUNCHER_CALC_TOKEN_MINUS)) {
		launcher_calc_token_kind op = p->current.kind;
		double right;

		advance(p);
		if (!parse_multiplicative(p, &right)) {
			return false;
		}
		left = op == LAUNCHER_CALC_TOKEN_PLUS ? left + right
							  : left - right;
		if (!check_finite(p, left)) {
			return false;
		}
	}
	*out = left;
	return !p->failed;
}

static bool parse_expression(parser *p, double *out)
{
	return parse_additive(p, out);
}

bool launcher_calculator_evaluate(const char *expression, double *out_value,
				  char *error_message, size_t error_message_size)
{
	parser p;
	double result;

	if (error_message != NULL && error_message_size > 0) {
		error_message[0] = '\0';
	}
	if (expression == NULL || out_value == NULL) {
		launcher_calc_set_error(error_message, error_message_size,
					"invalid argument");
		return false;
	}
	memset(&p, 0, sizeof(p));
	p.cursor = expression;
	p.error_message = error_message;
	p.error_message_size = error_message_size;
	advance(&p);
	if (p.failed) {
		return false;
	}
	if (p.current.kind == LAUNCHER_CALC_TOKEN_END) {
		fail(&p, "empty expression");
		return false;
	}
	if (!parse_expression(&p, &result)) {
		return false;
	}
	if (p.current.kind != LAUNCHER_CALC_TOKEN_END) {
		fail(&p, "unexpected trailing input");
		return false;
	}
	if (!check_finite(&p, result)) {
		return false;
	}
	*out_value = result;
	return true;
}

bool launcher_calculator_parse_query(const char *query, double *out_value)
{
	bool has_operator = false;
	bool has_digit = false;
	size_t i;

	if (query == NULL || out_value == NULL) {
		return false;
	}
	for (i = 0; query[i] != '\0'; i++) {
		char c = query[i];

		if (c >= '0' && c <= '9') {
			has_digit = true;
		} else if (c == '+' || c == '-' || c == '*' || c == '/' ||
			   c == '%' || c == '^' || c == '(' || c == ')' ||
			   c == '.' || c == ' ' || c == '\t' || c == 'e' ||
			   c == 'E') {
			if (c != '.' && c != ' ' && c != '\t' && c != 'e' &&
			    c != 'E') {
				has_operator = true;
			}
		} else {
			return false; /* letters/symbols: not a calculator query */
		}
	}
	if (!has_digit || !has_operator) {
		return false;
	}
	return launcher_calculator_evaluate(query, out_value, NULL, 0);
}
