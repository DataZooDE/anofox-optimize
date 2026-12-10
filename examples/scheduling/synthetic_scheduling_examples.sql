-- ============================================================================
-- Scheduling Examples - Synthetic Data
-- ============================================================================
-- Business case: two machines in a contract-packing plant. Each has a queue of
-- jobs with a run time, a due time (minutes from shift start) and a customer
-- priority, and a changeover between jobs that depends on BOTH jobs (asymmetric,
-- plus a first changeover from the idle machine). The question is the run order
-- with the least priority-weighted tardiness: sum of priority * max(0, finish - due).
--
--   M1: pilot P6 from test/sql/pilot_scenarios.test, 10 jobs. The textbook rule,
--       earliest due date, pays 617; the optimum is 60.
--   M2: 5 jobs from test/sql/scheduling.test, where best_of (55) loses to the
--       exact solver (47) because best_of runs only the heuristics.
--
-- Both optima are proven in plain SQL below, by a label-setting dynamic program
-- that keeps every (clock, cost) label not dominated by another for the same set
-- of finished jobs and last job, without calling the extension.
--
-- Every query whose result row is made only of booleans is a CHECK: the
-- example fails if any of its columns is false.
--
-- Run: ./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/scheduling/synthetic_scheduling_examples.sql
-- ============================================================================

.print '============================================================================='
.print 'SCHEDULING EXAMPLES - opt_schedule_*'
.print '============================================================================='

-- ============================================================================
-- SECTION 1: The machines, their jobs and changeovers
-- ============================================================================

.print ''
.print '>>> SECTION 1: Two machines, 10 + 5 jobs, sequence-dependent changeovers'
.print '-----------------------------------------------------------------------------'

-- The scalar inputs per machine. setup is (n+1) x (n+1), row-major, index 0 = the idle
-- machine: setup[i*(n+1)+j] (0-based) is the changeover before job j when job i ran last.
CREATE OR REPLACE TABLE machine_inputs AS
SELECT * FROM (VALUES
  ('M1', 0,
   [4.0,6.0,5.0,6.0,4.0,6.0,5.0,3.0,3.0,3.0]::DOUBLE[],
   [26.0,41.0,38.0,22.0,12.0,61.0,28.0,18.0,45.0,24.0]::DOUBLE[],
   [2.0,8.0,1.0,5.0,8.0,2.0,8.0,2.0,2.0,1.0]::DOUBLE[],
   [0.0,1.0,1.0,4.0,6.0,5.0,4.0,2.0,5.0,0.0,3.0,0.0,0.0,0.0,1.0,7.0,5.0,6.0,4.0,8.0,8.0,1.0,0.0,7.0,0.0,4.0,0.0,0.0,2.0,9.0,6.0,0.0,5.0,0.0,1.0,9.0,0.0,5.0,3.0,3.0,0.0,0.0,3.0,9.0,0.0,0.0,1.0,5.0,0.0,2.0,3.0,4.0,4.0,6.0,5.0,0.0,0.0,8.0,6.0,6.0,0.0,6.0,9.0,0.0,6.0,9.0,0.0,7.0,2.0,0.0,8.0,0.0,0.0,5.0,5.0,8.0,7.0,0.0,3.0,0.0,6.0,8.0,1.0,6.0,0.0,6.0,8.0,5.0,0.0,2.0,0.0,4.0,8.0,0.0,8.0,7.0,0.0,2.0,6.0,0.0,4.0,7.0,3.0,1.0,2.0,4.0,4.0,7.0,0.0,4.0,0.0,1.0,7.0,7.0,4.0,3.0,7.0,7.0,5.0,6.0,0.0]::DOUBLE[],
   10::BIGINT),
  ('M2', 10,
   [7.0,5.0,1.0,8.0,7.0]::DOUBLE[], [27.0,18.0,39.0,15.0,18.0]::DOUBLE[], [3.0,4.0,4.0,1.0,1.0]::DOUBLE[],
   [5,6,7,2,9,6, 5,3,5,0,10,4, 7,2,6,5,9,7, 0,8,9,10,6,9, 2,7,3,10,6,1, 7,0,6,10,6,4]::DOUBLE[],
   5::BIGINT)
) t(machine, id_offset, p, d, w, s, n);

