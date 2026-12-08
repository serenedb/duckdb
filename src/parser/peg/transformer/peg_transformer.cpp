#include "duckdb/parser/peg/transformer/peg_transformer.hpp"

#include "duckdb/common/algorithm.hpp"
#include "duckdb/parser/expression_depth_check.hpp"
#include "duckdb/parser/peg/compiled_grammar.hpp"
#include "duckdb/parser/statement/multi_statement.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"

#include <absl/cleanup/cleanup.h>

namespace duckdb {

unique_ptr<ParsedExpression> StringLiteralParseResult::ToExpression() const {
	switch (string_type) {
	case SpecialStringCharacter::STANDARD:
	case SpecialStringCharacter::ESCAPE_STRING:
		return ConstantExpression::String(string(result));
	case SpecialStringCharacter::NATIONAL_STRING:
		return make_uniq<CastExpression>(LogicalType::VARCHAR, ConstantExpression::String(string(result)));
	case SpecialStringCharacter::HEXADECIMAL_STRING:
		// result contains raw hex digits (e.g. "FF" for X'FF')
		return ConstantExpression::Hex(string(result));
	case SpecialStringCharacter::BIT_STRING:
		return ConstantExpression::Bit(string(result));
	}
	return ConstantExpression::String(string(result));
}

TransformStep TransformStep::Child(TransformInput input) {
	return TransformStep(input, nullptr);
}

TransformStep TransformStep::Complete(arena_ptr<TransformResultValue> result) {
	D_ASSERT(result);
	return TransformStep(nullopt, std::move(result));
}

optional<TransformInput> TransformStep::GetChild() {
	return child;
}

arena_ptr<TransformResultValue> TransformStep::TakeResult() {
	D_ASSERT(!child);
	D_ASSERT(result);
	return std::move(result);
}

TransformInput TransformInput::Unwrap() const {
	if (GetRule()) {
		return *this;
	}
	// choices, present optionals and unnamed single-child groups carry no rule: unwrap to the rule-boundary node
	reference<ParseResult> target(parse_result);
	while (!target.get().GetRule()) {
		auto &node = target.get();
		if (node.type == ParseResultType::CHOICE) {
			target = node.Cast<ChoiceParseResult>().GetResult();
		} else if (node.type == ParseResultType::OPTIONAL && node.Cast<OptionalParseResult>().HasResult()) {
			target = node.Cast<OptionalParseResult>().GetResult();
		} else if (node.type == ParseResultType::LIST && node.Name().empty() &&
		           node.Cast<ListParseResult>().GetChildren().size() == 1) {
			target = node.Cast<ListParseResult>().GetChild(0);
		} else {
			break;
		}
	}
	auto &node = target.get();
	if (!node.GetRule()) {
		string description = ParseResultToString(node.type);
		if (node.type == ParseResultType::OPTIONAL) {
			description = "empty " + description;
		}
		if (!node.Name().empty()) {
			description += " '" + node.Name() + "'";
		}
		throw NotImplementedException("Cannot transform %s parse node: no grammar rule is associated with it",
		                              description);
	}
	return TransformInput(node);
}

GeneratedTransformProcess::GeneratedTransformProcess(PEGTransformer &transformer_p, TransformInput input,
                                                     const TransformFrameOps &info_p)
    : parse_result(input.parse_result), info(info_p), transformer(transformer_p) {
	if (!info.initialize || !info.finalize) {
		throw InternalException("Incomplete transformer process for rule '%s'", info.name);
	}
	info.initialize(transformer, *this);
}

GeneratedTransformProcess::~GeneratedTransformProcess() {
	for (idx_t i = 0; i < child_results.count; i++) {
		std::destroy_at(child_results.slots + i);
	}
}

void GeneratedTransformProcess::ThrowMissingResult(idx_t slot) const {
	throw InternalException("Missing transformer result for slot %llu in rule '%s'", slot, info.name);
}

void GeneratedTransformProcess::ThrowUnexpectedResultType(idx_t slot) const {
	throw InternalException("Unexpected transformer result type for slot %llu in rule '%s'", slot, info.name);
}

void GeneratedTransformProcess::ThrowInvalidChildSlot(idx_t slot) const {
	throw InternalException("Invalid transformer child slot %llu for rule '%s'", slot, info.name);
}

void GeneratedTransformProcess::ResizeChildSlots(idx_t count) {
	auto capacity = MaxValue(count, pending_count);
	auto data = transformer.process_allocator.AllocateAligned(count * sizeof(arena_ptr<TransformResultValue>) +
	                                                          capacity * sizeof(PendingChild));
	auto slots = reinterpret_cast<arena_ptr<TransformResultValue> *>(data);
	auto pending = reinterpret_cast<PendingChild *>(data + count * sizeof(arena_ptr<TransformResultValue>));
	for (idx_t i = 0; i < count; i++) {
		if (i < child_results.count) {
			new (slots + i) arena_ptr<TransformResultValue>(std::move(child_results.slots[i]));
		} else {
			new (slots + i) arena_ptr<TransformResultValue>();
		}
	}
	for (idx_t i = 0; i < child_results.count; i++) {
		std::destroy_at(child_results.slots + i);
	}
	for (idx_t i = 0; i < pending_count; i++) {
		new (pending + i) PendingChild(pending_children[i]);
	}
	child_results.slots = slots;
	child_results.count = count;
	pending_children = pending;
	pending_capacity = capacity;
}

void GeneratedTransformProcess::SetChildResult(idx_t slot, arena_ptr<TransformResultValue> result) {
	if (slot >= child_results.size()) {
		throw InternalException("Invalid transformer result slot %llu for rule '%s'", slot, info.name);
	}
	if (!result) {
		throw InternalException("Cannot set nullptr transformer result for slot %llu in rule '%s'", slot, info.name);
	}
	if (child_results[slot]) {
		throw InternalException("Duplicate transformer result for slot %llu in rule '%s'", slot, info.name);
	}
	child_results[slot] = std::move(result);
}

TransformStep GeneratedTransformProcess::NextStep() {
	if (pending_count > 0) {
		auto &child = pending_children[--pending_count];
		child_result_slot = child.slot;
		return TransformStep::Child(child.input);
	}
	auto result = info.finalize(transformer, *this);
	if (result) {
		completed = true;
		return TransformStep::Complete(std::move(result));
	}
	if (pending_count == 0) {
		throw InternalException("Transformer process for rule '%s' returned nullptr without requesting a child",
		                        info.name);
	}
	return NextStep();
}

FinalizeTransformProcess::FinalizeTransformProcess(PEGTransformer &transformer_p, ParseResult &parse_result_p,
                                                   transform_finalize_function_t finalize_p)
    : transformer(transformer_p), parse_result(parse_result_p), finalize(std::move(finalize_p)) {
}

TransformStep FinalizeTransformProcess::Resume(arena_ptr<TransformResultValue> child_result) {
	D_ASSERT(!completed);
	D_ASSERT(!child_result);
	auto result = finalize(transformer, parse_result);
	if (!result) {
		throw InternalException("Transformer for rule '%s' returned a nullptr", parse_result.Name());
	}
	completed = true;
	return TransformStep::Complete(std::move(result));
}

arena_ptr<TransformProcess> CompiledGrammarRule::StartTransform(PEGTransformer &transformer,
                                                                ParseResult &parse_result) const {
	if (!transform_process) {
		throw NotImplementedException("No transform process found for rule '%s'", parse_result.Name());
	}
	auto result = transform_process(transformer, parse_result);
	if (!result) {
		throw InternalException("Transform process factory for rule '%s' returned a nullptr", parse_result.Name());
	}
	return result;
}

TransformStep GeneratedTransformProcess::Resume(arena_ptr<TransformResultValue> child_result) {
	D_ASSERT(!completed);
	D_ASSERT(child_result_slot.IsValid() == bool(child_result));
	if (child_result) {
		SetChildResult(child_result_slot.GetIndex(), std::move(child_result));
		child_result_slot = optional_idx();
	}
	return NextStep();
}

TransformStackFrame::TransformStackFrame(TransformInput input)
    : rule(input.GetRule()), parse_result(input.parse_result) {
}

TransformStack::TransformStack(PEGTransformer &transformer_p)
    : transformer(transformer_p), caller(transformer_p.running_stack) {
	transformer.running_stack = *this;
}

TransformStack::~TransformStack() {
	while (!frames.empty()) {
		PopFrame();
	}
	transformer.running_stack = caller;
}

void TransformStack::PushFrame(TransformInput input) {
	// inline fast path: in-tree frames always carry a rule
	frames.emplace_back(input.GetRule() ? input : input.Unwrap());
	frames.back().process_arena_position = transformer.process_allocator.GetPosition();
}

void TransformStack::PopFrame() {
	const auto process_arena_position = frames.back().process_arena_position;
	frames.pop_back();
	transformer.process_allocator.Rewind(process_arena_position);
}

void TransformStack::InitializeFrame(TransformStackFrame &frame) {
	// PushFrame and ExecuteRecursive unwrap every input to a rule-bearing node or throw
	D_ASSERT(frame.rule);
	frame.process = frame.rule->StartTransform(transformer, frame.parse_result);
}

arena_ptr<TransformResultValue> TransformStack::ExecuteFrame(TransformStackFrame &frame) {
	if (!frame.process) {
		InitializeFrame(frame);
	}
	D_ASSERT(frame.process);
	auto step = frame.process->Resume(std::move(frame.child_result));
	auto child = step.GetChild();
	if (!child) {
		return step.TakeResult();
	}
	PushFrame(*child);
	return nullptr;
}

idx_t TransformStack::FinishFrame(TransformStackFrame &frame, TransformResultValue &result) {
	const auto result_height = frame.height + 1;
#ifdef D_ASSERT_IS_ENABLED
	transformer.VerifyResultHeight(frame.parse_result, result, result_height);
#endif
	transformer.SetResultLocation(frame.parse_result, result);
	return result_height;
}

template <class PROCESS>
arena_ptr<TransformResultValue> TransformStack::RunProcess(PROCESS &process, TransformStackFrame &frame) {
	arena_ptr<TransformResultValue> child_result;
	while (true) {
		auto step = process.Resume(std::move(child_result));
		auto child = step.GetChild();
		if (!child) {
			return step.TakeResult();
		}
		idx_t child_height;
		child_result = ExecuteRecursive(*child, child_height);
		frame.height = MaxValue(frame.height, child_height);
	}
}

arena_ptr<TransformResultValue> TransformStack::RunProcess(GeneratedTransformProcess &process,
                                                           TransformStackFrame &frame) {
	while (true) {
		while (process.HasPendingChild()) {
			idx_t slot;
			auto child = process.PopPendingChild(slot);
			idx_t child_height;
			auto child_result = ExecuteRecursive(child, child_height);
			frame.height = MaxValue(frame.height, child_height);
			process.SetChildResult(slot, std::move(child_result));
		}
		auto result = process.Finalize();
		if (result) {
			return result;
		}
		if (!process.HasPendingChild()) {
			throw InternalException("Transformer process for rule '%s' returned nullptr without requesting a child",
			                        process.info.name);
		}
	}
}

arena_ptr<TransformResultValue> TransformStack::ExecuteRecursive(TransformInput input, idx_t &result_height) {
	if (transformer.recursion_depth >= MAX_RECURSION_DEPTH) {
		return ExecuteFrames(input, result_height);
	}
	const auto process_arena_position = transformer.process_allocator.GetPosition();
	const auto parent = running;
	transformer.recursion_depth++;
	absl::Cleanup restore = [&] {
		running = parent;
		transformer.recursion_depth--;
		transformer.process_allocator.Rewind(process_arena_position);
	};
	TransformStackFrame frame(input.GetRule() ? input : input.Unwrap());
	frame.parent = parent;
	running = frame;
	arena_ptr<TransformResultValue> result;
	if (frame.rule->frame_ops) {
		GeneratedTransformProcess process(transformer, TransformInput {frame.parse_result}, *frame.rule->frame_ops);
		result = RunProcess(process, frame);
	} else {
		InitializeFrame(frame);
		result = RunProcess(*frame.process, frame);
	}
	result_height = FinishFrame(frame, *result);
	return result;
}

arena_ptr<TransformResultValue> TransformStack::ExecuteFrames(TransformInput input, idx_t &result_height) {
	D_ASSERT(frames.empty());
	absl::Cleanup pop_frames = [this] {
		while (!frames.empty()) {
			PopFrame();
		}
	};
	if (frames.capacity() == 0) {
		frames.reserve(32);
	}
	PushFrame(input);
	while (!frames.empty()) {
		auto result = ExecuteFrame(frames.back());
		if (!result) {
			continue;
		}
		const auto frame_height = FinishFrame(frames.back(), *result);
		PopFrame();
		if (frames.empty()) {
			result_height = frame_height;
			return result;
		}
		auto &parent = frames.back();
		D_ASSERT(!parent.child_result);
		parent.child_result = std::move(result);
		parent.height = MaxValue(parent.height, frame_height);
	}
	throw InternalException("Transformer stack completed without a result");
}

arena_ptr<TransformResultValue> TransformStack::Execute(TransformInput input) {
	D_ASSERT(frames.empty());
	idx_t result_height;
	auto result = ExecuteRecursive(input, result_height);
	auto &height = caller ? caller->RunningFrame().height : transformer.statement_height;
	height = MaxValue(height, result_height);
	return result;
}

PEGRuleId TransformStack::EnclosingRule(std::span<const PEGRuleId> skipped) const {
	auto enclosing = [&](const TransformStackFrame &frame) {
		return std::find(skipped.begin(), skipped.end(), frame.rule->rule_id) == skipped.end();
	};
	for (auto stack = this; stack; stack = stack->caller.get()) {
		for (idx_t i = stack->frames.size(); i > 0; i--) {
			if (enclosing(stack->frames[i - 1])) {
				return stack->frames[i - 1].rule->rule_id;
			}
		}
		for (auto frame = stack->running; frame; frame = frame->parent) {
			if (enclosing(*frame)) {
				return frame->rule->rule_id;
			}
		}
	}
	return PEGRuleId::INVALID;
}

#ifdef DEBUG
string TransformStack::FormatStack() const {
	vector<reference<const TransformStackFrame>> chain;
	for (auto frame = running; frame; frame = frame->parent) {
		chain.push_back(*frame);
	}
	std::reverse(chain.begin(), chain.end());
	for (auto &frame : frames) {
		chain.push_back(frame);
	}
	stringstream result;
	for (idx_t i = 0; i < chain.size(); i++) {
		if (i > 0) {
			result << "\n";
		}
		auto &parse_result = chain[i].get().parse_result;
		result << "#" << i << " " << parse_result.Name();
		auto offset = parse_result.GetOffset();
		if (offset.IsValid()) {
			result << " offset=" << offset.GetIndex();
		}
	}
	return result.str();
}
#endif

arena_ptr<TransformResultValue> PEGTransformer::TransformInternal(ParseResult &parse_result) {
	TransformStack stack(*this);
	return stack.Execute(TransformInput(parse_result));
}

void PEGTransformer::AddDepth(idx_t levels) {
	running_stack->RunningFrame().height += levels;
}

#ifdef D_ASSERT_IS_ENABLED
void PEGTransformer::VerifyResultHeight(const ParseResult &parse_result, TransformResultValue &result, idx_t height) {
	DUCKDB_DEBUG_VERIFY_GUARD();
	ExpressionDepthCheck measure;
	auto verify = [&](ParsedExpression *expr) {
		if (expr) {
			measure.Verify(*expr);
		}
	};
	if (auto expr = TryGetTransformResult<unique_ptr<ParsedExpression>>(result)) {
		verify(expr->get());
	} else if (auto window = TryGetTransformResult<unique_ptr<WindowExpression>>(result)) {
		verify(window->get());
	} else if (auto list = TryGetTransformResult<vector<unique_ptr<ParsedExpression>>>(result)) {
		for (auto &entry : *list) {
			verify(entry.get());
		}
	} else if (auto named = TryGetTransformResult<pair<Identifier, unique_ptr<ParsedExpression>>>(result)) {
		verify(named->second.get());
	} else if (auto named_string = TryGetTransformResult<pair<string, unique_ptr<ParsedExpression>>>(result)) {
		verify(named_string->second.get());
	}
	if (measure.deepest > height) {
		throw InternalException("Rule %s built an expression %llu levels deep at height %llu", parse_result.Name(),
		                        measure.deepest, height);
	}
}
#endif

const CompiledGrammarRule &PEGTransformer::GetRule(PEGRuleId rule_id) const {
	auto rule = grammar.GetRule(rule_id);
	if (!rule) {
		auto rule_name = PEGRuleIdToString(rule_id);
		throw InternalException("No registered data exists for rule '%s'", rule_name ? rule_name : "<runtime rule>");
	}
	return *rule;
}

const CompiledGrammarRule &PEGTransformer::GetRule(const string &rule_name) const {
	auto rule = grammar.GetRule(rule_name);
	if (!rule) {
		throw InternalException("No registered data exists for rule '%s'", rule_name);
	}
	return *rule;
}

void PEGTransformer::SetResultLocation(ParseResult &parse_result, TransformResultValue &result) {
	if (!parse_result.GetOffset().IsValid()) {
		return;
	}
	auto expression_result = TryGetTransformResult<unique_ptr<ParsedExpression>>(result);
	if (expression_result && *expression_result && !(*expression_result)->HasQueryLocation()) {
		SetQueryLocation(**expression_result, parse_result.GetLocation());
		return;
	}
	auto table_ref_result = TryGetTransformResult<unique_ptr<TableRef>>(result);
	if (table_ref_result && *table_ref_result && !(*table_ref_result)->query_location.IsValid()) {
		SetQueryLocation(**table_ref_result, parse_result.GetLocation());
	}
	auto base_table_result = TryGetTransformResult<unique_ptr<BaseTableRef>>(result);
	if (base_table_result && *base_table_result && !(*base_table_result)->query_location.IsValid()) {
		SetQueryLocation(**base_table_result, parse_result.GetLocation());
	}
}

void PEGTransformer::ParamTypeCheck(PreparedParamType last_type, PreparedParamType new_type) {
	// Mixing positional/auto-increment and named parameters is not supported
	if (last_type == PreparedParamType::INVALID) {
		return;
	}
	if (last_type == PreparedParamType::NAMED) {
		if (new_type != PreparedParamType::NAMED) {
			throw NotImplementedException("Mixing named and positional parameters is not supported yet");
		}
	}
	if (last_type != PreparedParamType::NAMED) {
		if (new_type == PreparedParamType::NAMED) {
			throw NotImplementedException("Mixing named and positional parameters is not supported yet");
		}
	}
}

bool PEGTransformer::GetParam(const Identifier &identifier, idx_t &index, PreparedParamType type) {
	ParamTypeCheck(last_param_type, type);
	auto entry = named_parameter_map.find(identifier);
	if (entry == named_parameter_map.end()) {
		return false;
	}
	index = entry->second;
	return true;
}

void PEGTransformer::SetParam(const Identifier &identifier, idx_t index, PreparedParamType type) {
	ParamTypeCheck(last_param_type, type);
	last_param_type = type;
	D_ASSERT(!named_parameter_map.count(identifier));
	named_parameter_map[identifier] = index;
}

void PEGTransformer::ClearParameters() {
	prepared_statement_parameter_index = 0;
	last_param_type = PreparedParamType::INVALID;
	named_parameter_map.clear();
	has_anonymous_parameters = false;
}

void PEGTransformer::Clear() {
	ClearParameters();
	pivot_entries.clear();
	stored_cte_map.clear();
	window_clauses.clear();
}

idx_t PEGTransformer::ParamCount() const {
	return prepared_statement_parameter_index;
}

void PEGTransformer::SetParamCount(idx_t new_count) {
	prepared_statement_parameter_index = new_count;
}

unique_ptr<SQLStatement> PEGTransformer::GenerateCreateEnumStmt(unique_ptr<CreatePivotEntry> entry) {
	auto result = make_uniq<CreateStatement>();
	auto info = make_uniq<CreateTypeInfo>();
	info->temporary = true;
	info->internal = false;
	info->SetQualifiedName(QualifiedName(Identifier(std::move(entry->enum_name))));
	info->on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;

	// generate the query that will result in the enum creation
	unique_ptr<QueryNode> subselect;
	if (!entry->subquery) {
		auto select_node = std::move(entry->base);
		auto columnref = entry->column->Copy();
		auto cast = make_uniq<CastExpression>(LogicalType::VARCHAR, std::move(columnref));
		select_node->select_list.push_back(std::move(cast));

		auto is_not_null =
		    make_uniq<OperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL, std::move(entry->column));
		select_node->where_clause = std::move(is_not_null);

		// order by the column
		select_node->modifiers.push_back(make_uniq<DistinctModifier>());
		auto modifier = make_uniq<OrderModifier>();
		modifier->orders.emplace_back(OrderType::ASCENDING, OrderByNullType::ORDER_DEFAULT,
		                              ConstantExpression::Integer(1));
		select_node->modifiers.push_back(std::move(modifier));
		subselect = std::move(select_node);
	} else {
		subselect = std::move(entry->subquery);
	}

