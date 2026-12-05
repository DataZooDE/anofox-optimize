#include "multidim.hpp"

namespace duckdb {

// Filled in by its own issue's worktree (see the plan for #37-#43); registered
// from the entry point already, so that worktree never edits shared files.
void RegisterMultidimFunctions(ExtensionLoader &loader) {
}

} // namespace duckdb
