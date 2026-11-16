#include "duckdb/common/identifier.hpp"

#include "duckdb/common/types/uuid.hpp"

#include <absl/algorithm/container.h>

#include <ostream>

namespace duckdb {

Identifier GenerateInternalName(const char *prefix) {
	return Identifier(prefix + UUID::ToString(UUID::GenerateRandomUUID()));
}

std::ostream &operator<<(std::ostream &os, const Identifier &id) {
	return os << id.GetIdentifierName();
}

bool DifferOnlyInCase(const vector<Identifier> &names) {
	if (absl::c_all_of(names, [](const Identifier &name) { return StringUtil::IsLower(name.GetIdentifierName()); })) {
		return false;
	}
	unordered_set<std::string_view, IdentifierHashFunction, IdentifierEquality> seen;
	for (auto &name : names) {
		const std::string_view spelling = name.GetIdentifierName();
		auto entry = seen.insert(spelling);
		if (!entry.second && *entry.first != spelling) {
			return true;
		}
	}
	return false;
}

} // namespace duckdb