	auto select = make_uniq<SelectStatement>();
	select->node = std::move(subselect);
	info->query = std::move(select);
	info->type = LogicalType::INVALID;

	result->info = std::move(info);
	return std::move(result);
}

unique_ptr<SQLStatement> PEGTransformer::CreatePivotStatement(unique_ptr<SQLStatement> statement) {
	auto result = make_uniq<MultiStatement>();
	for (auto &pivot : pivot_entries) {
		if (pivot->has_parameters) {
			throw ParserException(
			    "PIVOT statements with pivot elements extracted from the data cannot have parameters in their source.\n"
			    "In order to use parameters the PIVOT values must be manually specified, e.g.:\n"
			    "PIVOT ... ON %s IN (val1, val2, ...)",
			    pivot->column->ToString());
		}
		auto enum_stmt = GenerateCreateEnumStmt(std::move(pivot));
		enum_stmt->query = enum_stmt->ToString();
		result->statements.push_back(std::move(enum_stmt));
	}
	result->stmt_location = statement->stmt_location;
	statement->query = statement->ToString();
	result->written_statement = result->statements.size();
	result->statements.push_back(std::move(statement));
	return std::move(result);
}

void PEGTransformer::PivotEntryCheck(const string &type) {
	if (!pivot_entries.empty()) {
		throw ParserException(
		    "PIVOT statements with pivot elements extracted from the data cannot be used in %ss.\nIn order to use "
		    "PIVOT in a %s the PIVOT values must be manually specified, e.g.:\nPIVOT ... ON %s IN (val1, val2, ...)",
		    type, type, pivot_entries[0]->column->ToString());
	}
}

