# Portfolio Examples

> **Which assets to hold, and how much of each** — at most k holdings, a cap per asset, the best return per unit of risk.

This folder contains a runnable, self-checking SQL walkthrough of the `opt_portfolio_*` family: a
corporate treasury invests its whole reserve in **at most two of six funds**, no fund above **80%**,
maximizing the Sharpe ratio `expected_return / volatility` (no risk-free rate, no short positions).
The optimum is proven in plain SQL without calling the extension: for each of the 15 pairs the best
weights have a closed form (tangency weights clamped to the 20%..80% band the cap leaves), and a
1001-point weight grid per pair confirms it.

This family is mean-variance selection with continuous weights. It has no budget in money and no
indivisible projects; for "which projects fit a budget" use `knapsack_*` or `mckp_*`.

## Functions

| Function | What it does | When to use / weakness |
|----------|--------------|------------------------|
| `opt_portfolio_top_return` | The k highest expected returns, weighted equally; ignores covariance | **Deliberately weak**: buys EQ-TECH and EQ-US, which move together (correlation 0.8): Sharpe 0.526 against an optimum of 0.889 |
| `opt_portfolio_top_return_optimized` | The same k assets, weights optimized for Sharpe by projected gradient ascent | Better weights on the wrong set: 0.549. Cannot pick a lower-return asset that diversifies |
| `opt_portfolio_greedy_sharpe` | Grows the holding set by whichever asset most improves Sharpe after re-optimizing weights, then swaps held for unheld assets while that helps | Uses the covariance to choose WHICH assets: finds EQ-EU 20% + BOND-IG 80% (0.8888), the optimum here. Still a heuristic |
| `opt_portfolio_best_of` | Runs every member above, returns the highest Sharpe | The default |
| `opt_portfolio_by` | Table macro, one row per asset with its `weight` | An asset table plus a `from_id, to_id, value` covariance table; a pair given once counts both ways |
| `opt_portfolio_objectives_by` | Table macro, one row per (member, metric) | Compare members: `sharpe`, `expected_return`, `volatility`, `holdings`, `bound`, `gap`, `proven_optimal` |

The covariance matrix of the scalar members is n×n, flattened **row-major**. Weights sum to 1 over
the chosen assets, none exceeds `max_position_size`, at most `max_holdings` are non-zero. A cap that
cannot hold the whole portfolio (2 assets at 30%) is an error (`no feasible portfolio exists`); a cap
outside (0, 1] is an error too. The script checks every member's weights (sum to 1 within 1e-9 with
`list_sum`; they come from gradient ascent and land within about 1e-12 of 1, not exactly on it) and
recomputes return, volatility and Sharpe from them. Here the cap binds at the optimum: unconstrained,
BOND-IG would take 82%.

**Certificate.** Every result ends with `guarantee, bound, gap`. No portfolio member proves
optimality or bounds the Sharpe ratio: `guarantee` is always `'heuristic'` and `bound` and `gap` are
NULL, even when the portfolio is optimal (as here). Agreement with the closed form is to about 1e-6.
Run time is moderate, quadratic per improving pass.

## Example Files

| File | Description | Data Source |
|------|-------------|-------------|
| [`synthetic_portfolio_examples.sql`](synthetic_portfolio_examples.sql) | Six funds, two holdings, 80% cap; closed-form optimum per pair confirmed by a grid; every member, feasibility, `_by` and `_objectives_by`, the certificate, 27 checks | Synthetic, deterministic |

## Quick Start

```bash
./build/release/duckdb -unsigned -cmd "LOAD 'build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension'" < examples/portfolio/synthetic_portfolio_examples.sql
```

A row made only of booleans is a check; every column must read `true`.

---

## Usage

### Spread: the highest returns are not the best portfolio

```sql
-- Three assets: two high-return assets that move together and a lower-return hedge.
SELECT opt_portfolio_top_return(r, cov, 2, 0.6).sharpe      AS top_return,     -- buys the correlated pair
       opt_portfolio_greedy_sharpe(r, cov, 2, 0.6).weights  AS greedy_weights, -- holds the hedge
       opt_portfolio_best_of(r, cov, 2, 0.6).sharpe         AS best_of
FROM (SELECT [0.12, 0.12, 0.10] AS r,
             [ 0.04,  0.036, -0.01,
               0.036, 0.04,  -0.01,
              -0.01, -0.01,   0.04] AS cov);
```

### Weights from tables, checked

```sql
-- assets(ticker, expected_return); covariance(from_id, to_id, value), each pair once.
SELECT model_id, list(item || ' ' || round(weight, 3) ORDER BY item) FILTER (WHERE weight > 0) AS holdings,
       abs(sum(weight) - 1) < 1e-9 AS fully_invested
FROM opt_portfolio_by('assets', 'ticker', 'expected_return', 'covariance', 3, 0.5,
                      algorithms := ['top_return', 'greedy_sharpe', 'best_of'])
GROUP BY model_id ORDER BY model_id;
```

### Compare members

```sql
SELECT model_id, metric, round(value, 4) AS value
FROM opt_portfolio_objectives_by('assets', 'ticker', 'expected_return', 'covariance', 3, 0.5,
                                 algorithms := ['top_return', 'top_return_optimized', 'greedy_sharpe', 'best_of'])
WHERE metric IN ('sharpe', 'expected_return', 'volatility', 'holdings')
ORDER BY model_id, metric;
```
