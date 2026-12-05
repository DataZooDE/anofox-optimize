#pragma once

// contract_core.hpp — the shared machinery of the anofox integration contract's
// producers (the `_by` table macros): query() text with placeholders, the rows
// -> lists prefix, the summary tail, and a registry of the duckdb_functions()
// tags each function carries.
//
// A family registers its producers from ITS OWN source file: either with a
// Family (one data table, optional pairs table: RegisterFamilyMacros), or, for
// multi-table templates (lot sizing, allocation), with Dyn() and
// anofox_optimize::MakeTableMacroInfo directly plus RegisterFunctionTags. Tags
// are applied to the catalog in one pass at the end of the load
// (ApplyContractTags), so registration order does not matter.

#include "duckdb.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"

#include <map>
#include <string>
#include <utility>
#include <vector>

namespace duckdb {
namespace contract {

//! The contract version a producer implements, as its anofox.contract tag.
constexpr const char *PRODUCER_CONTRACT_VERSION = "1";

// ── query() text ─────────────────────────────────────────────────────────────

//! The SQL that double-quotes the identifier in macro parameter `param`.
std::string Q(const std::string &param);
//! The SQL expression that builds `sql` as query() text; see contract_core.cpp
//! for the placeholders ({data}, {pairs:p}, {q:p}, {n:p}, {i:p}, {gin}, {gout},
//! {res}, {a}).
std::string Dyn(const std::string &sql);

// ── the rows and the matrix ──────────────────────────────────────────────────

enum class Pairs {
	NONE,
	// (n+1)² with index 0 the virtual start: from_id NULL is the setup before the first job (schedule).
	WITH_START,
	// n²: from_id must not be NULL (sequence, substitution).
	PLAIN,
	// n², symmetric: a pair given once counts both ways; given both ways, the values must agree (covariance).
	SYMMETRIC,
};

struct Rows {
	const char *key_param; // the id column's parameter, e.g. item_col
	const char *noun;      // what one row is, for the errors: item, job
	bool unique;           // an error when an id repeats in a group
	vector<std::pair<const char *, const char *>> numbers; // parameter -> the list it becomes in _s
	Pairs pairs;
	const char *pairs_param; // setup_data, substitution_data, covariance_data
};

//! The CTEs up to `_sol AS (` (see contract_core.cpp).
std::string Prefix(const std::string &fn, const Rows &r);

//! One summary row per (group, algorithm, metric).
std::string Objectives(const std::string &names, const std::string &values, const std::string &from);

// ── a single-table family ────────────────────────────────────────────────────

struct Family {
	const char *name; // pack, wave, schedule, …
	vector<std::string> algorithms;
	const char *const *parameters;
	const char *const *defaults;
	vector<std::string> parameter_names;
	Rows rows;
	std::string call; // the solver call over _s / _m, with {a} for the algorithm
	std::string long_tail;
	std::string objectives_tail;
	std::string output; // the long form's contract schema; {schema} in a description names it
	std::string long_description;
	std::string objectives_description;
	std::string long_example;
	std::string objectives_example;
	const char *category;
	// duckdb_functions() tags, on the scalar members and the producers alike (#39):
	// what the family needs of its input, and the economic assumption it makes.
	std::string requires_text = "";
	std::string assumes_text = "";
};

extern const char *const GROUP_DEFAULTS[];
extern const char *const GROUP_NOTE;

std::string CheckedAlgorithms(const std::string &fn, const Family &f);
std::string Body(const std::string &fn, const Family &f, const std::string &tail);
unique_ptr<CreateMacroInfo> TableMacro(const std::string &name, const std::string &alias_of, const Family &f,
                                       const std::string &tail, const std::string &description,
                                       const std::string &example);

//! Register f's `_by` and `_objectives_by` macros, as anofox_optimize_* and
//! opt_* aliases, and record their contract tags.
void RegisterFamilyMacros(ExtensionLoader &loader, const Family &f);

// ── tags ─────────────────────────────────────────────────────────────────────

//! Record tags for a function (both its names, if it has two); applied by
//! ApplyContractTags at the end of the load. Later calls add to earlier ones.
void RegisterFunctionTags(const std::string &name, const std::map<std::string, std::string> &tags);

//! The recorded tags (for ApplyContractTags).
case_insensitive_map_t<std::map<std::string, std::string>> RegisteredFunctionTags();

} // namespace contract
} // namespace duckdb
