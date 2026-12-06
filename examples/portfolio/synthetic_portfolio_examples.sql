-- ============================================================================
-- Portfolio Examples - Synthetic Data
-- ============================================================================
-- Business case: a corporate treasury invests its whole reserve (weights sum to
-- 1, no short positions) in at most TWO of six funds, with no fund above 80% of
-- the reserve. It wants the best return per unit of risk, the Sharpe ratio
-- expected_return / volatility (no risk-free rate). Three equity funds promise
-- the highest returns but move together; gold, a bond fund and infrastructure
-- return less and diversify.
--
-- The optimum is proven in plain SQL without calling the extension: with two
-- holdings, the best weights for each pair of funds have a closed form (the
-- tangency weights, clamped to the 20%..80% band the cap leaves), and there are
-- only 15 pairs. A 1001-point weight grid per pair confirms it.
--
-- Every query whose result row is made only of booleans is a CHECK: the
-- example fails if any of its columns is false.
--
-- Run: ./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/portfolio/synthetic_portfolio_examples.sql
-- ============================================================================

.print '============================================================================='
.print 'PORTFOLIO EXAMPLES - opt_portfolio_*'
.print '============================================================================='

-- ============================================================================
-- SECTION 1: The funds and how they move together
-- ============================================================================

.print ''
.print '>>> SECTION 1: Six funds, at most two holdings, no fund above 80%'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE funds AS SELECT * FROM (VALUES
    (1, 'EQ-US',   0.110, 0.200), (2, 'EQ-EU',   0.105, 0.190), (3, 'EQ-TECH', 0.130, 0.280),
    (4, 'GOLD',    0.060, 0.150), (5, 'BOND-IG', 0.045, 0.060), (6, 'INFRA',   0.075, 0.120)
) t(k, fund, expected_return, volatility);

CREATE OR REPLACE TABLE correlations AS SELECT * FROM (VALUES
    ('EQ-US', 'EQ-EU', 0.85), ('EQ-US', 'EQ-TECH', 0.80), ('EQ-EU', 'EQ-TECH', 0.75),
    ('EQ-US', 'GOLD', -0.10), ('EQ-EU', 'GOLD', -0.05), ('EQ-TECH', 'GOLD', -0.15),
    ('EQ-US', 'BOND-IG', 0.10), ('EQ-EU', 'BOND-IG', 0.10), ('EQ-TECH', 'BOND-IG', 0.05), ('GOLD', 'BOND-IG', 0.20),
    ('EQ-US', 'INFRA', 0.55), ('EQ-EU', 'INFRA', 0.50), ('EQ-TECH', 'INFRA', 0.45), ('GOLD', 'INFRA', 0.10),
    ('BOND-IG', 'INFRA', 0.30)) t(a, b, rho);

-- covariance(from_id, to_id, value): each pair once plus the variances; opt_portfolio_by
-- counts a pair given once both ways.
CREATE OR REPLACE TABLE fund_covariance AS
SELECT fund AS from_id, fund AS to_id, volatility * volatility AS value FROM funds
UNION ALL
SELECT c.a, c.b, c.rho * x.volatility * y.volatility FROM correlations c
JOIN funds x ON x.fund = c.a JOIN funds y ON y.fund = c.b;

-- The scalar inputs, funds in k order: expected returns and the full 6x6 covariance
-- matrix flattened ROW-MAJOR.
CREATE OR REPLACE TABLE pf_inputs AS
SELECT (SELECT list(fund ORDER BY k) FROM funds) AS names,
       (SELECT list(expected_return::DOUBLE ORDER BY k) FROM funds) AS mu,
       (SELECT list(coalesce(c1.value, c2.value)::DOUBLE ORDER BY x.k, y.k)
        FROM funds x CROSS JOIN funds y
        LEFT JOIN fund_covariance c1 ON c1.from_id = x.fund AND c1.to_id = y.fund
        LEFT JOIN fund_covariance c2 ON c2.from_id = y.fund AND c2.to_id = x.fund) AS cov,
       2::BIGINT AS max_holdings, 0.8::DOUBLE AS weight_cap;

SELECT fund, expected_return, volatility, round(expected_return / volatility, 3) AS sharpe_alone FROM funds ORDER BY k;

-- ============================================================================
-- SECTION 2: The optimum, proven pair by pair
-- ============================================================================
-- A single fund cannot hold 100% under an 80% cap, so the best portfolio holds exactly
-- two funds i, j with weight w on i, w in [0.2, 0.8]. Over all w the best Sharpe of the
-- pair is at the tangency weight w* = z_i / (z_i + z_j), z = Sigma^-1 mu; Sharpe along
-- w is quasi-concave (a positive affine return over a convex volatility), so on the
-- band the best w is w* clamped to [0.2, 0.8].

