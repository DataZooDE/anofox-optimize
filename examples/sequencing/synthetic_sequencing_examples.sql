-- ============================================================================
-- Sequencing Examples - Synthetic Data
-- ============================================================================
-- Business case: two paint lines each run eight colours per shift. A washdown
-- between colours is short when the next colour is darker (dark paint hides a
-- trace of light paint) and long when it is lighter (the line must be flushed
-- clean), so the changeover matrix is ASYMMETRIC. The question is the run
-- order with the least total washdown time. Nothing is due at a particular
-- time; if it were, this would be a scheduling question (see the last section).
--
-- The optimum of each line is proven in plain SQL by trying all 8! = 40320
-- run orders, without calling the extension; opt_sequence_exact must meet it.
--
-- Every query whose result row is made only of booleans is a CHECK: the
-- example fails if any of its columns is false.
--
-- Run: ./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/sequencing/synthetic_sequencing_examples.sql
-- ============================================================================

.print '============================================================================='
.print 'SEQUENCING EXAMPLES - opt_sequence_*'
.print '============================================================================='

-- ============================================================================
-- SECTION 1: The paint lines and their washdown times
-- ============================================================================

.print ''
.print '>>> SECTION 1: Two paint lines, eight colours each, asymmetric washdowns'
.print '-----------------------------------------------------------------------------'

-- Job ids are numbered in order-book order, which is NOT light to dark.
CREATE OR REPLACE TABLE paint_jobs AS
SELECT line, line_no * 100 + k AS job_id, colour, darkness
FROM (VALUES ('A', 1), ('B', 2)) l(line, line_no),
     (VALUES (1, 'sky blue', 40), (2, 'white', 0), (3, 'black', 100), (4, 'signal red', 60),
             (5, 'cream', 10), (6, 'navy', 85), (7, 'lemon', 20), (8, 'forest green', 70)) c(k, colour, darkness);

-- Washdown minutes: 5 + darkness step / 10 towards darker, 20 + step / 2 towards
-- lighter, plus a line-specific deviation of 0..6 minutes (measured, not modelled;
-- deterministic arithmetic here, no random()).
CREATE OR REPLACE TABLE washdown AS
SELECT a.job_id AS from_id, b.job_id AS to_id,
       (CASE WHEN b.darkness >= a.darkness THEN 5 + (b.darkness - a.darkness) / 10
             ELSE 20 + (a.darkness - b.darkness) / 2 END
        + ((a.job_id % 100) * 5 + (b.job_id % 100) * CASE a.line WHEN 'A' THEN 3 ELSE 4 END) % 7)::DOUBLE AS value
FROM paint_jobs a JOIN paint_jobs b ON a.line = b.line AND a.job_id <> b.job_id;

.print 'Washdown minutes on line A (row = from, column = to):'
PIVOT (SELECT f.colour AS from_colour, t.colour AS to_colour, value
       FROM washdown w JOIN paint_jobs f ON f.job_id = w.from_id JOIN paint_jobs t ON t.job_id = w.to_id
       WHERE f.line = 'A')
ON to_colour USING any_value(value) ORDER BY from_colour;

-- The scalar members take the n*n matrix flattened ROW-MAJOR, jobs in job_id order:
-- setup[i*n+j] is the washdown when job j follows job i (0-based); the diagonal is 0.
CREATE OR REPLACE TABLE line_matrix AS
SELECT a.line, list(a.job_id ORDER BY a.job_id, b.job_id) FILTER (WHERE a.job_id = b.job_id) AS jobs,
       list(coalesce(w.value, 0.0) ORDER BY a.job_id, b.job_id) AS setup, count(DISTINCT a.job_id)::BIGINT AS n
FROM paint_jobs a JOIN paint_jobs b ON a.line = b.line
LEFT JOIN washdown w ON w.from_id = a.job_id AND w.to_id = b.job_id
GROUP BY a.line;

