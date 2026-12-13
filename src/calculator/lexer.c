/*
 * Calculator lexer: numbers (locale-free manual decimal parsing),
 * operators, parentheses. See calculator_internal.h.
 */

#include "calculator_internal.h"

#include <ctype.h>
#include <math.h>
#include <string.h>

void launcher_calc_set_error(char *error_message, size_t error_message_size,
			     const char *message)
{
	size_t len;

	if (error_message == NULL || error_message_size == 0) {
		return;
	}
	len = strlen(message);
	if (len >= error_message_size) {
		len = error_message_size - 1;
	}
	memcpy(error_message, message, len);
	error_message[len] = '\0';
}

static bool is_digit(char c)
{
	return c >= '0' && c <= '9';
}

/* Parse a number starting at *cursor (digit or '.'). On success
 * *cursor moves past the number and *out_value is set (possibly
 * non-finite; the parser checks). */
static bool lex_number(const char **cursor, double *out_value,
		       char *error_message, size_t error_message_size)
{
	const char *p = *cursor;
	double value = 0.0;
	double divisor = 1.0;
	bool seen_digit = false;

	while (is_digit(*p)) {
		seen_digit = true;
		value = value * 10.0 + (double)(*p - '0');
		p++;
	}
	if (*p == '.') {
		p++;
		while (is_digit(*p)) {
			seen_digit = true;
			divisor *= 10.0;
			value += (double)(*p - '0') / divisor;
			p++;
		}
	}
	if (!seen_digit) {
		launcher_calc_set_error(error_message, error_message_size,
					"invalid number");
		return false;
	}
	if (*p == 'e' || *p == 'E') {
		const char *exp_start = p;
		bool negative = false;
		long exponent = 0;
		bool exponent_digit = false;

		p++;
		if (*p == '+' || *p == '-') {
			negative = *p == '-';
			p++;
		}
		while (is_digit(*p)) {
			exponent_digit = true;
			if (exponent < 100000) {
				exponent = exponent * 10 + (*p - '0');
			}
			p++;
		}
		if (!exponent_digit) {
			launcher_calc_set_error(error_message,
						error_message_size,
						"invalid number");
			return false;
		}
		(void)exp_start;
		{
			double factor = pow(10.0, (double)exponent);

			value = negative ? value / factor : value * factor;
		}
	}
	*cursor = p;
	*out_value = value;
	return true;
}

bool launcher_calc_lex_next(const char **cursor, launcher_calc_token *out,
			    char *error_message, size_t error_message_size)
{
	const char *p = *cursor;

	memset(out, 0, sizeof(*out));
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
		p++;
	}
	if (*p == '\0') {
		out->kind = LAUNCHER_CALC_TOKEN_END;
		*cursor = p;
		return true;
	}
	if (is_digit(*p) || *p == '.') {
		out->kind = LAUNCHER_CALC_TOKEN_NUMBER;
		return lex_number(&p, &out->number, error_message,
				  error_message_size) &&
		       (*cursor = p, true);
	}
	*cursor = p + 1;
	switch (*p) {
	case '+':
		out->kind = LAUNCHER_CALC_TOKEN_PLUS;
		return true;
	case '-':
		out->kind = LAUNCHER_CALC_TOKEN_MINUS;
		return true;
	case '*':
		out->kind = LAUNCHER_CALC_TOKEN_STAR;
		return true;
	case '/':
		out->kind = LAUNCHER_CALC_TOKEN_SLASH;
		return true;
	case '%':
		out->kind = LAUNCHER_CALC_TOKEN_PERCENT;
		return true;
	case '^':
		out->kind = LAUNCHER_CALC_TOKEN_CARET;
		return true;
	case '(':
		out->kind = LAUNCHER_CALC_TOKEN_LPAREN;
		return true;
	case ')':
		out->kind = LAUNCHER_CALC_TOKEN_RPAREN;
		return true;
	default:
		launcher_calc_set_error(error_message, error_message_size,
					"unexpected character");
		return false;
	}
}