.print ''
.print '>>> SECTION 2: Closed-form best weights for each of the 15 pairs'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE pairs AS
WITH p AS (
    SELECT a.k AS i, b.k AS j, a.fund AS fund_i, b.fund AS fund_j, a.expected_return AS mi, b.expected_return AS mj,
           a.volatility * a.volatility AS sii, b.volatility * b.volatility AS sjj,
           coalesce(c.rho, 0) * a.volatility * b.volatility AS sij
    FROM funds a JOIN funds b ON a.k < b.k
    LEFT JOIN correlations c ON (c.a = a.fund AND c.b = b.fund) OR (c.a = b.fund AND c.b = a.fund)),
z AS (SELECT *, sjj * mi - sij * mj AS zi, sii * mj - sij * mi AS zj FROM p),
w AS (SELECT *, least(0.8, greatest(0.2, zi / (zi + zj))) AS wi FROM z)
SELECT i, j, fund_i, fund_j, wi, 1 - wi AS wj,
       (wi * mi + (1 - wi) * mj) / sqrt(wi * wi * sii + (1 - wi) * (1 - wi) * sjj + 2 * wi * (1 - wi) * sij) AS sharpe,
       zi + zj > 0 AS tangency_is_a_maximum, mi, mj, sii, sjj, sij
FROM w;

SELECT fund_i, fund_j, round(wi, 4) AS weight_i, round(wj, 4) AS weight_j, round(sharpe, 5) AS best_sharpe
FROM pairs ORDER BY sharpe DESC LIMIT 5;

CREATE OR REPLACE TABLE pf_optimum AS SELECT max(sharpe) AS optimum, arg_max(fund_i || ' + ' || fund_j, sharpe) AS best_pair FROM pairs;

-- The same, by brute force on a grid of 1001 weights from 20% to 80% per pair: never
-- above the closed form, and within 1e-6 of it.
CREATE OR REPLACE TABLE grid_optimum AS
SELECT max((w * mi + (1 - w) * mj) / sqrt(w * w * sii + (1 - w) * (1 - w) * sjj + 2 * w * (1 - w) * sij)) AS grid_best
FROM pairs, (SELECT 0.2 + g * 0.0006 AS w FROM range(0, 1001) t(g));

SELECT bool_and(tangency_is_a_maximum) AS every_pair_has_a_proper_tangency,
       (SELECT abs(optimum - 0.8888) < 1e-4 FROM pf_optimum) AS optimum_sharpe_is_0_8888,
       (SELECT best_pair = 'EQ-EU + BOND-IG' FROM pf_optimum) AS optimum_holds_eq_eu_and_bond_ig,
       (SELECT grid_best <= optimum + 1e-12 AND grid_best >= optimum - 1e-6 FROM grid_optimum, pf_optimum)
           AS grid_search_confirms_the_optimum
FROM pairs;

-- ============================================================================
-- SECTION 3: Every member (scalar calls)
-- ============================================================================

.print ''
.print '>>> SECTION 3: top_return, top_return_optimized, greedy_sharpe, best_of'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE runs AS
SELECT names, mu, cov, max_holdings, weight_cap, algo, r
FROM pf_inputs, LATERAL (
    SELECT * FROM (VALUES
        ('top_return',           opt_portfolio_top_return(mu, cov, max_holdings, weight_cap)),
        ('top_return_optimized', opt_portfolio_top_return_optimized(mu, cov, max_holdings, weight_cap)),
        ('greedy_sharpe',        opt_portfolio_greedy_sharpe(mu, cov, max_holdings, weight_cap)),
        ('best_of',              opt_portfolio_best_of(mu, cov, max_holdings, weight_cap))) v(algo, r));

SELECT algo, round(r.sharpe, 5) AS sharpe, round(r.expected_return, 4) AS expected_return, round(r.volatility, 4) AS volatility,
       list_filter(list_transform(names, lambda f, i: f || ' ' || round(r.weights[i], 4)::VARCHAR), lambda x, i: r.weights[i] > 1e-9) AS holdings
FROM runs ORDER BY r.sharpe, algo;

-- Feasibility: the whole reserve is invested (weights summed in fund order with list_sum
-- in doubles equal 1 within 1e-9), no weight is negative or above the cap, and at most
-- two funds are held.
SELECT bool_and(abs(list_sum(r.weights) - 1.0) < 1e-9) AS weights_sum_to_one,
       bool_and(list_min(r.weights) >= 0) AS no_short_positions,
       bool_and(list_max(r.weights) <= weight_cap) AS no_fund_above_the_cap,
       bool_and(list_count(list_filter(r.weights, lambda w: w > 0)) <= max_holdings) AS at_most_two_holdings
FROM runs;

