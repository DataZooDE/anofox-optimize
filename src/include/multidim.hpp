#pragma once

#include "duckdb.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

namespace duckdb {

void RegisterMultidimFunctions(ExtensionLoader &loader);

} // namespace duckdb
