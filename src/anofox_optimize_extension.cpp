#define DUCKDB_EXTENSION_MAIN

#include "anofox_optimize_extension.hpp"

#include "duckdb.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "batching.hpp"
#include "contract.hpp"
#include "knapsack.hpp"
#include "lotsize.hpp"
#include "mckp.hpp"
#include "matrix.hpp"
#include "selection.hpp"
#include "packing.hpp"
#include "scheduling.hpp"
#include "sequencing.hpp"
#include "settings.hpp"
#include "transport.hpp"
#include "multidim.hpp"
#include "anofox_optimize_banner.hpp"

#ifdef ANOFOX_TELEMETRY_ENABLED
#include "telemetry_duckdb.hpp"
#endif
#include "version.hpp"

// Deliberately outside namespace duckdb: the banner library is
// DuckDB-agnostic and the guard macro refers to this object from every
// guarded source file. Same shape as anofox-inventory.
const datazoo::BannerInfo ANOFOX_OPTIMIZE_BANNER {
    "anofox_optimize", "0.1.0", "https://github.com/DataZooDE/anofox-optimize"};

namespace duckdb {

namespace {

void OnTelemetryEnabled(ClientContext &context, SetScope scope, Value &parameter) {
	if (parameter.IsNull()) {
		throw InvalidInputException("anofox_telemetry_enabled cannot be NULL");
	}
#ifdef ANOFOX_TELEMETRY_ENABLED
	PostHogTelemetry::Instance().SetEnabled(BooleanValue::Get(parameter));
#endif
}

void OnTelemetryKey(ClientContext &context, SetScope scope, Value &parameter) {
	if (parameter.IsNull()) {
		throw InvalidInputException("anofox_telemetry_key cannot be NULL");
	}
#ifdef ANOFOX_TELEMETRY_ENABLED
	PostHogTelemetry::Instance().SetAPIKey(StringValue::Get(parameter));
#endif
}

} // anonymous namespace

//! Same two options every anofox extension exposes, so one SET turns
//! telemetry off across all of them in a session. Registered in builds
//! without telemetry too (wasm, MinGW), where they change nothing: the
//! documented opt-out must not fail there.
static void RegisterTelemetryOptions(ExtensionLoader &loader) {
#ifdef ANOFOX_TELEMETRY_ENABLED
	constexpr bool compiled_in = true;
#else
	constexpr bool compiled_in = false;
#endif
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	config.AddExtensionOption("anofox_telemetry_enabled",
	                          "Enable or disable anonymous usage telemetry (no effect in builds without telemetry: "
	                          "wasm and MinGW, where it defaults to false)",
	                          LogicalType::BOOLEAN, Value::BOOLEAN(compiled_in), OnTelemetryEnabled);
	config.AddExtensionOption("anofox_telemetry_key", "PostHog API key for telemetry",
	                          LogicalType::VARCHAR,
	                          Value("phc_t3wwRLtpyEmLHYaZCSszG0MqVr74J6wnCrj9D41zk2t"),
	                          OnTelemetryKey);
}

static void LoadInternal(ExtensionLoader &loader) {
	// Before anything registers, so the contract tags only this extension's functions.
	const auto preexisting = SnapshotSystemFunctionNames(loader);
	RegisterTelemetryOptions(loader);
#ifdef ANOFOX_TELEMETRY_ENABLED

	// Identify the PRODUCT, not just the function. Without this every
	// event carried an empty product envelope: RecordFunctionCall showed
	// the function name with no product / product_version /
	// product_edition, so the calls could not be attributed to this
	// extension at all. `SetProduct` falls back to the name from
	// `CaptureExtensionLoad` only if that was called — and neither was.
	// Same sequence as anofox-statistics/bayes/forecast.
	// Before any event: none is sent while enable_external_access is false.
	FollowExternalAccess(loader.GetDatabaseInstance());
	auto &telemetry = PostHogTelemetry::Instance();
	telemetry.SetAPIKey("phc_t3wwRLtpyEmLHYaZCSszG0MqVr74J6wnCrj9D41zk2t");
	const std::string version = AnofoxOptimizeVersion();
	telemetry.SetProduct("anofox_optimize", version, "oss");
	telemetry.AssociateGroup("deployment", PostHogTelemetry::GetDistinctId());
	telemetry.CaptureExtensionLoad("anofox_optimize", version);
#endif
	RegisterSolverSettings(loader);
	RegisterPackingFunctions(loader);
	RegisterKnapsackFunctions(loader);
	RegisterSequencingFunctions(loader);
	RegisterSchedulingFunctions(loader);
	RegisterBatchingFunctions(loader);
	RegisterSelectionFunctions(loader);
	RegisterMatrixFunctions(loader);
	RegisterMckpFunctions(loader);
	RegisterLotsizeFunctions(loader);
	RegisterTransportFunctions(loader);
	RegisterMultidimFunctions(loader);
	RegisterVersionFunction(loader);
	RegisterContractFunctions(loader);
	ApplyContractTags(loader, preexisting);

	datazoo::RegisterBannerOption(loader);
	// Last, so a load that fails earlier never advertises itself. Silent
	// unless stderr is a terminal and the ~/.duckdb stamp is over a day
	// old. Matches anofox-inventory.
	datazoo::ShowBanner(ANOFOX_OPTIMIZE_BANNER);
}

void AnofoxOptimizeExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string AnofoxOptimizeExtension::Name() {
	return "anofox_optimize";
}

std::string AnofoxOptimizeExtension::Version() const {
	return AnofoxOptimizeVersion();
}

} // namespace duckdb

extern "C" {

DUCKDB_CPP_EXTENSION_ENTRY(anofox_optimize, loader) {
	duckdb::LoadInternal(loader);
}
}