-- The same data as rows, the way a plant keeps it. Job ids are unique across machines
-- (M1: 1..10, M2: 11..15) because the changeover table is shared.
CREATE OR REPLACE TABLE machine_jobs AS
SELECT machine, id_offset + j AS job, p[j] AS minutes, d[j] AS due, w[j] AS priority
FROM machine_inputs, range(1, 11) t(j) WHERE j <= n;

-- from_id NULL = the changeover onto the idle machine before the first job.
CREATE OR REPLACE TABLE machine_changeovers AS
SELECT CASE WHEN i = 0 THEN NULL ELSE id_offset + i END AS from_id, id_offset + j AS to_id,
       s[i * (n + 1) + j + 1] AS value
FROM machine_inputs, range(0, 11) a(i), range(1, 11) b(j)
WHERE i <= n AND j <= n AND i <> j;

SELECT machine, count(*) AS jobs, sum(minutes) AS run_minutes, min(due) AS first_due, max(due) AS last_due
FROM machine_jobs GROUP BY machine ORDER BY machine;

-- ============================================================================
-- SECTION 2: The optimum, proven by dynamic programming in SQL
-- ============================================================================
-- A label is (set of finished jobs, last job, clock, cost). Future tardiness only
-- grows with the clock, so a label is dropped only when another one for the same
-- set and last job is no later AND no costlier. Keeping one label per (set, last
-- job) would be WRONG here: the clock depends on the path, which is exactly the
-- bug that once made schedule_exact return 91 on M1.

.print ''
.print '>>> SECTION 2: Label-setting DP over (finished set, last job, clock)'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE dp_optimum AS
WITH RECURSIVE
jobs AS (SELECT machine, j, p[j] AS p, d[j] AS d, w[j] AS w FROM machine_inputs, range(1, 11) t(j) WHERE j <= n),
co AS (SELECT machine, i, j, s[i * (n + 1) + j + 1] AS c FROM machine_inputs, range(0, 11) a(i), range(1, 11) b(j)
       WHERE i <= n AND j <= n),
lab(machine, mask, last, clock, cost, path) AS (
    SELECT machine, 0::BIGINT, 0::BIGINT, 0.0::DOUBLE, 0.0::DOUBLE, []::BIGINT[] FROM machine_inputs
    UNION ALL
    SELECT * FROM (
        SELECT l.machine, l.mask | (1::BIGINT << (jobs.j - 1)) AS mask, jobs.j AS last, l.clock + co.c + jobs.p AS clock,
               l.cost + jobs.w * greatest(0, l.clock + co.c + jobs.p - jobs.d) AS cost, list_append(l.path, jobs.j) AS path
        FROM lab l JOIN jobs ON jobs.machine = l.machine AND (l.mask >> (jobs.j - 1)) & 1 = 0
        JOIN co ON co.machine = l.machine AND co.i = l.last AND co.j = jobs.j)
    QUALIFY cost < coalesce(min(cost) OVER (PARTITION BY machine, mask, last ORDER BY clock, cost, path
                                            ROWS BETWEEN UNBOUNDED PRECEDING AND 1 PRECEDING), 'inf'::DOUBLE))
SELECT l.machine, min(cost) AS optimum, arg_min(path, cost) AS optimal_order, count(*) AS complete_labels
FROM lab l JOIN machine_inputs m ON m.machine = l.machine
WHERE l.mask = (1::BIGINT << m.n) - 1 GROUP BY l.machine;

SELECT machine, optimum, optimal_order FROM dp_optimum ORDER BY machine;

SELECT bool_and(optimum = CASE machine WHEN 'M1' THEN 60 ELSE 47 END) AS dp_optimum_is_60_on_m1_and_47_on_m2
FROM dp_optimum;

-- A cost of a given order, recomputed from the inputs: the clock advances by the
-- changeover from the previous job (0 = idle machine) plus the run time, summed in
-- run order; tardiness is priority * max(0, finish - due), summed with list_sum.
-- (Plain list arithmetic, no window: a window inside a macro that is called per
-- row does not bind on DuckDB v1.5.)
CREATE OR REPLACE MACRO weighted_tardiness(o, p, d, w, s, n) AS
    list_sum(list_transform(range(1, len(o) + 1), lambda k:
        w[o[k]] * greatest(0, list_sum(list_transform(range(1, k + 1), lambda i:
            s[(CASE WHEN i = 1 THEN 0 ELSE o[i - 1] END) * (n + 1) + o[i] + 1] + p[o[i]])) - d[o[k]])));