-- ============================================================================
-- SECTION 2: The optimum, proven by brute force
-- ============================================================================

.print ''
.print '>>> SECTION 2: All 8! run orders per line, scored in SQL'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE brute_force AS
WITH RECURSIVE runs(line, path, last, cost) AS (
    SELECT line, [job_id], job_id, 0.0::DOUBLE FROM paint_jobs
    UNION ALL
    SELECT r.line, list_append(r.path, w.to_id), w.to_id, r.cost + w.value
    FROM runs r JOIN washdown w ON w.from_id = r.last
    WHERE NOT list_contains(r.path, w.to_id))
SELECT line, count(*) AS orders_tried, min(cost) AS optimum, arg_min(path, cost) AS optimal_order
FROM runs WHERE len(path) = 8 GROUP BY line;

SELECT line, orders_tried, optimum,
       (SELECT list(colour ORDER BY list_position(optimal_order, job_id)) FROM paint_jobs p
        WHERE p.line = b.line) AS optimal_colours
FROM brute_force b ORDER BY line;

SELECT bool_and(orders_tried = 40320) AS every_permutation_tried,
       bool_and(optimum = CASE line WHEN 'A' THEN 67 ELSE 59 END) AS optimum_is_67_on_a_and_59_on_b
FROM brute_force;

-- ============================================================================
-- SECTION 3: Every member on line A (scalar calls)
-- ============================================================================

.print ''
.print '>>> SECTION 3: The five members on line A'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE line_runs AS
SELECT line, jobs, setup, n, algo, r
FROM line_matrix, LATERAL (
    SELECT * FROM (VALUES
        ('as_given',          opt_sequence_as_given(setup, n)),
        ('nearest_neighbour', opt_sequence_nearest_neighbour(setup, n)),
        ('two_opt',           opt_sequence_two_opt(setup, n)),
        ('exact',             opt_sequence_exact(setup, n)),
        ('best_of',           opt_sequence_best_of(setup, n))) v(algo, r));

SELECT algo, r.total_setup AS washdown_minutes, r."order" AS run_order, r.guarantee, r.bound, round(r.gap, 3) AS gap
FROM line_runs WHERE line = 'A' ORDER BY r.total_setup DESC, algo;

-- Feasibility: every run order is a permutation of the line's jobs, and the reported
-- washdown is what that order costs, re-summed IN RUN ORDER with list_sum in doubles.
SELECT bool_and(len(r."order") = n AND len(list_distinct(r."order")) = n
                AND list_min(r."order") = 1 AND list_max(r."order") = n) AS every_order_is_a_permutation,
       bool_and(r.total_setup = list_sum(list_transform(range(1, n::INTEGER),
                    lambda i: setup[(r."order"[i] - 1) * n + r."order"[i + 1]]))) AS reported_washdown_matches_run_order
FROM line_runs;

-- Spread on line A: the order book is far from optimal, nearest-neighbour helps,
-- 2-opt reaches the proven optimum here, and exact and best_of return it.
SELECT max(r.total_setup) FILTER (algo = 'as_given') = 236 AS as_given_takes_236_minutes,
       max(r.total_setup) FILTER (algo = 'nearest_neighbour') = 173 AS nearest_neighbour_takes_173,
       max(r.total_setup) FILTER (algo = 'as_given') > max(r.total_setup) FILTER (algo = 'nearest_neighbour')
           AS as_given_is_worse_than_nearest_neighbour,
       max(r.total_setup) FILTER (algo = 'nearest_neighbour') > max(r.total_setup) FILTER (algo = 'two_opt')
           AS nearest_neighbour_is_worse_than_two_opt,
       max(r.total_setup) FILTER (algo = 'exact') = (SELECT optimum FROM brute_force WHERE line = 'A')
           AS exact_matches_brute_force_optimum_on_a,
       max(r.total_setup) FILTER (algo = 'best_of') = (SELECT optimum FROM brute_force WHERE line = 'A')
           AS best_of_matches_brute_force_optimum_on_a
