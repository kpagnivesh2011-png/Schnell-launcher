#ifndef LAUNCHER_CALCULATOR_INTERNAL_H
#define LAUNCHER_CALCULATOR_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>

/* Internal lexer/parser interface (not public API). */

typedef enum {
	LAUNCHER_CALC_TOKEN_NUMBER,
	LAUNCHER_CALC_TOKEN_PLUS,
	LAUNCHER_CALC_TOKEN_MINUS,
	LAUNCHER_CALC_TOKEN_STAR,
	LAUNCHER_CALC_TOKEN_SLASH,
	LAUNCHER_CALC_TOKEN_PERCENT,
	LAUNCHER_CALC_TOKEN_CARET,
	LAUNCHER_CALC_TOKEN_LPAREN,
	LAUNCHER_CALC_TOKEN_RPAREN,
	LAUNCHER_CALC_TOKEN_END
} launcher_calc_token_kind;

typedef struct {
	launcher_calc_token_kind kind;
	double number; /* valid for NUMBER tokens */
} launcher_calc_token;

/* Copy msg into the bounded error buffer (no-op when absent). */
void launcher_calc_set_error(char *error_message, size_t error_message_size,
			     const char *message);

/* Consume one token from *cursor (skipping spaces/tabs). False on a
 * lexing error (message recorded); *cursor is advanced past the
 * token on success, including for the END token. */
bool launcher_calc_lex_next(const char **cursor, launcher_calc_token *out,
			    char *error_message, size_t error_message_size);

#endif /* LAUNCHER_CALCULATOR_INTERNAL_H */
