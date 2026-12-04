#include "duckdb/function/scalar/row_comparison.hpp"

#include "duckdb/common/algorithm.hpp"
#include "duckdb/common/bit_utils.hpp"
#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/common/swar.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/selection_vector.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/function/scalar/comparison_functions.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

namespace duckdb {

namespace {

struct RowComparisonData final : public FunctionData {
	explicit RowComparisonData(ExpressionType type_p) : type(type_p) {
	}

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<RowComparisonData>(type);
	}

	bool Equals(const FunctionData &other) const override {
		return type == other.Cast<RowComparisonData>().type;
	}

	ExpressionType type;
};

void CompareVectors(ExpressionType type, const Vector &left, const Vector &right, Vector &result) {
	switch (type) {
	case ExpressionType::COMPARE_LESSTHAN:
		VectorOperations::LessThan(left, right, result);
		break;
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		VectorOperations::LessThanEquals(left, right, result);
		break;
	case ExpressionType::COMPARE_GREATERTHAN:
		VectorOperations::GreaterThan(left, right, result);
		break;
	default:
		D_ASSERT(type == ExpressionType::COMPARE_GREATERTHANOREQUALTO);
		VectorOperations::GreaterThanEquals(left, right, result);
		break;
	}
}

constexpr idx_t ROW_MASK_WORDS = ValidityMask::STANDARD_ENTRY_COUNT;

bool EvaluatesForFree(const Expression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_REF:
	case ExpressionClass::BOUND_CONSTANT:
	case ExpressionClass::BOUND_PARAMETER:
		return true;
	default:
		return false;
	}
}

struct RowComparisonState final : public FunctionLocalState {
	RowComparisonState(ClientContext &context, const BoundFunctionExpression &expr) : tied_rows(STANDARD_VECTOR_SIZE) {
		const vector<LogicalType> types(2, LogicalType::BOOLEAN);
		scratch.Initialize(context, types);
		const auto &children = expr.GetChildren();
		const auto width = children.size() / 2;
		for (idx_t pair = 0; pair < width; pair++) {
			dense.push_back(pair == 0 ||
			                (EvaluatesForFree(*children[pair]) && EvaluatesForFree(*children[width + pair])));
		}
	}

	static unique_ptr<FunctionLocalState> Init(ExpressionState &state, const BoundFunctionExpression &expr,
	                                           FunctionData *bind_data) {
		return make_uniq<RowComparisonState>(state.GetContext(), expr);
	}

	DataChunk scratch;
	SelectionVector tied_rows;
	vector<bool> dense;
};

void PackComparison(const Vector &compared, idx_t count, uint64_t *holds, uint64_t *valid) {
	const auto words = (count + 63) / 64;
	if (compared.GetVectorType() == VectorType::CONSTANT_VECTOR) {
		const auto is_valid = !ConstantVector::IsNull(compared);
		const auto value = is_valid && ConstantVector::GetData<bool>(compared)[0];
		std::fill_n(holds, words, value ? ~uint64_t(0) : uint64_t(0));
		if (valid) {
			std::fill_n(valid, words, is_valid ? ~uint64_t(0) : uint64_t(0));
		}
		return;
	}
	const auto data = const_data_ptr_cast(FlatVector::GetData<bool>(compared));
	const auto full_words = count / 64;
	for (idx_t word = 0; word < full_words; word++) {
		uint64_t bits = 0;
		for (idx_t i = 0; i < 64 / SwarWord::SIZE; i++) {
			const auto bools = Load<uint64_t>(data + word * 64 + i * SwarWord::SIZE);
			bits |= SwarWord::PackFlags((bools & SwarWord::LSB) << 7) << (i * SwarWord::SIZE);
		}
		holds[word] = bits;
	}
	if (full_words != words) {
		uint64_t bits = 0;
		for (idx_t row = full_words * 64; row < count; row++) {
			bits |= uint64_t(data[row] & 1) << (row % 64);
		}
		holds[full_words] = bits;
	}
	if (valid) {
		const auto validity = FlatVector::Validity(compared).GetData();
		for (idx_t word = 0; word < words; word++) {
			valid[word] = validity ? validity[word] : ~uint64_t(0);
		}
	}
}

void ComparePair(RowComparisonState &lstate, ExpressionType type, const Vector &left, const Vector &right, idx_t count,
                 uint64_t *ordered, uint64_t *equal, uint64_t *valid) {
	auto &ordered_result = lstate.scratch.data[0];
	lstate.scratch.ResetColumn(0);
	CompareVectors(type, left, right, ordered_result);
	PackComparison(ordered_result, count, ordered, valid);
	if (equal) {
		auto &equal_result = lstate.scratch.data[1];
		lstate.scratch.ResetColumn(1);
		VectorOperations::Equals(left, right, equal_result);
		PackComparison(equal_result, count, equal, nullptr);
	}
}

