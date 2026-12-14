/*
 * Ranking weights and bounded usage scoring (plan §6.2/§3.7).
 * The engine's worker evaluates candidates against these weights;
 * see launcher/search.h for the full ordering contract.
 */

#include "launcher/search.h"

#include <math.h>
#include <stdint.h>

#include "launcher/config.h"

launcher_ranking_weights launcher_ranking_default_weights(void)
{
	launcher_ranking_weights weights;

	weights.prefix_bonus = LAUNCHER_RANK_PREFIX_BONUS;
	weights.starts_with_bonus = LAUNCHER_RANK_STARTS_WITH_BONUS;
	weights.token_exact_bonus = LAUNCHER_RANK_TOKEN_EXACT_BONUS;
	weights.name_bonus = LAUNCHER_RANK_NAME_BONUS;
	weights.type_bonus[LAUNCHER_RESULT_APPLICATION] =
		LAUNCHER_RANK_TYPE_BONUS_APPLICATION;
	weights.type_bonus[LAUNCHER_RESULT_FILE] =
		LAUNCHER_RANK_TYPE_BONUS_FILE;
	weights.type_bonus[LAUNCHER_RESULT_DIRECTORY] =
		LAUNCHER_RANK_TYPE_BONUS_DIRECTORY;
	weights.type_bonus[LAUNCHER_RESULT_CALCULATOR] =
		LAUNCHER_RANK_TYPE_BONUS_CALCULATOR;
	weights.type_bonus[LAUNCHER_RESULT_WEB] =
		LAUNCHER_RANK_TYPE_BONUS_WEB;
	weights.type_bonus[LAUNCHER_RESULT_DICTIONARY] =
		LAUNCHER_RANK_TYPE_BONUS_DICTIONARY;
	weights.max_usage_boost = LAUNCHER_RANK_MAX_USAGE_BOOST;
	weights.recency_half_life_seconds =
		LAUNCHER_RANK_RECENCY_HALF_LIFE_SECONDS;
	return weights;
}

static bool bonus_valid(double bonus)
{
	return isfinite(bonus) && bonus >= 0.0;
}

bool launcher_ranking_weights_valid(const launcher_ranking_weights *weights)
{
	int i;

	if (weights == NULL) {
		return false;
	}
	if (!bonus_valid(weights->prefix_bonus) ||
	    !bonus_valid(weights->starts_with_bonus) ||
	    !bonus_valid(weights->token_exact_bonus) ||
	    !bonus_valid(weights->name_bonus) ||
	    !bonus_valid(weights->max_usage_boost) ||
	    weights->recency_half_life_seconds <= 0) {
		return false;
	}
	for (i = 0; i < (int)LAUNCHER_RESULT_TYPE_COUNT; i++) {
		if (!bonus_valid(weights->type_bonus[i])) {
			return false;
		}
	}
	return true;
}

double launcher_ranking_usage_score(const launcher_ranking_weights *weights,
				    uint64_t use_count,
				    int64_t last_used_unix_ns,
				    int64_t now_unix_ns)
{
	double half = weights != NULL ? weights->max_usage_boost / 2.0 : 0.0;
	double score;

	if (weights == NULL || !launcher_ranking_weights_valid(weights) ||
	    weights->max_usage_boost == 0.0) {
		return 0.0;
	}
	/* Frequency: diminishing returns, asymptote half the cap. */
	score = half * ((double)use_count / ((double)use_count + 1.0));
	/* Recency: exponential decay from the last use. */
	if (last_used_unix_ns > 0 && use_count > 0) {
		int64_t age_ns = now_unix_ns > last_used_unix_ns
					 ? now_unix_ns - last_used_unix_ns
					 : 0;
		double age_seconds = (double)age_ns / 1000000000.0;
		double half_lives =
			age_seconds / (double)weights->recency_half_life_seconds;

		score += half * pow(0.5, half_lives);
	}
	if (score > weights->max_usage_boost) {
		score = weights->max_usage_boost;
	}
	return score;
}