FROM line_runs WHERE line = 'A';

-- ============================================================================
-- SECTION 4: Line B - where every heuristic stalls
-- ============================================================================
-- Same colours, slightly different measured washdowns. Nearest-neighbour starts
-- at the FIRST job given and strands the light colours; 2-opt reverses segments,
-- and on an asymmetric matrix a reversal turns every cheap light-to-dark step
-- inside the segment into an expensive dark-to-light one, so it cannot repair it.
-- exact (Held-Karp over 2^8 * 8 states) does not care which way a setup runs,
-- and best_of runs it for up to 15 jobs.

.print ''
.print '>>> SECTION 4: Line B - the heuristics are more than twice the optimum'
.print '-----------------------------------------------------------------------------'

SELECT algo, r.total_setup AS washdown_minutes, (SELECT optimum FROM brute_force WHERE line = 'B') AS proven_optimum,
       r.guarantee, r.bound
FROM line_runs WHERE line = 'B' ORDER BY r.total_setup DESC, algo;

SELECT min(r.total_setup) FILTER (algo IN ('as_given', 'nearest_neighbour', 'two_opt')) = 130
           AS best_heuristic_takes_130_minutes,
       min(r.total_setup) FILTER (algo IN ('as_given', 'nearest_neighbour', 'two_opt'))
           > 2 * (SELECT optimum FROM brute_force WHERE line = 'B') AS best_heuristic_is_over_twice_the_optimum_on_b,
       max(r.total_setup) FILTER (algo = 'exact') = (SELECT optimum FROM brute_force WHERE line = 'B')
           AS exact_matches_brute_force_optimum_on_b,
       max(r.total_setup) FILTER (algo = 'best_of') = (SELECT optimum FROM brute_force WHERE line = 'B')
           AS best_of_runs_exact_and_matches_it,
       min(r.total_setup) >= (SELECT optimum FROM brute_force WHERE line = 'B') AS no_member_beats_the_optimum
FROM line_runs WHERE line = 'B';

-- ============================================================================
-- SECTION 5: Reading the certificate
-- ============================================================================
-- For the heuristics, bound is a LOWER bound on total_setup (cheapest entries /
-- exits, ignoring that the changeovers must form one path); gap = (total_setup -
-- bound) / max(total_setup, 1), and guarantee says 'exact' only when an order
-- meets that bound. exact and best_of (up to 15 jobs) PROVE their order optimal:
-- guarantee 'exact', bound = total_setup, gap 0.

.print ''
.print '>>> SECTION 5: The certificate'
.print '-----------------------------------------------------------------------------'

SELECT line, any_value(r.bound) FILTER (algo = 'two_opt') AS heuristic_bound, any_value(optimum) AS proven_optimum,
       round(any_value(optimum) - any_value(r.bound) FILTER (algo = 'two_opt'), 1) AS bound_below_optimum_by
FROM line_runs JOIN brute_force USING (line) GROUP BY line ORDER BY line;

SELECT bool_and(r.bound <= optimum) AS bound_is_a_valid_lower_bound,
       bool_and(r.guarantee = CASE WHEN r.total_setup = r.bound THEN 'exact' ELSE 'heuristic' END)
           FILTER (WHERE algo NOT IN ('exact', 'best_of')) AS heuristics_exact_only_when_the_bound_is_met,
       bool_and(r.guarantee = 'heuristic') FILTER (WHERE algo NOT IN ('exact', 'best_of'))
           AS no_heuristic_claims_a_proof_here,
       bool_and(r.guarantee = 'exact' AND r.bound = r.total_setup AND r.gap = 0)
           FILTER (WHERE algo IN ('exact', 'best_of')) AS exact_and_best_of_prove_their_order,
       bool_and(abs(r.gap - (r.total_setup - r.bound) / greatest(r.total_setup, 1)) < 1e-12) AS gap_follows_its_formula,
       bool_and(r.total_setup = optimum AND r.gap > 0) FILTER (WHERE line = 'A' AND algo = 'two_opt')
           AS optimal_heuristic_order_still_shows_a_gap
