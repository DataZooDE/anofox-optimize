PROJ_DIR := $(dir $(abspath $(lastword $(MAKEFILE_LIST))))

EXT_NAME=anofox_optimize
EXT_CONFIG=${PROJ_DIR}extension_config.cmake

include extension-ci-tools/makefiles/duckdb_extension.Makefile

# anofox-visualization picks up the contract producers (docs/ANOFOX_CONTRACT_PLAN.md):
# the release build next to a released anofox_visualization in the official DuckDB CLI.
test_visualization:
	python3 scripts/visualization_pickup.py build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension

# ONLINE and manual, never in CI: released sibling extensions' output (anofox_similarity's BOM
# explosion, anofox_forecast's forecasts, anofox_inventory's Wagner-Whitin) fed into the families,
# test/sql_integration/*.sql. A local build needs SIBLING_ARGS=--allow-metadata-mismatch.
test_siblings:
	python3 scripts/sibling_integration.py build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension $(SIBLING_ARGS)

.PHONY: audit test_wasm check-docs bump-plugin check-linkage test_siblings

# Build-free checks (#9): the wasm duckdb_signature section walker's self-test,
# which scripts/extension-upload.sh relies on to guard every wasm upload, and
# the wasm harness comparator's (node builtins only, no npm install needed).
audit:
	python3 scripts/wasm_signature_sections.py --self-test
	node test/wasm/sqllogic.mjs --self-test

# The sqllogictest suite in DuckDB-Wasm under Node (test/wasm/README.md), against
# a wasm_eh build (`make wasm_eh` with emsdk 3.1.71, the extension-ci-tools pin).
test_wasm:
	npm --prefix test/wasm ci --ignore-scripts
	node test/wasm/run.mjs --ext build/wasm_eh/extension/anofox_optimize/anofox_optimize.duckdb_extension.wasm

# Every ```sql example in README.md, docs/ and the Claude Code skills runs against the release
# build, every function name they mention must be registered, and the plugin must cover every
# function at the released version (scripts/check_doc_snippets.py). CI runs the same check
# against the packaged artifact (.github/workflows/_doc_snippets.yml). It LOADs the built file:
# since DuckDB 2.0 (the duckdb submodule) the shell no longer links the extension statically.
check-docs:
	python3 scripts/check_doc_snippets.py --extension $(PROJ_DIR)build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension

# Release step: set plugin.json and every SKILL.md to the newest CHANGELOG release.
bump-plugin:
	./scripts/bump_plugin_version.sh

# The extension must ship dependency free: HiGHS is compiled in and OpenSSL is
# linked statically, so the built file may need only the platform's C/C++
# runtime (scripts/check_linkage.py).
check-linkage:
	python3 scripts/check_linkage.py $(PROJ_DIR)build/release/extension/anofox_optimize/anofox_optimize.duckdb_extension