SELECT bool_and(weighted_tardiness(optimal_order, p, d, w, s, n) = optimum) AS dp_order_rescores_to_its_optimum
FROM dp_optimum JOIN machine_inputs USING (machine);

-- ============================================================================
-- SECTION 3: Every member on both machines (scalar calls)
-- ============================================================================

.print ''
.print '>>> SECTION 3: edd, wspt, atcs, local_search, exact, best_of'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE runs AS
SELECT machine, p, d, w, s, n, algo, r
FROM machine_inputs, LATERAL (
    SELECT * FROM (VALUES
        ('edd',          opt_schedule_edd(p, d, w, s, n)),
        ('wspt',         opt_schedule_wspt(p, d, w, s, n)),
        ('atcs',         opt_schedule_atcs(p, d, w, s, n)),
        ('local_search', opt_schedule_local_search(p, d, w, s, n)),
        ('exact',        opt_schedule_exact(p, d, w, s, n)),
        ('best_of',      opt_schedule_best_of(p, d, w, s, n))) v(algo, r));

SELECT machine, algo, r.total_weighted_tardiness AS weighted_tardiness, r.makespan, r."order" AS run_order,
       r.guarantee, r.bound, round(r.gap, 3) AS gap
FROM runs ORDER BY machine, r.total_weighted_tardiness DESC, algo;

-- Feasibility: every order is a permutation, and the reported tardiness and makespan
-- are what that order really costs, recomputed from the inputs.
SELECT bool_and(len(r."order") = n AND len(list_distinct(r."order")) = n
                AND list_min(r."order") = 1 AND list_max(r."order") = n) AS every_order_is_a_permutation,
       bool_and(weighted_tardiness(r."order", p, d, w, s, n) = r.total_weighted_tardiness) AS reported_tardiness_matches_order,
       bool_and(r.makespan = list_sum(list_transform(range(1, n::INTEGER + 1),
                    lambda k: s[CASE WHEN k = 1 THEN 0 ELSE r."order"[k - 1] END * (n + 1) + r."order"[k] + 1]
                              + p[r."order"[k]]))) AS reported_makespan_matches_order,
       bool_and(r.total_weighted_tardiness >= 0) AS tardiness_never_negative
FROM runs;

-- Spread on M1: earliest-due-date ignores priorities and changeovers and pays ten times the optimum.
SELECT max(r.total_weighted_tardiness) FILTER (algo = 'edd') = 617 AS edd_pays_617_on_m1,
       max(r.total_weighted_tardiness) FILTER (algo = 'edd')
           > 10 * (SELECT optimum FROM dp_optimum WHERE machine = 'M1') AS edd_is_over_ten_times_the_optimum,
       max(r.total_weighted_tardiness) FILTER (algo = 'exact') = (SELECT optimum FROM dp_optimum WHERE machine = 'M1')
           AS exact_matches_dp_optimum_on_m1,
       max(r.total_weighted_tardiness) FILTER (algo = 'local_search') = 60 AS local_search_reaches_60_on_m1,
       min(r.total_weighted_tardiness) >= 60 AS no_member_beats_the_optimum_on_m1
FROM runs WHERE machine = 'M1';

-- M2: best_of runs every HEURISTIC member (not exact's order, so it stays usable beyond
-- 14 jobs) and can lose to exact.
SELECT max(r.total_weighted_tardiness) FILTER (algo = 'best_of') = 55 AS best_of_pays_55_on_m2,
       max(r.total_weighted_tardiness) FILTER (algo = 'exact') = (SELECT optimum FROM dp_optimum WHERE machine = 'M2')
           AS exact_matches_dp_optimum_on_m2,
       max(r.total_weighted_tardiness) FILTER (algo = 'best_of') > max(r.total_weighted_tardiness) FILTER (algo = 'exact')
           AS best_of_loses_to_exact_on_m2,
       max(r.total_weighted_tardiness) FILTER (algo = 'best_of')
           = min(r.total_weighted_tardiness) FILTER (algo <> 'exact') AS best_of_is_the_best_heuristic
FROM runs WHERE machine = 'M2';

