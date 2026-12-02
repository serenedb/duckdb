#include "duckdb/common/vector/array_vector.hpp"
#include "core_functions/scalar/array_functions.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

namespace duckdb {

//! Read the elements of an array into a contiguous buffer - throws if any of them are NULL
template <class TYPE>
static void ReadArrayElements(const VectorIterator<TYPE> &child_values, idx_t offset, idx_t array_size, TYPE *target,
                              const char *side, const Identifier &func_name) {
	for (idx_t i = 0; i < array_size; i++) {
		auto entry = child_values[offset + i];
		if (!entry.IsValid()) {
			throw InvalidInputException(
			    StringUtil::Format("%s: %s argument can not contain NULL values", SQLIdentifier(func_name), side));
		}
		target[i] = entry.GetValue();
	}
}

//------------------------------------------------------------------------------
// Element-wise combine functions
//------------------------------------------------------------------------------
// Given two arrays of the same size, combine their elements into a single array
// of the same size as the input arrays.
namespace {
struct CrossProductOp {
	template <class TYPE>
	static void Operation(const TYPE *lhs_data, const TYPE *rhs_data, TYPE *res_data, idx_t size) {
		D_ASSERT(size == 3);

		auto lx = lhs_data[0];
		auto ly = lhs_data[1];
		auto lz = lhs_data[2];

		auto rx = rhs_data[0];
		auto ry = rhs_data[1];
		auto rz = rhs_data[2];

		res_data[0] = ly * rz - lz * ry;
		res_data[1] = lz * rx - lx * rz;
		res_data[2] = lx * ry - ly * rx;
	}
};
} // namespace

template <class TYPE, class OP, idx_t N>
static void ArrayFixedCombine(DataChunk &args, ExpressionState &state, Vector &result) {
	const auto &lstate = state.Cast<ExecuteFunctionState>();
	const auto &expr = lstate.expr.Cast<BoundFunctionExpression>();
	const auto &func_name = expr.Function().GetName();

	const auto count = args.size();
	auto lhs_values = ArrayVector::GetChild(args.data[0]).Values<TYPE>();
	auto rhs_values = ArrayVector::GetChild(args.data[1]).Values<TYPE>();
	auto &res_child = ArrayVector::GetChildMutable(result);

	UnifiedVectorFormat lhs_format;
	UnifiedVectorFormat rhs_format;

	args.data[0].ToUnifiedFormat(lhs_format);
	args.data[1].ToUnifiedFormat(rhs_format);

	auto res_data = FlatVector::GetDataMutable<TYPE>(res_child);
	TYPE lhs_data[N];
	TYPE rhs_data[N];

	for (idx_t i = 0; i < count; i++) {
		const auto lhs_idx = lhs_format.sel->get_index(i);
		const auto rhs_idx = rhs_format.sel->get_index(i);

		if (!lhs_format.validity.RowIsValid(lhs_idx) || !rhs_format.validity.RowIsValid(rhs_idx)) {
			FlatVector::SetNull(result, i, true);
			continue;
		}

		ReadArrayElements(lhs_values, lhs_idx * N, N, lhs_data, "left", func_name);
		ReadArrayElements(rhs_values, rhs_idx * N, N, rhs_data, "right", func_name);
		OP::Operation(lhs_data, rhs_data, res_data + i * N, N);
	}

	if (count == 1) {
		result.SetVectorType(VectorType::CONSTANT_VECTOR);
	}
}

ScalarFunctionSet ArrayCrossProductFun::GetFunctions() {
	ScalarFunctionSet set("array_cross_product");

	auto float_array = LogicalType::ARRAY(LogicalType::FLOAT, 3);
	auto double_array = LogicalType::ARRAY(LogicalType::DOUBLE, 3);

	ScalarFunction float_fun({}, float_array, ArrayFixedCombine<float, CrossProductOp, 3>);
	float_fun.GetSignature().AddParameter("array1", float_array).AddParameter("array2", float_array);
	set.AddFunction(float_fun);

	ScalarFunction double_fun({}, double_array, ArrayFixedCombine<double, CrossProductOp, 3>);
	double_fun.GetSignature().AddParameter("array1", double_array).AddParameter("array2", double_array);
	set.AddFunction(double_fun);

	set.SetFallible();

	return set;
}

} // namespace duckdb
