#ifndef LAUNCHER_CALCULATOR_H
#define LAUNCHER_CALCULATOR_H

#include <stdbool.h>
#include <stddef.h>

/*
 * Built-in calculator provider core (plan §3.4, §9, §13.4): a small
 * arithmetic expression parser. No eval, no shell, no code
 * execution of any kind — input is data for the grammar below.
 *
 * Grammar (precedence low to high):
 *   expression := additive
 *   additive   := multiplicative (('+' | '-') multiplicative)*
 *   multiplicative := unary (('*' | '/' | '%') unary)*
 *   unary      := ('+' | '-') unary | power
 *   power      := primary ('^' unary)?        (right-associative)
 *   primary    := NUMBER | '(' expression ')'
 *   NUMBER     := digits ['.' [digits]] [exp] | '.' digits [exp]
 *   exp        := ('e' | 'E') ['+' | '-'] digits
 *
 * '-' binds looser than '^' (so -2^2 = -4). '%' is fmod (sign of
 * the dividend). '.' is always the decimal separator (locale-free
 * manual number parsing). Recursion is depth-bounded, every
 * operation is checked finite, and division/modulo by zero are
 * errors. Results are formatted with %.15g (no trailing zeros,
 * -0 normalised to 0).
 *
 * launcher_calculator_parse_query() is the live-search
 * recogniser: it accepts only complete expressions containing an
 * operator or parenthesis, so plain numbers and text queries fall
 * through to normal file/application search undisturbed.
 */
bool launcher_calculator_evaluate(const char *expression, double *out_value,
				  char *error_message, size_t error_message_size);

/* True iff query is a complete, finite calculator expression (see
 * header notes). On true, *out_value holds the result. */
bool launcher_calculator_parse_query(const char *query, double *out_value);

/* Format a finite value ("% .15g" semantics, -0 -> "0") into the
 * caller's buffer, e.g. for copying the accepted result. False on
 * non-finite values or a too-small buffer. */
bool launcher_calculator_format_value(double value, char *buffer,
				      size_t buffer_size);

#endif /* LAUNCHER_CALCULATOR_H */