FROM line_runs JOIN brute_force USING (line);

-- ============================================================================
-- SECTION 6: The input order is part of the method
-- ============================================================================
-- as_given keeps the order given and nearest_neighbour starts from the first job, so
-- numbering the jobs light to dark (the planner's rule of thumb) changes their result.
-- exact does not depend on the input order.

.print ''
.print '>>> SECTION 6: Presorting light to dark'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE presorted AS
WITH ranked AS (SELECT line, job_id, row_number() OVER (PARTITION BY line ORDER BY darkness) AS k FROM paint_jobs)
SELECT a.line, list(coalesce(w.value, 0.0) ORDER BY a.k, b.k) AS setup, 8::BIGINT AS n
FROM ranked a JOIN ranked b ON a.line = b.line
LEFT JOIN washdown w ON w.from_id = a.job_id AND w.to_id = b.job_id
GROUP BY a.line;

SELECT line, opt_sequence_as_given(setup, n).total_setup AS as_given_light_to_dark,
       opt_sequence_nearest_neighbour(setup, n).total_setup AS nearest_neighbour_from_white,
       opt_sequence_two_opt(setup, n).total_setup AS two_opt, opt_sequence_exact(setup, n).total_setup AS exact, optimum
FROM presorted JOIN brute_force USING (line) ORDER BY line;

-- Presorted, the order as given IS optimal on both lines, yet two_opt (which starts from
-- nearest-neighbour, not from the given order) still misses it on line B: 108 against 59.
SELECT bool_and(opt_sequence_as_given(setup, n).total_setup = optimum) AS presorted_order_is_optimal_on_both_lines,
       bool_or(opt_sequence_two_opt(setup, n).total_setup = 108 AND line = 'B') AS two_opt_still_takes_108_on_b,
       bool_and(opt_sequence_exact(setup, n).total_setup = optimum) AS exact_is_the_same_whatever_the_input_order
FROM presorted JOIN brute_force USING (line);

-- ============================================================================
-- SECTION 7: Long form - opt_sequence_by on the tables, one group per line
-- ============================================================================

.print ''
.print '>>> SECTION 7: opt_sequence_by, every member, both lines'
.print '-----------------------------------------------------------------------------'

-- item_col sets the order as_given keeps (sorted by id); a missing pair costs 0.
CREATE OR REPLACE TABLE long_runs AS
SELECT * FROM opt_sequence_by('paint_jobs', 'job_id', 'washdown', group_col := 'line',
                              algorithms := ['as_given', 'nearest_neighbour', 'two_opt', 'exact', 'best_of']);

.print 'The best_of run order on line A:'
SELECT position, item, colour, setup, cumulative_setup
FROM long_runs JOIN paint_jobs ON job_id = item AND paint_jobs.line = long_runs.line
WHERE long_runs.line = 'A' AND model_id = 'best_of' ORDER BY position;

-- Each (line, member) runs every job of its line exactly once, the setup on each row is
-- the washdown from the row before, and the last cumulative_setup is the total.
SELECT bool_and(jobs_run = 8 AND distinct_jobs = 8 AND all_on_line) AS every_job_runs_once_on_its_line,
       bool_and(first_setup = 0) AS first_job_has_no_washdown,
       bool_and(setups_match) AS each_setup_is_the_washdown_from_the_job_before,
       bool_and(total = summed) AS cumulative_setup_ends_at_the_ordered_sum
FROM (
    SELECT lr.line, model_id, count(*) AS jobs_run, count(DISTINCT item) AS distinct_jobs,
           bool_and(p.line = lr.line) AS all_on_line,
           max(setup) FILTER (WHERE position = 1) AS first_setup,
           bool_and(position = 1 OR setup = (SELECT value FROM washdown w WHERE w.from_id = prev AND w.to_id = item)) AS setups_match,
           max(cumulative_setup) FILTER (WHERE position = 8) AS total,
           list_sum(list(setup ORDER BY position)) AS summed
    FROM (SELECT *, lag(item) OVER (PARTITION BY line, model_id ORDER BY position) AS prev FROM long_runs) lr
    JOIN paint_jobs p ON p.job_id = lr.item
    GROUP BY lr.line, model_id);

-- The long form solves the same instance as the scalar calls.
SELECT bool_and(l.total = s.r.total_setup) AS long_form_matches_scalar_members
FROM (SELECT line, model_id, max(cumulative_setup) AS total FROM long_runs GROUP BY ALL) l
JOIN line_runs s ON s.line = l.line AND s.algo = l.model_id;

-- ============================================================================
-- SECTION 8: Compare every member - opt_sequence_objectives_by
-- ============================================================================

.print ''
.print '>>> SECTION 8: opt_sequence_objectives_by'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE objectives AS
SELECT * FROM opt_sequence_objectives_by('paint_jobs', 'job_id', 'washdown', group_col := 'line',
                                         algorithms := ['as_given', 'nearest_neighbour', 'two_opt', 'exact', 'best_of']);

PIVOT (SELECT line, model_id, metric, round(value, 3) AS value FROM objectives)
ON metric USING any_value(value) ORDER BY line, total_setup DESC;

SELECT bool_and(o.value = b.optimum) FILTER (WHERE model_id IN ('exact', 'best_of')) AS exact_and_best_of_optimal_on_both,
       bool_and(o.value > b.optimum) FILTER (WHERE o.line = 'B' AND model_id NOT IN ('exact', 'best_of'))
           AS every_heuristic_above_optimum_on_b,
       bool_and(o.value >= b.optimum) AS nothing_below_the_proven_optimum,
       bool_and(o.value = 236) FILTER (WHERE o.line = 'A' AND model_id = 'as_given') AS as_given_is_the_weak_baseline
FROM objectives o JOIN brute_force b USING (line) WHERE metric = 'total_setup';

SELECT bool_and(value = 1) FILTER (WHERE model_id IN ('exact', 'best_of')) AS exact_and_best_of_are_proven,
       bool_and(value = 0) FILTER (WHERE model_id NOT IN ('exact', 'best_of')) AS heuristics_never_claim_a_proof
FROM objectives WHERE metric = 'proven_optimal';

-- ============================================================================
-- SECTION 9: Jobs with due dates belong to schedule_by
-- ============================================================================
-- sequence_by minimizes washdown only. Given data with a column named due, due_date
-- or deadline (any case) it stops with an error naming schedule_by, e.g.
--   SELECT * FROM opt_sequence_by('paint_orders', 'job_id', 'washdown');
--   -> sequence_by: data has a due-date column 'due_date', and sequence_by ignores due
--      dates ... Fix: use schedule_by(...) ... or pass ignore_due := true
-- (Not run here: an erroring statement would stop this script.) When the dates
-- really do not matter for this run, say so with ignore_due := true:

.print ''
.print '>>> SECTION 9: The due-date guard and ignore_due := true'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE paint_orders AS
SELECT job_id, colour, DATE '2026-12-07' + (job_id % 3)::INTEGER AS due_date FROM paint_jobs WHERE line = 'A';

SELECT position, item, setup, cumulative_setup
FROM opt_sequence_by('paint_orders', 'job_id', 'washdown', ignore_due := true) ORDER BY position;

SELECT count(*) = 8 AS ignore_due_sequences_every_job,
       max(cumulative_setup) = (SELECT optimum FROM brute_force WHERE line = 'A') AS same_washdown_as_without_due_dates
FROM opt_sequence_by('paint_orders', 'job_id', 'washdown', ignore_due := true);

.print ''
.print '============================================================================='
.print 'SEQUENCING EXAMPLES COMPLETE'
.print '============================================================================='