void PEGTransformer::ExtractCTEsRecursive(CommonTableExpressionMap &cte_map) {
	// Traverse the stack from the most recent scope back to the global scope
	// Use reverse iterator if you push new scopes to the back
	for (auto it = stored_cte_map.rbegin(); it != stored_cte_map.rend(); ++it) {
		auto &current_scope = it->get();
		for (auto &entry : current_scope.map) {
			// Check if this CTE name is already in our result map
			if (cte_map.map.find(entry.first) == cte_map.map.end()) {
				cte_map.map[entry.first] = entry.second->Copy();
			}
		}
	}
}

bool PEGTransformer::IsWindowFrameDefault(WindowBoundary start, WindowBoundary end) {
	bool start_is_default = (start == WindowBoundary::UNBOUNDED_PRECEDING);
	bool end_is_default = (end == WindowBoundary::CURRENT_ROW_RANGE);
	return start_is_default && end_is_default;
}

void PEGTransformer::RegisterWindowClause(const Identifier &window_name, const WindowExpression &window) {
	if (window_clauses.empty()) {
		throw InternalException("WINDOW clause registered outside of a SELECT");
	}
	auto &current_windows = window_clauses.back();
	if (current_windows.find(window_name) != current_windows.end()) {
		throw ParserException("window %s is already defined", window_name);
	}
	current_windows[window_name] = {unique_ptr_cast<ParsedExpression, WindowExpression>(window.Copy()),
	                                running_stack->RunningFrame().height};
}

