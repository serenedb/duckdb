#include "duckdb/parser/peg/transformer/peg_transformer.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/default_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/main/settings.hpp"

namespace duckdb {

unique_ptr<SQLStatement> PEGTransformerFactory::TransformResetStatement(PEGTransformer &transformer,
                                                                        const SettingInfo &reset_target) {
	// PG-compat: RESET LOCAL is handled by PhysicalReset at execution time
	// (rejected outside a transaction with the canonical PG error). The
	// upstream PEG transformer's NotImplemented throw is removed to keep
	// parity with the v2026.05.18 libpg_query path.
	return make_uniq<ResetVariableStatement>(reset_target.name, reset_target.scope);
}

// ResetAliasedSetting <- ('TRANSACTION' 'ISOLATION' 'LEVEL') / ('SESSION' 'AUTHORIZATION') / ('TIME' 'ZONE')
// PG-compat: RESET takes the same multi-word aliases as SHOW. Map each to
// its underlying GUC name; the case-insensitive setting lookup picks up the
// canonical-cased registration (TimeZone) on its own.
SettingInfo PEGTransformerFactory::TransformResetAliasedSetting(PEGTransformer &transformer,
                                                                ParseResult &choice_result) {
	auto &first_kw = choice_result.Cast<ListParseResult>().Child<KeywordParseResult>(0).keyword;

	SettingInfo info;
	if (StringUtil::CIEquals(first_kw, "TRANSACTION")) {
		info.name = "transaction_isolation";
	} else if (StringUtil::CIEquals(first_kw, "SESSION")) {
		info.name = "session_authorization";
	} else {
		info.name = "timezone";
	}
	return info;
}

// ResetAll <- ('LOCAL' 'ALL') / 'ALL'
// PhysicalReset::GetDataInternal dispatches to ResetAll(...) when the
// target name is empty, so emit a SettingInfo with an empty name. The
// LOCAL variant flags scope=LOCAL so PhysicalReset can transaction-bound it.
SettingInfo PEGTransformerFactory::TransformResetAll(PEGTransformer &transformer, ParseResult &parse_result) {
	SettingInfo result;
	result.name = "";
	if (parse_result.type == ParseResultType::LIST) {
		// First alternative: 'LOCAL' 'ALL' keywords.
		result.scope = SetScope::LOCAL;
	}
	return result;
}

// SetTransactionIsolation <- 'TRANSACTION' 'ISOLATION' 'LEVEL' IsolationLevel
// Maps to PG's SET TRANSACTION ISOLATION LEVEL ...; we forward the parsed level
// into serenedb's existing "transaction_isolation" client setting, whose
// SetLocal callback enforces "must be inside a transaction".
unique_ptr<SetStatement>
PEGTransformerFactory::TransformSetTransactionIsolation(PEGTransformer &transformer,
                                                        const TransactionIsolationLevel &isolation_level) {
	auto level = EnumUtil::ToChars(isolation_level);
	return make_uniq<SetVariableStatement>("transaction_isolation", ConstantExpression::String(level),
	                                       SetScope::AUTOMATIC);
}

// SetSessionCharacteristics <- 'SESSION' 'CHARACTERISTICS' 'AS' 'TRANSACTION' 'ISOLATION' 'LEVEL' IsolationLevel
// Maps to PG's SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL ...;
// forwarded into serenedb's "default_transaction_isolation" setting, which is
// what BEGIN reads as the default for new transactions.
unique_ptr<SetStatement>
PEGTransformerFactory::TransformSetSessionCharacteristics(PEGTransformer &transformer,
                                                          const TransactionIsolationLevel &isolation_level) {
	auto level = EnumUtil::ToChars(isolation_level);
	return make_uniq<SetVariableStatement>("default_transaction_isolation", ConstantExpression::String(level),
	                                       SetScope::AUTOMATIC);
}

// SetAssignment <- VariableAssign VariableList
vector<unique_ptr<ParsedExpression>>
PEGTransformerFactory::TransformSetAssignment(PEGTransformer &transformer,
                                              vector<unique_ptr<ParsedExpression>> variable_list) {
	return variable_list;
}

Identifier PEGTransformerFactory::TransformSettingPath(PEGTransformer &transformer, ParseResult &parse_result) {
	auto &list_pr = parse_result.Cast<ListParseResult>();
	string name = list_pr.Child<IdentifierParseResult>(0).identifier.GetIdentifierName();
	auto &parts = list_pr.Child<OptionalParseResult>(1);
	if (parts.HasResult()) {
		for (auto &part : parts.GetResult().Cast<RepeatParseResult>().GetChildren()) {
			name += ".";
			name +=
			    transformer.Transform<Identifier>(part.get().Cast<ListParseResult>().GetChild(1)).GetIdentifierName();
		}
	}
	return Identifier(std::move(name));
}

// SetSetting <- SettingScope? SettingName
SettingInfo PEGTransformerFactory::TransformSetSetting(PEGTransformer &transformer,
                                                       const optional<SetScope> &setting_scope,
                                                       const Identifier &setting_name) {
	SettingInfo result;
	result.name = setting_name;
	if (setting_scope) {
		result.scope = *setting_scope;
	}
	return result;
}

// SetStatement <- 'SET' SetAssignmentOrTimeZone
unique_ptr<SQLStatement>
PEGTransformerFactory::TransformSetStatement(PEGTransformer &transformer,
                                             unique_ptr<SetStatement> set_assignment_or_time_zone) {
	return std::move(set_assignment_or_time_zone);
}

// SetSchema <- 'SCHEMA' StringLiteral
unique_ptr<SetStatement> PEGTransformerFactory::TransformSetSchema(PEGTransformer &transformer,
                                                                   const string &string_literal) {
	auto value = ConstantExpression::String(string_literal);
	return make_uniq<SetVariableStatement>("schema", std::move(value), SetScope::AUTOMATIC);
}

// ZoneLocal <- 'LOCAL'
unique_ptr<ParsedExpression> PEGTransformerFactory::TransformZoneLocal(PEGTransformer &transformer) {
	return make_uniq<DefaultExpression>();
}

// ZoneDefault <- 'DEFAULT'
unique_ptr<ParsedExpression> PEGTransformerFactory::TransformZoneDefault(PEGTransformer &transformer) {
	return make_uniq<DefaultExpression>();
}

// ZoneStringLiteral <- StringLiteral
unique_ptr<ParsedExpression> PEGTransformerFactory::TransformZoneStringLiteral(PEGTransformer &transformer,
                                                                               const string &string_literal) {
	return ConstantExpression::String(string_literal);
}

// ZoneIdentifier <- Identifier
unique_ptr<ParsedExpression> PEGTransformerFactory::TransformZoneIdentifier(PEGTransformer &transformer,
                                                                            const Identifier &identifier) {
	return ConstantExpression::String(identifier.GetIdentifierName());
}

// SetTimeZone <- 'TIME' 'ZONE' ZoneValue
unique_ptr<SetStatement> PEGTransformerFactory::TransformSetTimeZone(PEGTransformer &transformer,
                                                                     unique_ptr<ParsedExpression> zone_value) {
	if (zone_value->GetExpressionClass() == ExpressionClass::DEFAULT) {
		return make_uniq<ResetVariableStatement>("timezone", SetScope::AUTOMATIC);
	}
	return make_uniq<SetVariableStatement>("timezone", std::move(zone_value), SetScope::AUTOMATIC);
}

// SetRole <- 'ROLE' RoleSpec
// Routes to the `role` extension setting (registered in serenedb's
// server/query/config_variables.cpp with a NoOverwrite callback so the
// value flows into session state but doesn't perform real role-switch).
unique_ptr<SetStatement> PEGTransformerFactory::TransformSetRole(PEGTransformer &transformer,
                                                                 unique_ptr<ParsedExpression> role_spec) {
	if (role_spec->GetExpressionClass() == ExpressionClass::DEFAULT) {
		return make_uniq<ResetVariableStatement>("role", SetScope::AUTOMATIC);
	}
	return make_uniq<SetVariableStatement>("role", std::move(role_spec), SetScope::AUTOMATIC);
}

// SetSessionAuthorization <- 'SESSION' 'AUTHORIZATION' RoleSpec
// Routes to the `session_authorization` setting. Same NoOverwrite shape as
// SET ROLE.
unique_ptr<SetStatement>
PEGTransformerFactory::TransformSetSessionAuthorization(PEGTransformer &transformer,
                                                        unique_ptr<ParsedExpression> role_spec) {
	return TransformSetScopedSessionAuthorization(transformer, SetScope::AUTOMATIC, std::move(role_spec));
}

unique_ptr<SetStatement>
PEGTransformerFactory::TransformSetScopedSessionAuthorization(PEGTransformer &transformer, const SetScope &role_scope,
                                                              unique_ptr<ParsedExpression> role_spec) {
	if (role_spec->GetExpressionClass() == ExpressionClass::DEFAULT) {
		return make_uniq<ResetVariableStatement>("session_authorization", role_scope);
	}
	return make_uniq<SetVariableStatement>("session_authorization", std::move(role_spec), role_scope);
}

// SetVariable <- VariableScope Identifier
SettingInfo PEGTransformerFactory::TransformSetVariable(PEGTransformer &transformer, const SetScope &variable_scope,
                                                        const Identifier &identifier) {
	SettingInfo result;
	result.name = identifier;
	result.scope = variable_scope;
	return result;
}

// StandardAssignment <- SetVariableOrSetting SetAssignment
unique_ptr<SetStatement>
PEGTransformerFactory::TransformStandardAssignment(PEGTransformer &transformer,
                                                   const SettingInfo &set_variable_or_setting,
                                                   vector<unique_ptr<ParsedExpression>> set_assignment) {
	// PG-compat: SET LOCAL is enforced at PhysicalSet::SetVariable
	// (transaction-bound). Don't reject at parse time -- that's a regression
	// from the upstream PEG transformer; v2026.05.18's libpg_query path
	// passed the scope through.
	if (set_assignment.size() > 1) {
		throw ParserException("SET %s takes only one argument", set_variable_or_setting.name.GetIdentifierName());
	}
	auto value = std::move(set_assignment[0]);
	if (value->GetExpressionClass() == ExpressionClass::COLUMN_REF) {
		// SET value cannot be a column reference
		auto &col_ref = value->Cast<ColumnRefExpression>();
		value = ConstantExpression::String(col_ref.GetColumnName().GetIdentifierName());
	} else if (value->GetExpressionClass() == ExpressionClass::DEFAULT) {
		return make_uniq<ResetVariableStatement>(set_variable_or_setting.name, set_variable_or_setting.scope);
	}
	return make_uniq<SetVariableStatement>(set_variable_or_setting.name, std::move(value),
	                                       set_variable_or_setting.scope);
}

// SetValueOn <- 'ON'
unique_ptr<ParsedExpression> PEGTransformerFactory::TransformSetValueOn(PEGTransformer &transformer) {
	return ConstantExpression::String("on");
}

// SetValueOff <- 'OFF'
unique_ptr<ParsedExpression> PEGTransformerFactory::TransformSetValueOff(PEGTransformer &transformer) {
	return ConstantExpression::String("off");
}

// VariableList <- List(SetValue)
vector<unique_ptr<ParsedExpression>>
PEGTransformerFactory::TransformVariableList(PEGTransformer &transformer,
                                             vector<unique_ptr<ParsedExpression>> set_value) {
	return set_value;
}

// VariableScope <- 'VARIABLE'
SetScope PEGTransformerFactory::TransformVariableScope(PEGTransformer &transformer) {
	return SetScope::VARIABLE;
}

// LocalScope <- 'LOCAL'
SetScope PEGTransformerFactory::TransformLocalScope(PEGTransformer &transformer) {
	return SetScope::LOCAL;
}

// SessionScope <- 'SESSION'
SetScope PEGTransformerFactory::TransformSessionScope(PEGTransformer &transformer) {
	return SetScope::SESSION;
}

// GlobalScope <- 'GLOBAL'
SetScope PEGTransformerFactory::TransformGlobalScope(PEGTransformer &transformer) {
	return SetScope::GLOBAL;
}

static unique_ptr<ParsedExpression> TimeZoneFromInterval(const string &literal) {
	interval_t offset;
	if (!Interval::FromString(literal, offset)) {
		throw InvalidInputException("invalid input syntax for type interval: \"%s\"", literal);
	}
	if (offset.months != 0 || offset.days != 0) {
		throw InvalidInputException("invalid interval value for time zone: %s not allowed",
		                            offset.months != 0 ? "month" : "day");
	}
	const auto minutes = offset.micros / Interval::MICROS_PER_MINUTE;
	if (minutes <= -Interval::HOURS_PER_DAY * Interval::MINS_PER_HOUR ||
	    minutes >= Interval::HOURS_PER_DAY * Interval::MINS_PER_HOUR) {
		throw InvalidInputException("invalid interval value for time zone: UTC timezone offset is out of range");
	}
	return ConstantExpression::String("GMT" + Time::ToUTCOffset(static_cast<int>(minutes / Interval::MINS_PER_HOUR),
	                                                            static_cast<int>(minutes % Interval::MINS_PER_HOUR)));
}

// ZoneIntervalWithInterval <- 'INTERVAL' StringLiteral ZoneIntervalField?
unique_ptr<ParsedExpression>
PEGTransformerFactory::TransformZoneIntervalWithInterval(PEGTransformer &transformer, const string &string_literal,
                                                         const optional<DatePartSpecifier> &interval) {
	auto expr = ConstantExpression::String(string_literal);
	return make_uniq<CastExpression>(LogicalType::INTERVAL, std::move(expr));
}

// ZoneIntervalWithPrecision <- 'INTERVAL' Parens(NumberLiteral) StringLiteral
unique_ptr<ParsedExpression> PEGTransformerFactory::TransformZoneIntervalWithPrecision(
    PEGTransformer &transformer, unique_ptr<ParsedExpression> number_literal, const string &string_literal) {
	auto expr = ConstantExpression::String(string_literal);
	return make_uniq<CastExpression>(LogicalType::INTERVAL, std::move(expr));
}

} // namespace duckdb
