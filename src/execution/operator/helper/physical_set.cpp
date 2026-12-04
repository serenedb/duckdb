#include "duckdb/execution/operator/helper/physical_set.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/permissions.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/connection_manager.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/main/setting_info.hpp"

namespace duckdb {

void PhysicalSet::SetGenericVariable(ClientContext &context, idx_t setting_index, SetScope scope, Value target_value) {
	Settings::Set(context, setting_index, scope, std::move(target_value));
}

void PhysicalSet::Rebind(ClientContext &context, SetScope scope) {
	if (scope != SetScope::GLOBAL) {
		context.BumpBindingGeneration();
		return;
	}
	for (auto &connection : ConnectionManager::Get(context).GetConnectionList()) {
		connection->BumpBindingGeneration();
	}
}

Value PhysicalSet::SessionValue(ClientContext &context, const Identifier &name, optional_idx setting_index) {
	if (setting_index.IsValid() && !ClientConfig::GetConfig(context).user_settings.IsSet(setting_index.GetIndex())) {
		return Value();
	}
	Value value;
	context.TryGetCurrentSetting(NoCheck, name, value);
	return value;
}

void PhysicalSet::SetExtensionVariable(ClientContext &context, ExtensionOption &extension_option, SetScope scope,
                                       const Value &value) {
	Identifier name;
	for (auto &entry : DBConfig::GetConfig(context).GetExtensionSettings()) {
		if (entry.second.setting_index.GetIndex() == extension_option.setting_index.GetIndex()) {
			name = entry.first;
			break;
		}
	}
	D_ASSERT(!name.GetIdentifierName().empty());
	SetExtensionVariable(context, name, extension_option, scope, value);
}

void PhysicalSet::SetExtensionVariable(ClientContext &context, const Identifier &name,
                                       ExtensionOption &extension_option, SetScope scope, const Value &value) {
	// Resolve AUTOMATIC against the option's default_scope first so downstream
	// checks and callbacks work off the effective scope, not the raw one.
	auto effective_scope = extension_option.ResolveScope(name, scope);

	// Compatibility: a SESSION-only option can't be set locally.
	if (extension_option.default_scope == SetScope::SESSION && effective_scope == SetScope::LOCAL) {
		throw InvalidInputException("parameter %s cannot be set locally", name);
	}
	// Global writes are DB-wide and shouldn't land mid-transaction.
	if (effective_scope == SetScope::GLOBAL && !context.transaction.IsAutoCommit()) {
		throw InvalidInputException("parameter %s is global and cannot be set inside a transaction", name);
	}

	Value target_value = value.CastAs(context, extension_option.type);
	if (extension_option.set_function) {
		extension_option.set_function(context, effective_scope, target_value);
	}
	if (extension_option.info) {
		extension_option.info->OnSet(context, effective_scope, target_value, false);
	}
	// after the callbacks, which may still refuse the value
	if (extension_option.is_deprecated) {
		SettingCallbackInfo(context, effective_scope).WarnDeprecated(name.GetIdentifierName());
	}
	SetGenericVariable(context, extension_option.setting_index.GetIndex(), effective_scope, std::move(target_value));
	if (extension_option.rebind) {
		Rebind(context, effective_scope);
	}
}

SetScope PhysicalSet::GetSettingScope(const ConfigurationOption &option, SetScope variable_scope) {
	if (variable_scope == SetScope::AUTOMATIC) {
		if (option.set_local) {
			return SetScope::SESSION;
		}
		if (option.set_global) {
			return SetScope::GLOBAL;
		}
		// generic setting
		switch (option.scope) {
		case SettingScopeTarget::LOCAL_ONLY:
		case SettingScopeTarget::LOCAL_DEFAULT:
			return SetScope::SESSION;
		case SettingScopeTarget::GLOBAL_ONLY:
		case SettingScopeTarget::GLOBAL_DEFAULT:
			return SetScope::GLOBAL;
		default:
			throw InvalidInputException("Setting \"%s\" does not have a valid scope defined", option.name);
		}
	}
	if ((variable_scope == SetScope::SESSION || variable_scope == SetScope::LOCAL) &&
	    option.scope == SettingScopeTarget::GLOBAL_ONLY) {
		throw InvalidInputException("Setting \"%s\" cannot be set as a session variable - it can only be set globally",
		                            option.name);
	}
	if (variable_scope == SetScope::GLOBAL && option.scope == SettingScopeTarget::LOCAL_ONLY) {
		throw InvalidInputException(
		    "Setting \"%s\" cannot be set as a global variable - it can only be set per session", option.name);
	}
	return variable_scope;
}

void PhysicalSet::SetCustomVariable(ClientContext &context, const Identifier &name, SetScope scope,
                                    const Value &value) {
	if (scope == SetScope::GLOBAL) {
		throw CatalogException("option %s cannot be set globally", name);
	}
	Value text(value.IsNull() ? string() : value.ToString());
	auto &custom_settings = ClientConfig::GetConfig(context).custom_settings;
	auto previous = custom_settings.find(name.GetIdentifierName());
	context.OnSettingChange(name.GetIdentifierName(), scope,
	                        previous == custom_settings.end() ? Value() : previous->second);
	custom_settings[name.GetIdentifierName()] = std::move(text);
}

void PhysicalSet::SetVariable(ClientContext &context, const Identifier &name, SetScope scope, const Value &value,
                              bool check_access, optional_ptr<const RoleAccess> role) {
	auto &checked_as = role ? *role : Role(context);
	auto &config = DBConfig::GetConfig(context);
	config.CheckLock(name);
	auto option = DBConfig::GetOptionByName(name);
	if (!option) {
		ExtensionOption extension_option;
		if (!config.TryGetExtensionOption(name, extension_option)) {
			if (Settings::IsCustomName(name)) {
				SetCustomVariable(context, name, scope, value);
				return;
			}
			Catalog::AutoloadExtensionByConfigName(context, name);
			if (!config.TryGetExtensionOption(name, extension_option)) {
				throw InvalidInputException("Extension parameter %s was not found after autoloading", name);
			}
		}
		const auto variable_scope = extension_option.ResolveScope(name, scope);
		if (check_access) {
			Settings::CheckChange(checked_as, name, extension_option.access, variable_scope);
		}
		if (value.IsNull() && extension_option.refuses_null) {
			throw InvalidInputException("%s setting cannot be NULL", name.GetIdentifierName());
		}
		// Invoke the pre-SET observer after resolution so the handler only sees
		// valid option names and can safely snapshot the current value.
		Value casted_value = value.CastAs(context, extension_option.type);
		context.OnSettingChange(name.GetIdentifierName(), variable_scope,
		                        SessionValue(context, name, extension_option.setting_index));
		SetExtensionVariable(context, name, extension_option, scope, casted_value);
		return;
	}
	SetScope variable_scope = GetSettingScope(*option, scope);
	if (check_access) {
		Settings::CheckChange(checked_as, name, option->access, variable_scope);
	}
	Value input_val = value.CastAs(context, DBConfig::ParseLogicalType(option->parameter_type));
	context.OnSettingChange(name.GetIdentifierName(), variable_scope,
	                        SessionValue(context, name, option->IsGeneric() ? option->setting_idx : optional_idx()));
	if (option->IsGeneric()) {
		SettingCallbackInfo info(context, variable_scope);
		if (option->set_callback) {
			option->set_callback(info, input_val);
		}
		// after the callback, which may still refuse the value
		if (option->is_deprecated) {
			info.WarnDeprecated(option->name);
		}
		SetGenericVariable(context, option->setting_idx.GetIndex(), variable_scope, std::move(input_val));
		if (option->rebind) {
			Rebind(context, variable_scope);
		}
		return;
	}
	switch (variable_scope) {
	case SetScope::GLOBAL: {
		if (!option->set_global) {
			throw CatalogException("option %s cannot be set globally", name);
		}
		auto &db = DatabaseInstance::GetDatabase(context);
		config.SetOption(&db, *option, input_val);
		break;
	}
	case SetScope::LOCAL:
	case SetScope::SESSION:
		// SET LOCAL is tracked for rollback by OnSettingChange; at
		// this layer it applies via the same set_local path as SESSION.
		if (!option->set_local) {
			throw CatalogException("option %s cannot be set locally", name);
		}
		option->set_local(context, input_val);
		break;
	default:
		throw InternalException("Unsupported SetScope for variable");
	}
	if (option->rebind) {
		Rebind(context, variable_scope);
	}
}

SourceResultType PhysicalSet::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                              OperatorSourceInput &input) const {
	WarnOutsideTransaction(context.client, scope, "SET LOCAL");
	SetVariable(context.client, Identifier(std::string_view(name.data(), name.size())), scope, value, false);
	return SourceResultType::FINISHED;
}

void PhysicalSet::WarnOutsideTransaction(ClientContext &context, SetScope scope, const char *statement) {
	if (scope != SetScope::LOCAL || !context.transaction.IsAutoCommit()) {
		return;
	}
	const auto msg = StringUtil::Format("%s can only be used in transaction blocks", statement);
	if (!context.EmitWarning(msg.c_str(), "NO_ACTIVE_SQL_TRANSACTION")) {
		throw InvalidInputException(msg);
	}
}

} // namespace duckdb