unique_ptr<WindowExpression> PEGTransformer::GetWindowClause(const Identifier &window_name) {
	if (window_clauses.empty()) {
		throw ParserException("window %s does not exist", window_name);
	}
	auto &current_windows = window_clauses.back();
	auto it = current_windows.find(window_name);
	if (it == current_windows.end()) {
		throw ParserException("window %s does not exist", window_name);
	}
	auto &height = running_stack->RunningFrame().height;
	height = MaxValue(height, it->second.height);
	return unique_ptr_cast<ParsedExpression, WindowExpression>(it->second.window->Copy());
}

void PEGTransformer::AddSelectAlias(const ParsedExpression &expression, const Identifier &alias) {
	switch (expression.GetExpressionClass()) {
	case ExpressionClass::CONSTANT:
	case ExpressionClass::PARAMETER:
		return;
	case ExpressionClass::COLUMN_REF:
		if (!MayStandForExpression(expression.Cast<ColumnRefExpression>())) {
			return;
		}
		break;
	default:
		break;
	}
	select_aliases.push_back(alias);
}

bool PEGTransformer::MayStandForExpression(const ColumnRefExpression &column) const {
	if (options.function_body) {
		return true;
	}
	auto &names = column.ColumnNames();
	if (names.size() > 2 || (names.size() == 2 && !(names[0] == "alias"))) {
		return false;
	}
	if (in_window_definition || star_aliases) {
		return true;
	}
	return std::find(select_aliases.begin(), select_aliases.end(), names.back()) != select_aliases.end();
}

void PEGTransformer::SetQueryLocation(ParsedExpression &expr, QueryLocation query_location) {
	expr.SetQueryLocation(query_location);
}

void PEGTransformer::SetQueryLocation(TableRef &ref, QueryLocation query_location) {
	ref.query_location = query_location;
}

} // namespace duckdb
