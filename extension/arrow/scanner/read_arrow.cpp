#include "table_function/read_arrow.hpp"

#include <inttypes.h>

#include "file_scanner/arrow_file_scan.hpp"
#include "zstd.h"

#include "duckdb/common/radix.hpp"
#include "duckdb/common/serializer/buffered_file_reader.hpp"
#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

#include "ipc/stream_factory.hpp"
#include "ipc/stream_reader/base_stream_reader.hpp"
#include "table_function/arrow_ipc_function_data.hpp"

namespace duckdb {

namespace ext_arrow {

struct ReadArrowStream : ArrowTableFunction {
	static TableFunction Function() {
		return TableFunctionMultiFileWrapper::CreateFunction(ReadArrowSingleFileFunction(), Identifier("read_arrow"),
		                                                     ReadArrowMultiFileSettings());
	}

	static unique_ptr<TableRef> ScanReplacement(ClientContext &context, ReplacementScanInput &input,
	                                            optional_ptr<ReplacementScanData> data) {
		auto table_name = ReplacementScan::GetFullPath(input);
		if (!ReplacementScan::CanReplace(table_name, {"arrows", "arrow"})) {
			return nullptr;
		}

		auto table_function = make_uniq<TableFunctionRef>();
		vector<unique_ptr<ParsedExpression>> children;
		auto table_name_expr = ConstantExpression::String(table_name);
		children.push_back(std::move(table_name_expr));
		auto function_expr = make_uniq<FunctionExpression>("read_arrow", std::move(children));
		table_function->function = std::move(function_expr);

		if (!FileSystem::HasGlob(table_name)) {
			auto &fs = FileSystem::GetFileSystem(context);
			table_function->alias = Identifier(fs.ExtractBaseName(table_name));
		}

		return std::move(table_function);
	}
};

TableFunction ReadArrowStreamFunction() {
	return ReadArrowStream::Function();
}

void RegisterReadArrowStream(ExtensionLoader &loader) {
	// Registers the path overload and the list of paths overload, e.g.
	// ['file_1.arrow','file_2.arrow']
	loader.RegisterFunction(MultiFileReader::CreateFunctionSet(ReadArrowStream::Function()));
	TableFunctionSet single_file_set("read_single_arrow_file");
	single_file_set.AddFunction(ReadArrowSingleFileFunction());
	loader.RegisterFunction(std::move(single_file_set));
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	config.replacement_scans.emplace_back(ReadArrowStream::ScanReplacement);
}

} // namespace ext_arrow
} // namespace duckdb
