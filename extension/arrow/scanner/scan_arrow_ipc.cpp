#include "table_function/scan_arrow_ipc.hpp"

#include "duckdb/function/table/arrow.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "ipc/stream_factory.hpp"
#include "table_function/arrow_ipc_function_data.hpp"

namespace duckdb {
namespace ext_arrow {

struct ScanArrowIPCFunction : ArrowTableFunction {
	static unique_ptr<FunctionData> ScanArrowIPCBind(ClientContext &context, TableFunctionBindInput &input,
	                                                 vector<LogicalType> &return_types, vector<Identifier> &names) {
		// Create a vector with all the buffers and their sizes
		vector<ArrowIPCBuffer> buffers;
		if (input.inputs[0].IsNull()) {
			throw BinderException("scan_arrow_ipc requires a non-NULL list of buffers");
		}
		for (auto &buffer : ListValue::GetChildren(input.inputs[0])) {
			if (buffer.IsNull() || StructValue::GetChildren(buffer)[0].IsNull() ||
			    StructValue::GetChildren(buffer)[1].IsNull()) {
				throw BinderException("scan_arrow_ipc: the buffers, their pointers and their sizes cannot be NULL");
			}
			auto &fields = StructValue::GetChildren(buffer);
			buffers.emplace_back(fields[0].GetPointer(), fields[1].GetValue<uint64_t>());
		}

		auto stream_factory = make_shared_ptr<BufferIPCStreamFactory>(context, buffers);
		auto res = make_uniq<ArrowIPCFunctionData>(std::move(stream_factory));
		res->IPCFactory().InitReader();
		res->IPCFactory().GetFileSchema(res->schema_root);

		PopulateArrowTableSchema(context, res->arrow_table, res->schema_root.arrow_schema);
		names = StringsToIdentifiers(res->arrow_table.GetNames());
		return_types = res->arrow_table.GetTypes();
		res->all_types = return_types;
		if (return_types.empty()) {
			throw InvalidInputException("Provided table/dataframe must have at least one column");
		}

		return std::move(res);
	}

	static TableFunction Function() {
		child_list_t<LogicalType> make_buffer_struct_children {{"ptr", LogicalType::POINTER},
		                                                       {"size", LogicalType::UBIGINT}};
		TableFunction scan_arrow_ipc_func(
		    "scan_arrow_ipc",
		    FunctionSignature().AddPositionalOnly("buffers",
		                                          LogicalType::LIST(LogicalType::STRUCT(make_buffer_struct_children))),
		    ArrowScanFunction, ScanArrowIPCBind, ArrowScanInitGlobal, ArrowScanInitLocal);

		scan_arrow_ipc_func.stability = FunctionStability::VOLATILE;
		scan_arrow_ipc_func.cardinality = ArrowScanCardinality;
		scan_arrow_ipc_func.projection_pushdown = true;
		scan_arrow_ipc_func.filter_pushdown = false;
		scan_arrow_ipc_func.filter_prune = false;

		return scan_arrow_ipc_func;
	}
};

void ScanArrowIPC::RegisterReadArrowStream(ExtensionLoader &loader) {
	auto function = ScanArrowIPCFunction::Function();
	loader.RegisterFunction(function);
}

} // namespace ext_arrow
} // namespace duckdb
