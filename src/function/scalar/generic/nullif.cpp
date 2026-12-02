#include "duckdb/function/scalar/generic_functions.hpp"

#include "duckdb/common/vector/array_vector.hpp"
#include "duckdb/common/vector/struct_vector.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"

namespace duckdb {

namespace {

struct NullIfBindData final : public FunctionData {
	explicit NullIfBindData(unique_ptr<Expression> collation_p) : collation(std::move(collation_p)) {
	}

	unique_ptr<Expression> collation;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<NullIfBindData>(collation->Copy());
	}

	bool Equals(const FunctionData &other) const override {
		return collation->Equals(*other.Cast<NullIfBindData>().collation);
	}
};

struct NullIfLocalState final : public FunctionLocalState {
	NullIfLocalState(ExpressionState &state, const Expression &collation, const LogicalType &type)
	    : executor(state.GetContext(), collation) {
		input.InitializeEmpty({type});
		auto &collated_type = collation.GetReturnType();
		collated.Initialize(state.GetAllocator(), {collated_type, collated_type});
	}

	static unique_ptr<FunctionLocalState> Init(ExpressionState &state, const BoundFunctionExpression &expr,
	                                           optional_ptr<const FunctionData> bind_data) {
		if (!bind_data) {
			return nullptr;
		}
		return make_uniq<NullIfLocalState>(state, *bind_data->Cast<NullIfBindData>().collation,
		                                   expr.GetChildren()[0]->GetReturnType());
	}

	void Collate(const Vector &source, idx_t count, Vector &target) {
		input.data[0].Reference(source);
		input.SetChildCardinality(count);
		executor.ExecuteExpression(input, target);
	}

	ExpressionExecutor executor;
	DataChunk input;
	DataChunk collated;
};

void NullIfResolveTypes(ResolveScalarFunctionTypesInput &input) {
	auto left_type = ExpressionBinder::GetExpressionReturnType(input.GetArgument(0));
	auto right_type = ExpressionBinder::GetExpressionReturnType(input.GetArgument(1));
	LogicalType compared_type;
	if (!BoundComparisonExpression::TryBindComparison(input.GetClientContext(), left_type, right_type, compared_type,
	                                                  ExpressionType::COMPARE_EQUAL, input.GetDecimalWidthLimit())) {
		throw BinderException("Cannot compare values of type %s and type %s - an explicit cast is required",
		                      left_type.ToString(), right_type.ToString());
	}
	compared_type = LogicalType::NormalizeType(compared_type);
	auto &bound_function = input.GetBoundFunction();
	bound_function.GetArguments()[0] = compared_type;
	bound_function.GetArguments()[1] = compared_type;
	bound_function.SetReturnType(compared_type);
}

unique_ptr<FunctionData> NullIfBind(BindScalarFunctionInput &input) {
	auto &compared_type = input.GetBoundFunction().GetReturnType();
	unique_ptr<Expression> collation = make_uniq<BoundReferenceExpression>(compared_type, storage_t(0));
	if (!ExpressionBinder::PushCollation(input.GetClientContext(), collation, compared_type,
	                                     CollationType::EQUALITY_COLLATIONS)) {
		return nullptr;
	}
	return make_uniq<NullIfBindData>(std::move(collation));
}

void OwnValidity(Vector &vector, idx_t count) {
	auto &validity = FlatVector::ValidityMutable(vector);
	validity.Copy(validity, count);
	switch (vector.GetType().InternalType()) {
	case PhysicalType::STRUCT:
		for (auto &child : StructVector::GetEntries(vector)) {
			OwnValidity(child, count);
		}
		break;
	case PhysicalType::ARRAY:
		OwnValidity(ArrayVector::GetChildMutable(vector), count * ArrayType::GetSize(vector.GetType()));
		break;
	default:
		break;
	}
}

void NullIfFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	const auto count = args.size();
	auto &value = args.data[0];
	reference<const Vector> left = value;
	reference<const Vector> right = args.data[1];
	auto local_state = ExecuteFunctionState::GetFunctionState(state);
	if (local_state) {
		auto &collation = local_state->Cast<NullIfLocalState>();
		collation.collated.Reset();
		collation.Collate(args.data[0], count, collation.collated.data[0]);
		collation.Collate(args.data[1], count, collation.collated.data[1]);
		left = collation.collated.data[0];
		right = collation.collated.data[1];
	}
	sel_t equal_data[STANDARD_VECTOR_SIZE];
	SelectionVector equal(equal_data, STANDARD_VECTOR_SIZE);
	const auto equal_count = VectorOperations::Equals(left, right, nullptr, count, &equal, nullptr);
	if (equal_count == 0) {
		result.Reference(value);
		return;
	}
	if (equal_count == count) {
		ConstantVector::SetNull(result, count_t(count));
		return;
	}
	value.Flatten();
	result.Slice(value, 0, count);
	OwnValidity(result, count);
	const auto physical_type = value.GetType().InternalType();
	if (physical_type == PhysicalType::STRUCT || physical_type == PhysicalType::ARRAY) {
		for (idx_t i = 0; i < equal_count; i++) {
			FlatVector::SetNull(result, equal.get_index(i), true);
		}
		return;
	}
	auto &validity = FlatVector::ValidityMutable(result);
	for (idx_t i = 0; i < equal_count; i++) {
		validity.SetInvalid(equal.get_index(i));
	}
}

unique_ptr<BaseStatistics> NullIfStats(ClientContext &context, FunctionStatisticsInput &input) {
	auto stats = input.child_stats[0].ToUnique();
	stats->Set(StatsInfo::CAN_HAVE_NULL_VALUES);
	return stats;
}

} // namespace

ScalarFunction NullIfFun::GetFunction() {
	ScalarFunction fun(NullIfFun::Name, {}, LogicalType::ANY, NullIfFunction, NullIfBind, NullIfStats,
	                   NullIfLocalState::Init);
	fun.SetResolveTypesCallback(NullIfResolveTypes);
	fun.GetSignature().AddParameter("a", LogicalType::ANY);
	fun.GetSignature().AddParameter("b", LogicalType::ANY);
	fun.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	return fun;
}

} // namespace duckdb
