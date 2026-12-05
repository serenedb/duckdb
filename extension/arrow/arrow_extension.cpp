#include "arrow_extension.hpp"

#include "duckdb/main/extension/extension_loader.hpp"
#include "table_function/arrow_kv_metadata.hpp"
#include "table_function/read_arrow.hpp"
#include "table_function/scan_arrow_ipc.hpp"
#include "write_arrow_stream.hpp"
#include "writer/to_arrow_ipc.hpp"

namespace duckdb {

namespace {

void LoadInternal(ExtensionLoader &loader) {
	ext_arrow::RegisterReadArrowStream(loader);
	ext_arrow::RegisterArrowKvMetadata(loader);
	ext_arrow::RegisterArrowStreamCopyFunction(loader);
	ext_arrow::ScanArrowIPC::RegisterReadArrowStream(loader);
	ext_arrow::ToArrowIPCFunction::RegisterToIPCFunction(loader);
}

} // namespace

void ArrowExtension::Load(ExtensionLoader &loader) {
	LoadInternal(loader);
}

std::string ArrowExtension::Name() {
	return "arrow";
}

std::string ArrowExtension::Version() const {
#ifdef EXT_VERSION_ARROW
	return EXT_VERSION_ARROW;
#else
	return "";
#endif
}

} // namespace duckdb

extern "C" {
DUCKDB_CPP_EXTENSION_ENTRY(arrow, loader) {
	duckdb::LoadInternal(loader);
}
}