bool CompareRows(DataChunk &args, ExpressionState &state, uint64_t *holds, uint64_t *nulls) {
	const auto type = state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<RowComparisonData>().type;
	const auto strict = type == ExpressionType::COMPARE_LESSTHAN || type == ExpressionType::COMPARE_LESSTHANOREQUALTO
	                        ? ExpressionType::COMPARE_LESSTHAN
	                        : ExpressionType::COMPARE_GREATERTHAN;
	const auto width = args.ColumnCount() / 2;
	D_ASSERT(width != 0);
	const auto count = args.size();
	const auto words = (count + 63) / 64;
	auto &lstate = ExecuteFunctionState::GetFunctionState(state)->Cast<RowComparisonState>();
	auto &executor = *state.root.executor;
	uint64_t tied[ROW_MASK_WORDS];
	uint64_t ordered[ROW_MASK_WORDS];
	uint64_t equal[ROW_MASK_WORDS];
	uint64_t valid[ROW_MASK_WORDS];
	std::fill_n(tied, words, ~uint64_t(0));
	if (count % 64 != 0) {
		tied[words - 1] = (uint64_t(1) << (count % 64)) - 1;
	}
	auto constant = true;
	for (idx_t pair = 0;; pair++) {
		const auto last = pair + 1 == width;
		auto &left = args.data[pair];
		auto &right = args.data[width + pair];
		uint64_t any_tied = 0;
		if (lstate.dense[pair]) {
			executor.ExecuteArgument(state, pair, nullptr, count, left);
			executor.ExecuteArgument(state, width + pair, nullptr, count, right);
			ComparePair(lstate, last ? type : strict, left, right, count, ordered, last ? nullptr : equal, valid);
			for (idx_t word = 0; word < words; word++) {
				const auto rows = tied[word];
				holds[word] |= rows & valid[word] & ordered[word];
				nulls[word] |= rows & ~valid[word];
				tied[word] = last ? 0 : rows & valid[word] & equal[word];
				any_tied |= tied[word];
			}
		} else {
			const auto tied_count = lstate.tied_rows.SelectMask(tied, count);
			executor.ExecuteArgument(state, pair, &lstate.tied_rows, tied_count, left);
			executor.ExecuteArgument(state, width + pair, &lstate.tied_rows, tied_count, right);
			ComparePair(lstate, last ? type : strict, left, right, tied_count, ordered, last ? nullptr : equal, valid);
			std::fill_n(tied, words, uint64_t(0));
			for (idx_t i = 0; i < tied_count; i++) {
				const auto row = lstate.tied_rows.get_index(i);
				const auto row_bit = uint64_t(1) << (row % 64);
				const auto bit = uint64_t(1) << (i % 64);
				if (!(valid[i / 64] & bit)) {
					nulls[row / 64] |= row_bit;
				} else if (ordered[i / 64] & bit) {
					holds[row / 64] |= row_bit;
				} else if (!last && (equal[i / 64] & bit)) {
					tied[row / 64] |= row_bit;
					any_tied = 1;
				}
			}
		}
		constant = constant && left.GetVectorType() == VectorType::CONSTANT_VECTOR &&
		           right.GetVectorType() == VectorType::CONSTANT_VECTOR;
		if (!any_tied) {
			break;
		}
	}
	return constant;
}

void RowComparisonFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	uint64_t holds[ROW_MASK_WORDS] {};
	uint64_t nulls[ROW_MASK_WORDS] {};
	const auto constant = CompareRows(args, state, holds, nulls);
	const auto count = args.size();
	if (constant) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
		ConstantVector::GetData<bool>(result)[0] = holds[0] & 1;
		ConstantVector::SetNull(result, (nulls[0] & 1) != 0);
		FlatVector::SetSize(result, count);
		return;
	}
	FlatVector::SetSize(result, count);
	auto data = FlatVector::GetDataMutable<bool>(result);
	for (idx_t row = 0; row < count; row++) {
		data[row] = (holds[row / 64] >> (row % 64)) & 1;
	}
	for (idx_t word = 0; word * 64 < count; word++) {
		for (auto bits = nulls[word]; bits != 0; bits &= bits - 1) {
			FlatVector::SetNull(result, word * 64 + CountZeros<uint64_t>::Trailing(bits), true);
		}
	}
}

idx_t RowComparisonSelect(DataChunk &args, ExpressionState &state, optional_ptr<const SelectionVector> sel,
                          optional_ptr<SelectionVector> true_sel, optional_ptr<SelectionVector> false_sel) {
	D_ASSERT(true_sel);
	uint64_t holds[ROW_MASK_WORDS] {};
	uint64_t nulls[ROW_MASK_WORDS] {};
	CompareRows(args, state, holds, nulls);
	const auto count = args.size();
	if (!false_sel) {
		return true_sel->SelectMask(holds, count, sel.get());
	}
	uint64_t fails[ROW_MASK_WORDS];
	for (idx_t word = 0; word * 64 < count; word++) {
		fails[word] = ~holds[word];
	}
	if (sel && false_sel->data() == sel->data()) {
		const auto true_count = true_sel->SelectMask(holds, count, sel.get());
		false_sel->SelectMask(fails, count, sel.get());
		return true_count;
	}
	false_sel->SelectMask(fails, count, sel.get());
	return true_sel->SelectMask(holds, count, sel.get());
}

