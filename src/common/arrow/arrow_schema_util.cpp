#include "duckdb/common/arrow/arrow_schema_util.hpp"

#include "duckdb/common/exception.hpp"

#include <cstring>

namespace duckdb {

namespace {

struct OwnedSchemaData {
	string format;
	string name;
	string metadata;
	vector<ArrowSchema *> children;
};

void ReleaseOwnedSchema(ArrowSchema *schema) {
	if (!schema || !schema->release) {
		return;
	}
	auto data = static_cast<OwnedSchemaData *>(schema->private_data);
	for (auto child : data->children) {
		if (child->release) {
			child->release(child);
		}
		delete child;
	}
	if (schema->dictionary) {
		if (schema->dictionary->release) {
			schema->dictionary->release(schema->dictionary);
		}
		delete schema->dictionary;
	}
	delete data;
	schema->release = nullptr;
}

void PointAtData(ArrowSchema &schema, OwnedSchemaData &data) {
	schema.format = data.format.c_str();
	schema.name = data.name.c_str();
	schema.metadata = data.metadata.empty() ? nullptr : data.metadata.c_str();
	schema.n_children = NumericCast<int64_t>(data.children.size());
	schema.children = data.children.empty() ? nullptr : data.children.data();
}

} // namespace

void ArrowSchemaInitOwned(ArrowSchema &out, string format, string name, idx_t n_children, int64_t flags,
                          string metadata) {
	auto data = new OwnedSchemaData();
	data->format = std::move(format);
	data->name = std::move(name);
	data->metadata = std::move(metadata);
	data->children.reserve(n_children);
	for (idx_t i = 0; i < n_children; i++) {
		auto child = new ArrowSchema();
		child->release = nullptr;
		data->children.push_back(child);
	}
	out.flags = flags;
	out.dictionary = nullptr;
	out.private_data = data;
	out.release = ReleaseOwnedSchema;
	PointAtData(out, *data);
}

ArrowSchema &ArrowSchemaAddDictionary(ArrowSchema &owned) {
	D_ASSERT(owned.release == ReleaseOwnedSchema && !owned.dictionary);
	owned.dictionary = new ArrowSchema();
	owned.dictionary->release = nullptr;
	return *owned.dictionary;
}

void ArrowSchemaSetMetadata(ArrowSchema &owned, string metadata) {
	D_ASSERT(owned.release == ReleaseOwnedSchema);
	auto &data = *static_cast<OwnedSchemaData *>(owned.private_data);
	data.metadata = std::move(metadata);
	PointAtData(owned, data);
}

void ArrowSchemaSetName(ArrowSchema &owned, string name) {
	D_ASSERT(owned.release == ReleaseOwnedSchema);
	auto &data = *static_cast<OwnedSchemaData *>(owned.private_data);
	data.name = std::move(name);
	PointAtData(owned, data);
}

void ArrowSchemaCopy(const ArrowSchema &source, ArrowSchema &out) {
	string metadata;
	if (source.metadata) {
		metadata = ArrowMetadataEncode(ArrowMetadataRead(source.metadata));
	}
	ArrowSchemaInitOwned(out, source.format ? source.format : "", source.name ? source.name : "",
	                     NumericCast<idx_t>(source.n_children), source.flags, std::move(metadata));
	for (int64_t i = 0; i < source.n_children; i++) {
		ArrowSchemaCopy(*source.children[i], *out.children[i]);
	}
	if (source.dictionary) {
		ArrowSchemaCopy(*source.dictionary, ArrowSchemaAddDictionary(out));
	}
}

void ArrowSchemaMoveTo(ArrowSchema &source, ArrowSchema &out) {
	out = source;
	source.release = nullptr;
}

ArrowMetadataPairs ArrowMetadataRead(const char *metadata) {
	ArrowMetadataPairs pairs;
	if (!metadata) {
		return pairs;
	}
	const auto read_int = [&]() {
		int32_t value;
		memcpy(&value, metadata, sizeof(value));
		metadata += sizeof(value);
		if (value < 0) {
			throw InvalidInputException("Arrow metadata has a negative length");
		}
		return static_cast<idx_t>(value);
	};
	const auto count = read_int();
	pairs.reserve(count);
	for (idx_t i = 0; i < count; i++) {
		const auto key_size = read_int();
		string key(metadata, key_size);
		metadata += key_size;
		const auto value_size = read_int();
		string value(metadata, value_size);
		metadata += value_size;
		pairs.emplace_back(std::move(key), std::move(value));
	}
	return pairs;
}

string ArrowMetadataEncode(const ArrowMetadataPairs &pairs) {
	if (pairs.empty()) {
		return string();
	}
	string result;
	const auto append_int = [&](idx_t value) {
		const auto encoded = NumericCast<int32_t>(value);
		result.append(reinterpret_cast<const char *>(&encoded), sizeof(encoded));
	};
	append_int(pairs.size());
	for (auto &entry : pairs) {
		append_int(entry.first.size());
		result += entry.first;
		append_int(entry.second.size());
		result += entry.second;
	}
	return result;
}

} // namespace duckdb
