#include "duckdb/common/file_system.hpp"
#include "duckdb/formats/copy_rows_writer.hpp"
#include "duckdb/common/vector_operations/unary_executor.hpp"
#include "duckdb/function/built_in_functions.hpp"
#include "duckdb/function/copy_function.hpp"
#include "duckdb/main/client_context.hpp"

namespace duckdb {

//----------------------------------------------------------------------------------------------------------------------
// Bind
//----------------------------------------------------------------------------------------------------------------------
namespace {

class BlobCopyEncoder final : public CopyRowsEncoder {
public:
	void Encode(DataChunk &chunk, message::Buffer &out) final {
		D_ASSERT(chunk.ColumnCount() == 1);
		message::Writer writer(out);
		for (auto entry : chunk.data[0].Values<string_t>()) {
			if (entry.IsValid()) {
				auto &blob = entry.GetValue();
				writer.Write(std::string_view(blob.GetData(), blob.GetSize()));
			}
		}
		writer.Commit(false);
	}
};

struct WriteBlobBindData final : public CopyRowsBindData {
	FileCompressionType compression_type = FileCompressionType::AUTO_DETECT;
	optional<int64_t> compression_level;

	unique_ptr<CopyRowsEncoder> MakeEncoder(ClientContext &) const final {
		return make_uniq<BlobCopyEncoder>();
	}
	FileCompressionType Compression() const final {
		return compression_type;
	}
	optional<int64_t> CompressionLevel() const final {
		return compression_level;
	}
};

string ParseStringOption(const Value &value, const Identifier &option_name) {
	if (value.IsNull()) {
		return string();
	}
	if (value.type().id() == LogicalTypeId::LIST) {
		auto &children = ListValue::GetChildren(value);
		if (children.size() != 1) {
			throw BinderException("%s expects a single argument as a string value", option_name);
		}
		return ParseStringOption(children[0], option_name);
	}
	if (value.type().id() != LogicalTypeId::VARCHAR) {
		throw BinderException("%s expects a string argument!", option_name);
	}
	return value.GetValue<string>();
}

unique_ptr<FunctionData> WriteBlobBind(ClientContext &context, CopyFunctionBindInput &input,
                                       const vector<Identifier> &names, const vector<LogicalType> &sql_types) {
	if (sql_types.size() != 1 || sql_types.back().id() != LogicalTypeId::BLOB) {
		throw BinderException("\"COPY (FORMAT BLOB)\" only supports a single BLOB column");
	}

	auto result = make_uniq<WriteBlobBindData>();

	for (auto &[option_name, option_values] : input.info.options) {
		if (option_name == "compression") {
			auto compression_str = ParseStringOption(option_values[0], option_name);
			result->compression_type = FileCompressionType(compression_str);
		} else if (option_name == "compression_level") {
			result->compression_level = option_values[0].GetValue<int64_t>();
		} else {
			throw BinderException("Unrecognized option for COPY (FORMAT BLOB): %s", SQLIdentifier(option_name));
		}
	}
	AppendCompressionExtension(input.file_extension, result->compression_type);

	return std::move(result);
}

} // namespace

//----------------------------------------------------------------------------------------------------------------------
// Register
//----------------------------------------------------------------------------------------------------------------------
void BuiltinFunctions::RegisterCopyFunctions() {
	CopyFunction info("blob");
	info.copy_to_bind = WriteBlobBind;
	SetCopyRowsCallbacks(info);
	info.extension = "blob";

	AddFunction(info);
}

} // namespace duckdb