-- ============================================================================
-- SECTION 4: Reading the certificate
-- ============================================================================
-- bound is a LOWER bound on weighted tardiness. exact returns guarantee 'exact',
-- bound = its tardiness and gap 0. With at most 10 jobs (both machines here) every
-- heuristic's bound is the proven optimum too: the member runs exact's dynamic program
-- to certify its own order (about 2 ms at 10 jobs), so its gap is the true distance to
-- the optimum and an optimal heuristic order reads 'exact'. local_search's 60 on M1 is.
-- Above 10 jobs the bound is a relaxation (each job finishes no earlier than its
-- cheapest incoming changeover plus its run time) that ignores how jobs delay each
-- other; it would be 0 on both machines here, so there a large gap need not mean a
-- poor order.

.print ''
.print '>>> SECTION 4: The certificate'
.print '-----------------------------------------------------------------------------'

SELECT machine, algo, r.guarantee, r.bound, r.gap, optimum
FROM runs JOIN dp_optimum USING (machine) WHERE algo IN ('exact', 'local_search') ORDER BY machine, algo;

SELECT bool_and(r.guarantee = 'exact' AND r.gap = 0 AND r.bound = r.total_weighted_tardiness)
           FILTER (WHERE algo = 'exact') AS exact_means_gap_0_and_objective_equals_bound,
       bool_and(r.bound <= optimum) AS every_bound_is_a_valid_lower_bound,
       bool_and(r.bound = optimum) AS within_10_jobs_every_bound_is_the_dp_optimum,
       bool_and(r.guarantee = CASE WHEN r.total_weighted_tardiness = optimum THEN 'exact' ELSE 'heuristic' END)
           AS a_heuristic_is_exact_exactly_when_it_meets_the_optimum,
       bool_and(abs(r.gap - (r.total_weighted_tardiness - r.bound) / greatest(r.total_weighted_tardiness, 1)) < 1e-12)
           AS gap_follows_its_formula,
       bool_and(r.guarantee = 'exact' AND r.gap = 0) FILTER (WHERE machine = 'M1' AND algo = 'local_search')
           AS local_search_proven_optimal_on_m1,
       bool_and(r.guarantee = 'heuristic' AND round(r.gap, 6) = round(8 / 55, 6))
           FILTER (WHERE machine = 'M2' AND algo = 'best_of') AS best_of_gap_is_its_true_distance_on_m2
FROM runs JOIN dp_optimum USING (machine);

-- ============================================================================
-- SECTION 5: Long form - opt_schedule_by, a Gantt chart per machine
-- ============================================================================

.print ''
.print '>>> SECTION 5: opt_schedule_by on the job and changeover tables'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE gantt AS
SELECT * FROM opt_schedule_by('machine_jobs', 'job', 'minutes', 'due', 'priority',
                              setup_data := 'machine_changeovers', group_col := 'machine',
                              algorithms := ['edd', 'wspt', 'atcs', 'local_search', 'exact', 'best_of']);

.print 'The exact schedule on M1:'
SELECT position, task AS job, start, "end", setup, processing, due, priority, tardiness, status
FROM gantt WHERE machine = 'M1' AND model_id = 'exact' ORDER BY position;

-- Every job of each machine runs once per member; a job's changeover runs right before
-- it (start = previous end + setup); tardiness = max(0, end - due).
SELECT bool_and(n_rows = n_jobs AND n_distinct = n_jobs) AS every_job_scheduled_once,
       bool_and(chained) AS each_job_starts_after_the_previous_one_and_its_changeover,
       bool_and(tardy_ok) AS tardiness_is_end_minus_due,
       bool_and(status_ok) AS status_matches_tardiness
FROM (
    SELECT g.machine, g.model_id, count(*) AS n_rows, count(DISTINCT g.task) AS n_distinct,
           any_value(m.n) AS n_jobs,
           bool_and(g.start = coalesce(g.prev_end, 0) + g.setup AND g."end" = g.start + g.processing) AS chained,
           bool_and(g.tardiness = greatest(0, g."end" - g.due)) AS tardy_ok,
           bool_and(g.status = CASE WHEN g.tardiness > 0 THEN 'late' ELSE 'on time' END) AS status_ok
    FROM (SELECT *, lag("end") OVER (PARTITION BY machine, model_id ORDER BY position) AS prev_end FROM gantt) g
    JOIN machine_inputs m ON m.machine = g.machine
    GROUP BY g.machine, g.model_id);