-- The reported figures are what the weights give: return = w . mu, volatility =
-- sqrt(w' Sigma w), Sharpe = return / volatility.
SELECT bool_and(abs(r.expected_return - list_sum(list_transform(r.weights, lambda w, i: w * mu[i]))) < 1e-12)
           AS expected_return_matches_weights,
       bool_and(abs(r.volatility - sqrt(list_sum(list_transform(range(0, 36), lambda q:
                     r.weights[q // 6 + 1] * r.weights[q % 6 + 1] * cov[q + 1])))) < 1e-12) AS volatility_matches_weights,
       bool_and(abs(r.sharpe - r.expected_return / r.volatility) < 1e-12) AS sharpe_is_return_over_volatility
FROM runs;

-- Spread: buying the two highest returns (EQ-TECH and EQ-US, correlation 0.8) at equal
-- weights reaches a Sharpe of 0.526; optimizing their weights only lifts it to 0.549,
-- because the SET is wrong. Choosing the set with the covariance finds a bond fund
-- with a little equity at 0.889.
SELECT max(r.sharpe) FILTER (algo = 'top_return') < 0.6 * any_value(optimum) AS top_return_is_far_below_the_optimum,
       max(r.sharpe) FILTER (algo = 'top_return') < max(r.sharpe) FILTER (algo = 'top_return_optimized')
           AS optimized_weights_beat_equal_weights,
       max(r.sharpe) FILTER (algo = 'top_return_optimized') < 0.65 * any_value(optimum)
           AS but_the_top_return_set_stays_far_below,
       abs(max(r.sharpe) FILTER (algo = 'best_of') - any_value(optimum)) < 1e-6 AS best_of_matches_the_proven_optimum,
       max(r.sharpe) <= any_value(optimum) + 1e-9 AS no_member_beats_the_optimum
FROM runs, pf_optimum;

-- ============================================================================
-- SECTION 4: Reading the certificate
-- ============================================================================
-- No portfolio member proves optimality or bounds the Sharpe ratio: guarantee is always
-- 'heuristic' and bound and gap are NULL, even when the portfolio is optimal (as here).
-- The weights are found by projected gradient ascent, so expect agreement with the
-- closed form to about 1e-6, not to the last digit.

.print ''
.print '>>> SECTION 4: The certificate'
.print '-----------------------------------------------------------------------------'

SELECT DISTINCT r.guarantee, r.bound, r.gap FROM runs;

SELECT bool_and(r.guarantee = 'heuristic') AS always_heuristic,
       bool_and(r.bound IS NULL AND r.gap IS NULL) AS no_bound_and_no_gap
FROM runs;

-- ============================================================================
-- SECTION 5: Long form - opt_portfolio_by, one row per fund
-- ============================================================================

.print ''
.print '>>> SECTION 5: opt_portfolio_by on the fund and covariance tables'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE weights AS
SELECT * FROM opt_portfolio_by('funds', 'fund', 'expected_return', 'fund_covariance', 2, 0.8,
                               algorithms := ['top_return', 'top_return_optimized', 'greedy_sharpe', 'best_of']);

SELECT model_id, item AS fund, round(weight, 4) AS weight FROM weights WHERE weight > 0 ORDER BY model_id, weight DESC;

SELECT bool_and(n_funds = 6) AS one_row_per_fund,
       bool_and(abs(total - 1.0) < 1e-9) AS each_portfolio_invests_the_whole_reserve,
       bool_and(top <= 0.8 AND bottom >= 0) AS weights_within_zero_and_the_cap,
       bool_and(held <= 2) AS at_most_two_funds_held
FROM (SELECT model_id, count(*) AS n_funds, list_sum(list(weight ORDER BY item)) AS total,
             max(weight) AS top, min(weight) AS bottom, count(*) FILTER (WHERE weight > 0) AS held
      FROM weights GROUP BY model_id);

-- ============================================================================
-- SECTION 6: Compare every member - opt_portfolio_objectives_by
-- ============================================================================

.print ''
.print '>>> SECTION 6: opt_portfolio_objectives_by'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE objectives AS
SELECT * FROM opt_portfolio_objectives_by('funds', 'fund', 'expected_return', 'fund_covariance', 2, 0.8,
                                          algorithms := ['top_return', 'top_return_optimized', 'greedy_sharpe', 'best_of']);

PIVOT (SELECT model_id, metric, round(value, 5) AS value FROM objectives)
ON metric USING any_value(value) ORDER BY sharpe;

SELECT bool_and(abs(value - optimum) < 1e-6) FILTER (WHERE model_id = 'best_of' AND metric = 'sharpe')
           AS long_form_best_of_is_optimal,
       bool_and(value < 0.6 * optimum) FILTER (WHERE model_id = 'top_return' AND metric = 'sharpe')
           AS long_form_top_return_is_weak,
       bool_and(value = 2) FILTER (WHERE metric = 'holdings') AS every_member_holds_two_funds,
       bool_and(value = 0) FILTER (WHERE metric = 'proven_optimal') AS proven_optimal_never_claimed
FROM objectives, pf_optimum;

-- The table macro solves the same instance as the scalar calls (funds sorted by name
-- there, by k here - the results agree fund by fund).
SELECT bool_and(abs(w.weight - r.r.weights[f.k]) < 1e-9) AS long_form_matches_scalar_members
FROM weights w JOIN funds f ON f.fund = w.item JOIN runs r ON r.algo = w.model_id;

.print ''
.print '============================================================================='
.print 'PORTFOLIO EXAMPLES COMPLETE'
.print '============================================================================='
