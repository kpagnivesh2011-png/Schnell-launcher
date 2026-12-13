/* Tests for launcher/calculator.h and engine calculator results. */

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "launcher/calculator.h"
#include "launcher/memory.h"
#include "launcher/search.h"

static int failures;

#define CHECK(condition)                                                   \
	do {                                                               \
		if (!(condition)) {                                      \
			fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__,    \
				__LINE__, #condition);                   \
			failures++;                                      \
		}                                                        \
	} while (0)

static bool near(double a, double b)
{
	return fabs(a - b) < 1e-9;
}

static void check_value(const char *expression, double want)
{
	double got = -777.0;
	char error[128];

	error[0] = '\0';
	CHECK(launcher_calculator_evaluate(expression, &got, error,
					   sizeof(error)));
	CHECK(near(got, want));
	if (!near(got, want)) {
		fprintf(stderr, "  %s -> %g (want %g), error: %s\n", expression,
			got, want, error);
	}
}

static void check_error(const char *expression, const char *needle)
{
	double got = 12345.0;
	char error[128];

	error[0] = '\0';
	CHECK(!launcher_calculator_evaluate(expression, &got, error,
					    sizeof(error)));
	CHECK(got == 12345.0); /* untouched on failure */
	if (needle != NULL) {
		CHECK(strstr(error, needle) != NULL);
	}
}

static void test_evaluation(void)
{
	/* precedence, parentheses, associativity */
	check_value("2+3*4", 14.0);
	check_value("(2+3)*4", 20.0);
	check_value("2*3+4*5", 26.0);
	check_value("10-3-2", 5.0);
	check_value("100/10/2", 5.0);
	check_value("((2+3)*(4-1))", 15.0);
	check_value(" 2 + 3 * ( 4 - 1 ) ", 11.0);

	/* exponent: right-associative, unary exponent, -2^2 = -(2^2) */
	check_value("2^3^2", 512.0);
	check_value("2^-2", 0.25);
	check_value("-2^2", -4.0);
	check_value("(-2)^2", 4.0);
	check_value("2^10", 1024.0);

	/* unary plus/minus */
	check_value("--5", 5.0);
	check_value("-(3+2)", -5.0);
	check_value("3*-2", -6.0);
	check_value("+4", 4.0);
	check_value("-5+3", -2.0);

	/* decimals and exponent notation */
	check_value(".5*2", 1.0);
	check_value("5./2", 2.5);
	check_value("15.5*3", 46.5);
	check_value("1e3+1", 1001.0);
	check_value("1.5e-2", 0.015);
	check_value("0.1+0.2", 0.3);

	/* division and modulo (fmod semantics: sign of dividend) */
	check_value("25*4", 100.0);
	check_value("(12+8)/5", 4.0);
	check_value("17%5", 2.0);
	check_value("-17%5", -2.0);
	check_value("5.5%2", 1.5);
	check_value("7/2", 3.5);
}

static void test_errors(void)
{
	check_error("", "empty");
	check_error("   ", "empty");
	check_error(NULL, NULL);
	check_error("2+", NULL);
	check_error("(2+3", "expected ')'");
	check_error("2+3)", NULL);
	check_error("2**3", NULL);
	check_error("abc", NULL);
	check_error("2a", NULL);
	check_error("1e", "invalid number");
	check_error("1e+", "invalid number");
	check_error(".", "invalid number");
	check_error("()", NULL);
	check_error("5/0", "division by zero");
	check_error("5%0", "modulo by zero");
	check_error("0^-1", NULL);
	check_error("(-1)^0.5", NULL);
	check_error("1e308*10", NULL);
	check_error("2(3)", NULL); /* no implicit multiplication */

	/* NULL out-param rejected */
	CHECK(!launcher_calculator_evaluate("1+1", NULL, NULL, 0));

	/* deeply nested input: bounded recursion, no crash */
	{
		char *expr = malloc(4096);
		size_t pos = 0;
		int i;

		CHECK(expr != NULL);
		if (expr != NULL) {
			for (i = 0; i < 1000; i++) {
				expr[pos++] = '(';
			}
			expr[pos++] = '1';
			for (i = 0; i < 1000; i++) {
				expr[pos++] = ')';
			}
			expr[pos] = '\0';
			check_error(expr, "nested");
			free(expr);
		}
	}
	/* long unary chain likewise */
	{
		char *expr = malloc(4096);
		size_t pos = 0;
		int i;

		CHECK(expr != NULL);
		if (expr != NULL) {
			for (i = 0; i < 1000; i++) {
				expr[pos++] = '-';
			}
			expr[pos++] = '5';
			expr[pos] = '\0';
			check_error(expr, "nested");
			free(expr);
		}
	}
}

