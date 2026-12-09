// contract_core.cpp — see contract_core.hpp.

#include "contract_core.hpp"
#include "table_macro.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb_compat.hpp"

#include <mutex>

namespace duckdb {
namespace contract {

// ── query() text ─────────────────────────────────────────────────────────────

// The SQL that double-quotes the identifier in macro parameter `param`.
std::string Q(const std::string &param) {
	return "'\"' || replace(" + param + ", '\"', '\"\"') || '\"'";
}

// Dyn(sql): the SQL expression that builds `sql` as query() text. Plain SQL in, with placeholders:
//   {data}         the data argument as given (a table name or a '(SELECT …)' string)
//   {pairs:param}  a pairs table argument as given, or an empty (from_id, to_id, value) relation
//   {q:param}      the column named by the parameter, double-quoted
//   {n:param}      the parameter as a DOUBLE literal
//   {i:param}      the parameter as a BIGINT literal
//   {gin}          the group column as an input expression, NULL without group_col
//   {gout}         "_g AS <group column>, " in an output select list, nothing without group_col
//   {res}          the schedule's resource: the group as text, else 'machine'
//   {gname}        the group column's name as a string literal, NULL without group_col
//   {gpairs:param} a relation over a pairs table argument: from_id, to_id, value and _gp, the pair's value in
//                  the group column (NULL without group_col, or when the pairs table has no such column)
//   {a}            the algorithm (inside the per-algorithm part only)
// Single quotes in `sql` are doubled; the template itself must not contain braces.
std::string DynExpr(const std::string &token) {
	if (token == "data") {
		return "data";
	}
	if (token == "gin") {
		return "CASE WHEN group_col IS NULL THEN 'NULL' ELSE " + Q("group_col") + " END";
	}
	if (token == "gout") {
		return "CASE WHEN group_col IS NULL THEN '' ELSE '_g AS ' || " + Q("group_col") + " || ', ' END";
	}
	if (token == "res") {
		return "CASE WHEN group_col IS NULL THEN '''machine''' ELSE '_g::VARCHAR' END";
	}
	if (token == "a") {
		return "_a";
	}
	if (token == "gname") {
		return "CASE WHEN group_col IS NULL THEN 'NULL' ELSE '''' || replace(group_col, '''', '''''') || '''' END";
	}
	const auto colon = token.find(':');
	const auto kind = token.substr(0, colon);
	const auto param = token.substr(colon + 1);
	if (kind == "pairs") {
		return "coalesce(" + param + ", '(SELECT NULL AS from_id, NULL AS to_id, NULL::DOUBLE AS value WHERE false)')";
	}
	if (kind == "gpairs") {
		// UNION ALL BY NAME with an empty relation holding the data's group column gives the pairs a column of
		// that name, typed as in the data, whether or not the pairs table has one (all NULL when it has not),
		// so the query text binds either way; _h in Prefix says whether it was really there.
		const auto pairs = DynExpr("pairs:" + param);
		return "CASE WHEN group_col IS NULL THEN 'SELECT from_id, to_id, value, NULL AS _gp FROM (FROM ' || " + pairs +
		       " || ')' ELSE 'SELECT from_id, to_id, value, ' || " + Q("group_col") + " || ' AS _gp FROM ((FROM ' || " +
		       pairs + " || ') UNION ALL BY NAME (SELECT ' || " + Q("group_col") +
		       " || ' FROM (FROM ' || data || ') WHERE false))' END";
	}
	if (kind == "q") {
		return Q(param);
	}
	if (kind == "n") {
		return "coalesce('CAST(''' || CAST(" + param + " AS DOUBLE)::VARCHAR || ''' AS DOUBLE)', 'NULL::DOUBLE')";
	}
	if (kind == "i") {
		return "coalesce(CAST(" + param + " AS BIGINT)::VARCHAR, 'NULL::BIGINT')";
	}
	throw InternalException("anofox_optimize contract: unknown placeholder {%s}", token);
}

std::string Dyn(const std::string &sql) {
	std::string out = "'";
	for (size_t i = 0; i < sql.size(); i++) {
		if (sql[i] == '{') {
			const auto end = sql.find('}', i);
			out += "' || " + DynExpr(sql.substr(i + 1, end - i - 1)) + " || '";
			i = end;
		} else {
			out += sql[i] == '\'' ? std::string("''") : std::string(1, sql[i]);
		}
	}
	return out + "'";
}

// ── the rows and the matrix ──────────────────────────────────────────────────

// How a family's pairs table becomes the solver's row-major matrix.
// The CTEs up to `_sol AS (`:
//   _ix  the rows with the group _g, the id _key, each number column and _i, the row's 1-based place in its
//        group in id order (an error on a repeated id when `unique`);
//   _s   per group: _n rows, the ids _keys and one list per number column, all in _i order;
//   _mx  per group: the solver's matrix _m from the pairs table, 0 where a pair is missing. Pairs whose ids
//        are not in the group drop out, so one pairs table can serve every group.
// With group_col, a pairs table that has a column of that name (_h, probed with DESCRIBE inside the query
// text, the only place a table function's argument can be looked into) is matched by (group, id) instead:
// a pair applies only to the group named on its row, so groups may reuse ids with different values.
// Without that column, or without group_col, the pairs table is shared by every group, as before.
std::string Prefix(const std::string &fn, const Rows &r) {
	std::string cols, lists;
	for (auto &n : r.numbers) {
		cols += std::string(", CAST({q:") + n.first + "} AS DOUBLE) AS " + n.second;
		lists += std::string(", list(") + n.second + " ORDER BY _i) AS " + n.second;
	}
	std::string number_names;
	for (auto &n : r.numbers) {
		number_names += std::string(", ") + n.second;
	}
	const std::string place = "row_number() OVER (PARTITION BY _g ORDER BY _key)";
	std::string sql = std::string("WITH _in AS (SELECT {gin} AS _g, {q:") + r.key_param + "} AS _key" + cols +
	                  " FROM (FROM {data})), _ix AS (SELECT _g, _key" + number_names + ", ";
	if (r.unique) {
		sql += std::string("CASE WHEN count(*) OVER (PARTITION BY _g, _key) > 1 THEN error('") + fn + ": " + r.noun +
		       " ''' || _key::VARCHAR || ''' appears more than once' || CASE WHEN _g IS NULL THEN '' "
		       "ELSE ' in group ''' || _g::VARCHAR || '''' END || '. Fix: give every " +
		       r.noun + " its own id, or pass group_col so each group is its own instance.') ELSE " + place + " END";
	} else {
		sql += place;
	}
	sql += " AS _i FROM _in), _s AS (SELECT _g, count(*) AS _n, list(_key ORDER BY _i) AS _keys" + lists +
	       " FROM _ix GROUP BY _g), ";
	if (r.pairs == Pairs::NONE) {
		return sql + "_sol AS (";
	}

	const std::string p = r.pairs_param;
	// " for group 'g'" after a pair's error, when the pairs table carries the group.
	const std::string in_group = "CASE WHEN _gp IS NULL THEN '' ELSE ' for group ''' || _gp::VARCHAR || '''' END";
	const std::string dup = std::string("error('") + fn +
	                        ": the pair from ''' || coalesce(from_id::VARCHAR, 'the start') || ''' to ''' || "
	                        "to_id::VARCHAR || ''' appears more than once in " +
	                        p + "' || " + in_group +
	                        " || '. Fix: keep one row per (from_id, to_id)' || CASE WHEN _gp IS NULL THEN '' ELSE "
	                        "' per group' END || '.')";
	sql += "_pr AS ({gpairs:" + p + "}), _hg AS (SELECT count(*) > 0 AS _h FROM (DESCRIBE FROM {pairs:" + p +
	       "}) WHERE lower(column_name) = lower({gname})), ";
	if (r.pairs == Pairs::SYMMETRIC) {
		// Both directions of every pair; a pair given both ways with different values is an error.
		sql += "_p0 AS (SELECT _gp, from_id AS _f, to_id AS _t, CAST(value AS DOUBLE) AS _v FROM _pr UNION ALL "
		       "SELECT _gp, to_id, from_id, CAST(value AS DOUBLE) FROM _pr WHERE from_id <> to_id), "
		       "_st AS (SELECT _gp, _f, _t, CASE WHEN count(DISTINCT _v) > 1 THEN error('" +
		       fn +
		       ": the covariance of ''' || least(_f::VARCHAR, _t::VARCHAR) || ''' and ''' || "
		       "greatest(_f::VARCHAR, _t::VARCHAR) || ''' is given twice with different values in " +
		       p + "' || " + in_group +
		       " || '. Fix: give each pair once, or the same value both ways.') ELSE any_value(_v) END AS _v "
		       "FROM _p0 GROUP BY _gp, _f, _t), ";
	} else {
		const std::string null_from =
		    r.pairs == Pairs::PLAIN
		        ? std::string("WHEN from_id IS NULL THEN error('") + fn + ": " + p +
		              " has a NULL from_id. Fix: name the " + r.noun + " every pair starts from.') "
		        : std::string();
		sql += "_st AS (SELECT _gp, from_id AS _f, to_id AS _t, CASE " + null_from +
		       "WHEN count(*) OVER (PARTITION BY _gp, from_id, to_id) > 1 THEN " + dup +
		       " ELSE CAST(value AS DOUBLE) END AS _v FROM _pr), ";
	}
	const bool start = r.pairs == Pairs::WITH_START;
	sql += std::string("_sx AS (SELECT t._g, ") + (start ? "coalesce(f._i, 0)" : "f._i") +
	       " AS _fi, t._i AS _ti, _st._v FROM _st CROSS JOIN _hg JOIN _ix t ON _st._t = t._key AND (NOT _hg._h OR "
	       "_st._gp IS NOT DISTINCT FROM t._g) " +
	       (start ? "LEFT JOIN _ix f ON f._g IS NOT DISTINCT FROM t._g AND _st._f = f._key "
	              "WHERE _st._f IS NULL OR f._i IS NOT NULL), "
	              : "JOIN _ix f ON f._g IS NOT DISTINCT FROM t._g AND _st._f = f._key), ");
	// Matched by (group, id), a pair labelled with a group that is not in the data (a typo, another case) would
	// drop out like a pair of another group, and its group would be solved with every pair 0: an 'exact' 0 for
	// the wrong instance. That is an error naming the label and the groups that exist.
	sql += std::string("_ck AS (SELECT CASE WHEN count(*) > 0 THEN error('") + fn + ": " + p +
	       " has pairs for group ''' || coalesce(min(_st._gp::VARCHAR), 'NULL') || ''', which is not a group of the "
	       "data (groups: ' || (SELECT string_agg(DISTINCT coalesce(_g::VARCHAR, 'NULL'), ', ') FROM _s) || '). "
	       "Fix: label each pair with a group value that appears in the data, matched exactly.') ELSE true END "
	       "AS _ok FROM _st CROSS JOIN _hg WHERE _hg._h AND NOT EXISTS (SELECT 1 FROM _s WHERE _s._g IS NOT "
	       "DISTINCT FROM _st._gp)), ";
	const std::string lo = start ? "0" : "1";
	sql += "_mx AS (SELECT c._g, list(coalesce(x._v, 0) ORDER BY c._fi, c._ti) AS _m "
	       "FROM (SELECT _g, a._fi, b._ti FROM _s, range(" +
	       lo + ", _n + 1) a(_fi), range(" + lo +
	       ", _n + 1) b(_ti)) c CROSS JOIN _ck LEFT JOIN _sx x ON x._g IS NOT DISTINCT FROM c._g AND x._fi = c._fi "
	       "AND x._ti = c._ti WHERE _ck._ok GROUP BY c._g), _sol AS (";
	return sql;
}

// The objectives: one summary row per (group, algorithm, metric) from `metrics` (names) and `values` (DOUBLE
// expressions over `from`, a relation with _g and model_id).
std::string Objectives(const std::string &names, const std::string &values, const std::string &from) {
	return "SELECT {gout}model_id, metric, value, conf_low, conf_high, row_number() OVER (ORDER BY _g, model_id, "
	       "metric) AS row_order FROM (SELECT _g, model_id, unnest([" +
	       names + "]) AS metric, unnest([" + values +
	       "]) AS value, NULL::DOUBLE AS conf_low, NULL::DOUBLE AS conf_high FROM " + from + ") ORDER BY row_order";
}

const char *const GROUP_DEFAULTS[] = {"group_col=NULL", "algorithms=['best_of']", nullptr};
const char *const GROUP_NOTE = " Each group of data is one instance, solved by every algorithm in algorithms "
                               "(default ['best_of']); data is a table name or a '(SELECT ...)' string, the "
                               "column arguments are column names.";

// The algorithms argument, checked against the family's members: an error names the first unknown one.
std::string CheckedAlgorithms(const std::string &fn, const Family &f) {
	std::string valid = "[", listed;
	for (auto &a : f.algorithms) {
		valid += (valid.size() > 1 ? ", '" : "'") + a + "'";
		listed += (listed.empty() ? "" : ", ") + a;
	}
	valid += "]";
	return "CASE WHEN algorithms IS NULL OR len(algorithms) = 0 THEN error('" + fn +
	       ": algorithms is empty. Fix: pass a list of " + f.name + "_* algorithms: " + listed +
	       ".') WHEN len([x FOR x IN algorithms IF NOT list_contains(" + valid + ", x)]) > 0 THEN error('" + fn +
	       ": unknown algorithm ''' || [x FOR x IN algorithms IF NOT list_contains(" + valid +
	       ", x)][1] || '''. Fix: pass a list of " + f.name + "_* algorithms: " + listed +
	       ".') ELSE algorithms::VARCHAR[] END";
}

std::string Body(const std::string &fn, const Family &f, const std::string &tail) {
	return "SELECT * FROM query(" + Dyn(Prefix(fn, f.rows)) + " || array_to_string([" + Dyn(f.call) + " FOR _a IN " +
	       CheckedAlgorithms(fn, f) + "], ' UNION ALL ') || " + Dyn(tail) + ")";
}

unique_ptr<CreateMacroInfo> TableMacro(const std::string &name, const std::string &alias_of, const Family &f,
                                       const std::string &tail, const std::string &description,
                                       const std::string &example) {
	const auto body = Body(name, f, tail);
	auto info = anofox_optimize::MakeTableMacroInfo(name, f.parameters, f.defaults, body.c_str());
	info->temporary = true;
	info->internal = true;
	info->alias_of = duckdb_compat::Ident(alias_of);

	FunctionDescription fd;
	fd.parameter_names = f.parameter_names;
	fd.description = description;
	fd.examples = {example};
	fd.categories = {"optimize", f.category};
	info->descriptions.push_back(std::move(fd));
	return info;
}

namespace {
std::mutex tags_lock;
case_insensitive_map_t<std::map<std::string, std::string>> &Tags() {
	static case_insensitive_map_t<std::map<std::string, std::string>> tags;
	return tags;
}
} // namespace

void RegisterFunctionTags(const std::string &name, const std::map<std::string, std::string> &tags) {
	std::lock_guard<std::mutex> guard(tags_lock);
	auto &entry = Tags()[name];
	for (auto &t : tags) {
		entry[t.first] = t.second;
	}
}

case_insensitive_map_t<std::map<std::string, std::string>> RegisteredFunctionTags() {
	std::lock_guard<std::mutex> guard(tags_lock);
	return Tags();
}

void RegisterFamilyMacros(ExtensionLoader &loader, const Family &f) {
	for (auto &kind : {std::string("_by"), std::string("_objectives_by")}) {
		const bool is_long = kind == "_by";
		const std::string suffix = std::string(f.name) + kind;
		const std::string primary = "anofox_optimize_" + suffix;
		const auto &tail = is_long ? f.long_tail : f.objectives_tail;
		const std::string schema = " (the anofox integration contract's `" + (is_long ? f.output : "summary") +
		                           "` schema" + (is_long ? ", for anofox_plot)" : ")");
		const auto description =
		    StringUtil::Replace(is_long ? f.long_description : f.objectives_description, "{schema}", schema);
		const auto &example = is_long ? f.long_example : f.objectives_example;
		loader.RegisterFunction(*TableMacro(primary, std::string(), f, tail, description, example));
		loader.RegisterFunction(*TableMacro("opt_" + suffix, primary, f, tail, description, example));
		std::map<std::string, std::string> tags = {{"anofox.contract", PRODUCER_CONTRACT_VERSION},
		                                           {"anofox.output", is_long ? f.output : "summary"}};
		if (!f.requires_text.empty()) {
			tags["anofox.requires"] = f.requires_text;
		}
		if (!f.assumes_text.empty()) {
			tags["anofox.assumes"] = f.assumes_text;
		}
		RegisterFunctionTags(primary, tags);
		RegisterFunctionTags("opt_" + suffix, tags);
	}
}

} // namespace contract
} // namespace duckdb
