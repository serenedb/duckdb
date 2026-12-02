#include "duckdb/function/cast/nested_to_varchar_cast.hpp"

#include "duckdb/common/types/variant_iterator.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/union_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/cast/vector_cast_helpers.hpp"

namespace duckdb {

const bool NestedToVarcharCast::LOOKUP_TABLE[256] = {
    false, false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    false, false, false, false,
    true, // "
    false, false, false, false,
    true, // '
    true, // (
    true, // )
    false, false,
    true, // ,
    false, false, false, false, false, false, false, false, false, false, false, false, false,
    true, // :
    false, false,
    true, // =
    false, false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    true, // [
    true, // backslash
    true, // ]
    false, false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    true, // {
    false,
    true, // }
    false, false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false, false, false, false, false, false, false, false,
    false, false, false, false, false, false, false, false, false, false};

namespace {

struct QuotedChildCastData : public BoundCastData {
	QuotedChildCastData(BoundCastInfo child_cast_p, LogicalType child_type_p, vector<bool> own_text_p)
	    : child_cast(std::move(child_cast_p)), child_type(std::move(child_type_p)), own_text(std::move(own_text_p)) {
	}

	BoundCastInfo child_cast;
	LogicalType child_type;
	//! The UNION members that write their own text
	vector<bool> own_text;

public:
	unique_ptr<BoundCastData> Copy() const override {
		return make_uniq<QuotedChildCastData>(child_cast.Copy(), child_type, own_text);
	}
};

unique_ptr<FunctionLocalState> InitQuotedChildLocalState(CastLocalStateParameters &parameters) {
	auto &cast_data = parameters.cast_data->Cast<QuotedChildCastData>();
	if (!cast_data.child_cast.HasInitLocalState()) {
		return nullptr;
	}
	CastLocalStateParameters child_parameters(parameters, cast_data.child_cast.GetCastData());
	return cast_data.child_cast.InitLocalState(child_parameters);
}

enum class RowText : uint8_t { AS_IS, ESCAPED, OWN_TEXT };

//! NULL values and nested values (a nested UNION member that doesn't write its own text, or a VARIANT OBJECT or ARRAY)
//! are written as they are
void GetRowTexts(const Vector &source, const vector<bool> &own_text, idx_t count, vector<RowText> &row_texts) {
	row_texts.assign(count, RowText::AS_IS);
	auto &type = source.GetType();
	if (type.id() == LogicalTypeId::UNION) {
		vector<unique_ptr<VectorValidityIterator>> member_validity;
		for (idx_t member_idx = 0; member_idx < UnionType::GetMemberCount(type); member_idx++) {
			member_validity.push_back(make_uniq<VectorValidityIterator>(UnionVector::GetMember(source, member_idx)));
		}
		auto tags = UnionVector::GetTags(source).Values<union_tag_t>();
		for (idx_t i = 0; i < count; i++) {
			auto tag = tags[i];
			if (!tag.IsValid()) {
				continue;
			}
			auto member_idx = tag.GetValue();
			if (!member_validity[member_idx]->IsValid(i)) {
				continue;
			}
			if (own_text[member_idx]) {
				row_texts[i] = RowText::OWN_TEXT;
			} else if (!UnionType::GetMemberType(type, member_idx).IsNested()) {
				row_texts[i] = RowText::ESCAPED;
			}
		}
		return;
	}
	D_ASSERT(type.id() == LogicalTypeId::VARIANT);
	VectorIterator<VectorVariantType> variants(source);
	for (idx_t i = 0; i < count; i++) {
		if (!variants.RowIsValid(i)) {
			continue;
		}
		auto value = variants[i];
		if (value.IsNull() || value.IsMissing()) {
			continue;
		}
		auto type_id = value.GetTypeId();
		if (type_id != LogicalTypeId::STRUCT && type_id != LogicalTypeId::LIST) {
			row_texts[i] = RowText::ESCAPED;
		}
	}
}

bool QuotedChildCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	auto &cast_data = parameters.cast_data->Cast<QuotedChildCastData>();
	Vector varchar_values(LogicalType::VARCHAR, count);
	CastParameters child_parameters(parameters, cast_data.child_cast.GetCastData(), parameters.local_state);
	auto all_ok = cast_data.child_cast.Cast(source, varchar_values, count, child_parameters);

	vector<RowText> row_texts;
	GetRowTexts(source, cast_data.own_text, count, row_texts);

	auto values = varchar_values.Values<string_t>();
	auto writer = FlatVector::Writer<string_t>(result, count);
	for (idx_t i = 0; i < count; i++) {
		auto entry = values[i];
		if (!entry.IsValid()) {
			writer.WriteNull();
			continue;
		}
		auto &value = entry.GetValue();
		if (row_texts[i] == RowText::AS_IS) {
			writer.WriteValue(value);
			continue;
		}
		bool needs_quotes;
		auto length = row_texts[i] == RowText::OWN_TEXT
		                  ? VectorCastHelpers::CalculateOwnTextLength(value, needs_quotes)
		                  : VectorCastHelpers::CalculateEscapedStringLength<false>(value, needs_quotes);
		auto &result_str = writer.WriteEmptyString(length);
		VectorCastHelpers::WriteEscapedString<false>(result_str.GetDataWriteable(), value, needs_quotes);
		result_str.Finalize();
	}
	return all_ok;
}

} // namespace

void NestedToVarcharCast::WrapChildCast(BindCastInput &input, BoundCastInfo &child_cast,
                                        const LogicalType &child_type) {
	if (child_type.id() != LogicalTypeId::UNION && child_type.id() != LogicalTypeId::VARIANT) {
		return;
	}
	if (VectorCastHelpers::WritesOwnText(input, child_type)) {
		return;
	}
	vector<bool> own_text;
	if (child_type.id() == LogicalTypeId::UNION) {
		for (idx_t member_idx = 0; member_idx < UnionType::GetMemberCount(child_type); member_idx++) {
			own_text.push_back(
			    VectorCastHelpers::WritesOwnText(input, UnionType::GetMemberType(child_type, member_idx)));
		}
	}
	auto stability = child_cast.GetStability();
	auto fallible = child_cast.IsFallible();
	child_cast = BoundCastInfo(QuotedChildCast,
	                           make_uniq<QuotedChildCastData>(std::move(child_cast), child_type, std::move(own_text)),
	                           InitQuotedChildLocalState);
	child_cast.SetStability(stability);
	if (fallible) {
		child_cast.SetFallible();
	}
}

} // namespace duckdb