-- The long form solves the same instances as the scalar calls.
SELECT bool_and(l.twt = r.r.total_weighted_tardiness) AS long_form_matches_scalar_members
FROM (SELECT machine, model_id, list_sum(list(priority * tardiness ORDER BY position)) AS twt FROM gantt GROUP BY ALL) l
JOIN runs r ON r.machine = l.machine AND r.algo = l.model_id;

-- ============================================================================
-- SECTION 6: Compare every member - opt_schedule_objectives_by
-- ============================================================================

.print ''
.print '>>> SECTION 6: opt_schedule_objectives_by'
.print '-----------------------------------------------------------------------------'

CREATE OR REPLACE TABLE objectives AS
SELECT * FROM opt_schedule_objectives_by('machine_jobs', 'job', 'minutes', 'due', 'priority',
                                         setup_data := 'machine_changeovers', group_col := 'machine',
                                         algorithms := ['edd', 'wspt', 'atcs', 'local_search', 'exact', 'best_of']);

PIVOT (SELECT machine, model_id, metric, round(value, 3) AS value FROM objectives)
ON metric USING any_value(value) ORDER BY machine, total_weighted_tardiness DESC;

SELECT bool_and(value = optimum) FILTER (WHERE model_id = 'exact' AND metric = 'total_weighted_tardiness')
           AS exact_is_optimal_on_both_machines,
       bool_and(value = 1) FILTER (WHERE model_id = 'exact' AND metric = 'proven_optimal') AS exact_reports_proven_optimal,
       bool_and((value = 1) = (model_id IN ('local_search', 'best_of') AND machine = 'M1'))
           FILTER (WHERE model_id <> 'exact' AND metric = 'proven_optimal')
           AS only_heuristics_that_meet_the_optimum_report_proven,
       bool_and(value >= optimum) FILTER (WHERE metric = 'total_weighted_tardiness') AS nothing_below_the_proven_optimum
FROM objectives JOIN dp_optimum USING (machine);

-- Late jobs per member: EDD, meant to keep jobs on time, leaves 8 of M1's 10 jobs late
-- because it ignores changeovers; the optimum leaves 4 late, all of low priority or barely.
SELECT machine, model_id, value AS late_jobs FROM objectives WHERE metric = 'late_jobs' ORDER BY machine, value;

SELECT bool_and(value = 8) FILTER (WHERE model_id = 'edd') AS edd_leaves_8_jobs_late_on_m1,
       bool_and(value = 4) FILTER (WHERE model_id = 'exact') AS optimum_leaves_4_late_on_m1
FROM objectives WHERE machine = 'M1' AND metric = 'late_jobs';

-- ============================================================================
-- SECTION 7: Limits
-- ============================================================================
-- schedule_exact is Held-Karp with labels and exponential: it REFUSES more than 14 jobs,
-- answering guarantee 'refused' with every other field NULL (like sequence_exact), so a
-- schedule_by over many groups still answers the small ones. best_of has no size limit
-- and does not use exact's order; with at most 10 jobs every member runs exact's dynamic
-- program only to certify its own order.

.print ''
.print '>>> SECTION 7: Limits'
.print '-----------------------------------------------------------------------------'

-- The limit itself, not its description: 14 jobs are solved and proven, 15 are refused.
WITH q AS (
    SELECT n,
           [((i * 7) % 5 + 1)::DOUBLE FOR i IN range(n)] AS p,
           [((i * 11) % 13 + 4)::DOUBLE FOR i IN range(n)] AS d,
           [((i * 3) % 4 + 1)::DOUBLE FOR i IN range(n)] AS w,
           [((i * 5) % 3)::DOUBLE FOR i IN range((n + 1) * (n + 1))] AS m
    FROM (VALUES (14), (15)) v(n)
), r AS (SELECT n, opt_schedule_exact(p, d, w, m, n) AS r FROM q)
SELECT bool_and(r.guarantee = 'exact' AND r.bound = r.total_weighted_tardiness) FILTER (WHERE n = 14)
           AS exact_solves_and_proves_14_jobs,
       bool_and(r.guarantee = 'refused' AND r.total_weighted_tardiness IS NULL AND r."order" IS NULL)
           FILTER (WHERE n = 15) AS exact_refuses_15_jobs_with_a_row
FROM r;

.print ''
.print '============================================================================='
.print 'SCHEDULING EXAMPLES COMPLETE'
.print '============================================================================='