unique_ptr<ParsedExpression> RowComparisonUnbind(FunctionUnbindInput &input) {
	const auto width = input.children.size() / 2;
	vector<unique_ptr<ParsedExpression>> left;
	vector<unique_ptr<ParsedExpression>> right;
	left.reserve(width);
	right.reserve(width);
	for (idx_t i = 0; i < input.children.size(); i++) {
		(i < width ? left : right).push_back(std::move(input.children[i]));
	}
	return make_uniq<ComparisonExpression>(input.expression.BindInfo()->Cast<RowComparisonData>().type,
	                                       make_uniq<FunctionExpression>("row", std::move(left)),
	                                       make_uniq<FunctionExpression>("row", std::move(right)));
}

string RowComparisonToString(FunctionToStringInput &input) {
	const auto width = input.children.size() / 2;
	const auto row = [&](idx_t first) {
		string result = "ROW(";
		for (idx_t i = first; i < first + width; i++) {
			result += (i == first ? "" : ", ") + input.children[i]->ToString();
		}
		return result + ")";
	};
	return StringUtil::Format("(%s %s %s)", row(0),
	                          ExpressionTypeToOperator(input.bind_data->Cast<RowComparisonData>().type), row(width));
}

unique_ptr<FunctionData> RowComparisonBind(BindScalarFunctionInput &input) {
	throw BinderException("%s is for internal use only", RowCompareFun::Name);
}

void RowComparisonSerialize(Serializer &serializer, const optional_ptr<FunctionData> bind_data,
                            const BoundScalarFunction &function) {
	serializer.WriteProperty(200, "comparison_type", bind_data->Cast<RowComparisonData>().type);
	serializer.WritePropertyWithDefault<bool>(201, "fallible",
	                                          function.GetErrorMode() == FunctionErrors::CAN_THROW_RUNTIME_ERROR);
}

unique_ptr<FunctionData> RowComparisonDeserialize(Deserializer &deserializer, BoundScalarFunction &function) {
	auto data = make_uniq<RowComparisonData>(deserializer.ReadProperty<ExpressionType>(200, "comparison_type"));
	if (deserializer.ReadPropertyWithDefault<bool>(201, "fallible")) {
		function.SetFallible();
	}
	return std::move(data);
}

ScalarFunction MakeRowComparison(vector<LogicalType> arguments) {
	ScalarFunction function(RowCompareFun::Name, std::move(arguments), LogicalType::BOOLEAN, RowComparisonFunction,
	                        RowComparisonBind);
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	function.SetLazyArguments(true);
	function.SetSelectCallback(RowComparisonSelect);
	function.SetInitStateCallback(RowComparisonState::Init);
	function.SetUnbindCallback(RowComparisonUnbind);
	function.SetToStringCallback(RowComparisonToString);
	function.SetSerializeCallback(RowComparisonSerialize);
	function.SetDeserializeCallback(RowComparisonDeserialize);
	return function;
}

} // namespace

ScalarFunction RowCompareFun::GetFunction() {
	auto function = MakeRowComparison({});
	function.GetSignature().AddArgs("args", LogicalType::ANY);
	return function;
}

unique_ptr<Expression> RowComparison::Create(ExpressionType type, vector<unique_ptr<Expression>> left,
                                             vector<unique_ptr<Expression>> right) {
	D_ASSERT(!left.empty() && left.size() == right.size());
	if (type == ExpressionType::COMPARE_EQUAL || type == ExpressionType::COMPARE_NOTEQUAL) {
		vector<unique_ptr<Expression>> comparisons;
		comparisons.reserve(left.size());
		for (idx_t i = 0; i < left.size(); i++) {
			comparisons.push_back(BoundComparisonExpression::Create(type, std::move(left[i]), std::move(right[i])));
		}
		if (comparisons.size() == 1) {
			return std::move(comparisons[0]);
		}
		auto conjunction = make_uniq<BoundConjunctionExpression>(
		    type == ExpressionType::COMPARE_EQUAL ? ExpressionType::CONJUNCTION_AND : ExpressionType::CONJUNCTION_OR);
		conjunction->GetChildrenMutable() = std::move(comparisons);
		return std::move(conjunction);
	}
	vector<LogicalType> arguments;
	vector<unique_ptr<Expression>> children;
	arguments.reserve(left.size() * 2);
	children.reserve(left.size() * 2);
	auto can_throw = false;
	for (auto *side : {&left, &right}) {
		for (auto &child : *side) {
			arguments.push_back(child->GetReturnType());
			can_throw = can_throw || child->CanThrow();
			children.push_back(std::move(child));
		}
	}
	auto function = MakeRowComparison(std::move(arguments));
	if (can_throw) {
		function.SetFallible();
	}
	return make_uniq<BoundFunctionExpression>(BoundScalarFunction(function), std::move(children),
	                                          make_uniq<RowComparisonData>(type));
}

} // namespace duckdb
