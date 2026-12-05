# Third-party notices

- **DuckDB** — MIT. https://github.com/duckdb/duckdb
- **HiGHS** v1.16.1 — MIT, Copyright (c) 2026 HiGHS. https://github.com/ERGO-Code/HiGHS
  Vendored as the submodule `third_party/highs` and compiled into the
  extension (no shared library is needed at LOAD). It is the LP/MIP solver
  behind the fixed problem templates in `src/solver/highs_model.cpp`; its
  full license text is `third_party/highs/LICENSE.txt`.
- **OpenSSL** — Apache-2.0, linked statically for telemetry on native builds
  (not in DuckDB-Wasm builds). https://www.openssl.org
- **datazoo-banner** — DataZoo GmbH, vendored as a submodule.
- **posthog-telemetry** — DataZoo GmbH, vendored as a submodule.

Apart from HiGHS, no third-party algorithm implementations are vendored: the
combinatorial algorithms in `src/` are written for this repository. Where an
algorithm is named after published work (first-fit-decreasing, bin
completion), the name refers to the published method, not to any
third-party code.