static void test_format(void)
{
	char buf[64];
	double third;

	CHECK(launcher_calculator_format_value(100.0, buf, sizeof(buf)));
	CHECK(strcmp(buf, "100") == 0);
	CHECK(launcher_calculator_format_value(46.5, buf, sizeof(buf)));
	CHECK(strcmp(buf, "46.5") == 0);
	CHECK(launcher_calculator_format_value(-0.0, buf, sizeof(buf)));
	CHECK(strcmp(buf, "0") == 0);
	CHECK(launcher_calculator_evaluate("0.1+0.2", &third, NULL, 0));
	CHECK(launcher_calculator_format_value(third, buf, sizeof(buf)));
	CHECK(strcmp(buf, "0.3") == 0);
	CHECK(launcher_calculator_evaluate("1/3", &third, NULL, 0));
	CHECK(launcher_calculator_format_value(third, buf, sizeof(buf)));
	CHECK(strcmp(buf, "0.333333333333333") == 0);
	CHECK(launcher_calculator_format_value(1e20, buf, sizeof(buf)));
	CHECK(strcmp(buf, "1e+20") == 0);
	CHECK(!launcher_calculator_format_value(INFINITY, buf, sizeof(buf)));
	CHECK(!launcher_calculator_format_value(NAN, buf, sizeof(buf)));
	CHECK(!launcher_calculator_format_value(1.0, buf, 1));
	CHECK(!launcher_calculator_format_value(1.0, NULL, 8));
}

static void test_recognition(void)
{
	double value;

	CHECK(launcher_calculator_parse_query("2+2", &value) && near(value, 4.0));
	CHECK(launcher_calculator_parse_query("-5", &value) && near(value, -5.0));
	CHECK(launcher_calculator_parse_query("(1+2)*3", &value) &&
	      near(value, 9.0));
	CHECK(launcher_calculator_parse_query("10%3", &value) && near(value, 1.0));
	CHECK(launcher_calculator_parse_query(" 2 + 2 ", &value) &&
	      near(value, 4.0));

	/* plain numbers/words/incomplete expressions are not calculator
	 * queries, so normal search is undisturbed */
	CHECK(!launcher_calculator_parse_query("42", &value));
	CHECK(!launcher_calculator_parse_query("3.14", &value));
	CHECK(!launcher_calculator_parse_query("1e3", &value));
	CHECK(!launcher_calculator_parse_query("notes", &value));
	CHECK(!launcher_calculator_parse_query("2a+2", &value));
	CHECK(!launcher_calculator_parse_query("2+", &value));
	CHECK(!launcher_calculator_parse_query("5/0", &value));
	CHECK(!launcher_calculator_parse_query("", &value));
	CHECK(!launcher_calculator_parse_query(NULL, &value));
	CHECK(!launcher_calculator_parse_query("2+2", NULL));
}

static void test_engine_integration(void)
{
	launcher_search_engine *engine = launcher_search_create(8);
	launcher_result results[8];
	const launcher_candidate file_cand = {
		.id = 9, .text = "2+2 notes", .title = "2+2 notes",
		.subtitle = "notes", .type = LAUNCHER_RESULT_FILE};
	uint64_t generation = 0;
	size_t count = 0;
	char *copied = NULL;

	CHECK(engine != NULL);
	if (engine == NULL) {
		return;
	}
	CHECK(launcher_search_register_collection(engine, &file_cand, 1));
	CHECK(launcher_search_set_calculator_enabled(engine, true));
	CHECK(launcher_search_start(engine));

	/* every character: "2" and "2+" produce no calculator result;
	 * "2+2" produces the live result */
	CHECK(launcher_search_submit(engine, "2") != 0);
	CHECK(launcher_search_wait_results(engine, results, 8, &generation,
					   &count, 5000));
	{
		size_t i;
		bool saw_calc = false;

		for (i = 0; i < count; i++) {
			if (results[i].type == LAUNCHER_RESULT_CALCULATOR) {
				saw_calc = true;
			}
		}
		CHECK(!saw_calc);
	}
	CHECK(launcher_search_submit(engine, "2+") != 0);
	CHECK(launcher_search_wait_results(engine, results, 8, &generation,
					   &count, 5000));
	CHECK(launcher_search_submit(engine, "2+2") != 0);
	CHECK(launcher_search_wait_results(engine, results, 8, &generation,
					   &count, 5000));
	CHECK(count >= 1);
	CHECK(count >= 1 &&
	      results[0].type == LAUNCHER_RESULT_CALCULATOR);
	CHECK(count >= 1 && strcmp(results[0].title, "4") == 0);
	if (count >= 1) {
		copied = launcher_strdup(results[0].title);
	}

	/* a longer expression updates the same way */
	CHECK(launcher_search_submit(engine, "25*4") != 0);
	CHECK(launcher_search_wait_results(engine, results, 8, &generation,
					   &count, 5000));
	CHECK(count >= 1 &&
	      results[0].type == LAUNCHER_RESULT_CALCULATOR &&
	      strcmp(results[0].title, "100") == 0);

	/* the copied result text stays valid after the engine is gone */
	launcher_search_destroy(engine);
	CHECK(copied != NULL && strcmp(copied, "4") == 0);
	free(copied);

	/* disabled by default: numeric queries find no calculator result */
	engine = launcher_search_create(8);
	CHECK(engine != NULL);
	CHECK(launcher_search_start(engine));
	CHECK(launcher_search_submit(engine, "2+2") != 0);
	CHECK(launcher_search_wait_results(engine, results, 8, &generation,
					   &count, 5000));
	CHECK(count == 0);
	launcher_search_destroy(engine);
}

int main(void)
{
	test_evaluation();
	test_errors();
	test_format();
	test_recognition();
	test_engine_integration();

	if (failures != 0) {
		fprintf(stderr, "test_calculator: %d check(s) failed\n", failures);
		return 1;
	}
	printf("test_calculator: all checks passed\n");
	return 0;
}
