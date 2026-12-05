#include "duckdb/function/cast/nested_to_varchar_cast.hpp"

#include "duckdb/common/types/variant_iterator.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/union_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/function/cast/vector_cast_helpers.hpp"

namespace duckdb {

namespace {

constexpr NestedChildText PLAIN_TEXT {VectorCastHelpers::CalculateStringLength, VectorCastHelpers::WriteString};
constexpr NestedChildText ESCAPED_TEXT {VectorCastHelpers::CalculateEscapedStringLength<false>,
                                        VectorCastHelpers::WriteEscapedString<false>};
constexpr NestedChildText OWN_TEXT {VectorCastHelpers::CalculateOwnTextLength,
                                    VectorCastHelpers::WriteEscapedString<false>};

bool WritesOwnText(BindCastInput &input, const LogicalType &type) {
	return type.IsNested() && type.HasAlias() && input.function_set.HasExactRegisteredCast(type, LogicalType::VARCHAR);
}

NestedChildText ChildText(BindCastInput &input, const LogicalType &type) {
	if (!type.IsNested()) {
		return ESCAPED_TEXT;
	}
	return WritesOwnText(input, type) ? OWN_TEXT : PLAIN_TEXT;
}

struct QuotedChildCastData : public BoundCastData {
	QuotedChildCastData(BoundCastInfo child_cast_p, vector<NestedChildText> member_texts_p)
	    : child_cast(std::move(child_cast_p)), member_texts(std::move(member_texts_p)) {
	}

	BoundCastInfo child_cast;
	//! How the members of a UNION are written
	vector<NestedChildText> member_texts;

public:
	unique_ptr<BoundCastData> Copy() const override {
		return make_uniq<QuotedChildCastData>(child_cast.Copy(), member_texts);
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

//! NULL values and nested values (a nested UNION member that doesn't write its own text, or a VARIANT OBJECT or ARRAY)
//! are written as they are
vector<reference<const NestedChildText>> GetRowTexts(const Vector &source, const vector<NestedChildText> &member_texts,
                                                     idx_t count) {
	vector<reference<const NestedChildText>> row_texts(count, PLAIN_TEXT);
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
			if (member_validity[member_idx]->IsValid(i)) {
				row_texts[i] = member_texts[member_idx];
			}
		}
		return row_texts;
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
			row_texts[i] = ESCAPED_TEXT;
		}
	}
	return row_texts;
}

bool QuotedChildCast(Vector &source, Vector &result, idx_t count, CastParameters &parameters) {
	auto &cast_data = parameters.cast_data->Cast<QuotedChildCastData>();
	Vector varchar_values(LogicalType::VARCHAR, count);
	CastParameters child_parameters(parameters, cast_data.child_cast.GetCastData(), parameters.local_state);
	auto all_ok = cast_data.child_cast.Cast(source, varchar_values, count, child_parameters);

	auto row_texts = GetRowTexts(source, cast_data.member_texts, count);
	auto values = varchar_values.Values<string_t>();
	auto writer = FlatVector::Writer<string_t>(result, count);
	for (idx_t i = 0; i < count; i++) {
		auto entry = values[i];
		if (!entry.IsValid()) {
			writer.WriteNull();
			continue;
		}
		auto &value = entry.GetValue();
		auto &text = row_texts[i].get();
		bool needs_quotes;
		auto &result_str = writer.WriteEmptyString(text.length(value, needs_quotes));
		text.write(result_str.GetDataWriteable(), value, needs_quotes);
		result_str.Finalize();
	}
	return all_ok;
}

} // namespace

NestedChildText NestedToVarcharCast::BindChildText(BindCastInput &input, const LogicalType &child_type,
                                                   optional_ptr<BoundCastInfo> child_cast) {
	const auto child_text = ChildText(input, child_type);
	const auto is_union = child_type.id() == LogicalTypeId::UNION;
	if ((!is_union && child_type.id() != LogicalTypeId::VARIANT) || WritesOwnText(input, child_type)) {
		return child_text;
	}
	vector<NestedChildText> member_texts;
	if (is_union) {
		for (idx_t member_idx = 0; member_idx < UnionType::GetMemberCount(child_type); member_idx++) {
			member_texts.push_back(ChildText(input, UnionType::GetMemberType(child_type, member_idx)));
		}
	}
	auto stability = child_cast->GetStability();
	auto fallible = child_cast->IsFallible();
	*child_cast =
	    BoundCastInfo(QuotedChildCast, make_uniq<QuotedChildCastData>(std::move(*child_cast), std::move(member_texts)),
	                  InitQuotedChildLocalState);
	child_cast->SetStability(stability);
	if (fallible) {
		child_cast->SetFallible();
	}
	return child_text;
}

} // namespace duckdb
