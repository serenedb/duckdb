#include "parquet_crypto.hpp"

#include <string.h>
#include <memory>
#include <utility>

#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/common/types/blob.hpp"
#include "duckdb/storage/arena_allocator.hpp"
#include "duckdb/common/encryption_functions.hpp"
#include "duckdb/common/allocator.hpp"
#include "duckdb/common/assert.hpp"
#include "duckdb/common/encryption_state.hpp"
#include "duckdb/common/encryption_types.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/numeric_utils.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/function/function.hpp"
#include "duckdb/original/std/memory.hpp"
#include "thrift_tools.hpp"

namespace duckdb {
class ClientContext;
} // namespace duckdb

using duckdb_parquet::ColumnChunk;

namespace duckdb {

ParquetKeys &ParquetKeys::Get(ClientContext &context) {
	auto &cache = ObjectCache::GetObjectCache(context);
	return *cache.GetOrCreate<ParquetKeys>(ParquetKeys::ObjectType());
}

void ParquetKeys::AddKey(const string &key_name, const string &key) {
	lock_guard<mutex> guard(lock);
	keys[key_name] = key;
}

bool ParquetKeys::HasKey(const string &key_name) const {
	lock_guard<mutex> guard(lock);
	return keys.find(key_name) != keys.end();
}

string ParquetKeys::GetKey(const string &key_name) const {
	lock_guard<mutex> guard(lock);
	D_ASSERT(keys.find(key_name) != keys.end());
	return keys.at(key_name);
}

string ParquetKeys::ObjectType() {
	return "parquet_keys";
}

string ParquetKeys::GetObjectType() {
	return ObjectType();
}

ParquetAdditionalAuthenticatedData::ParquetAdditionalAuthenticatedData(Allocator &allocator)
    : AdditionalAuthenticatedData(allocator) {
}

ParquetAdditionalAuthenticatedData::~ParquetAdditionalAuthenticatedData() = default;

idx_t ParquetAdditionalAuthenticatedData::GetPrefixSize() const {
	if (!additional_authenticated_data_prefix_size.IsValid()) {
		return 0;
	}
	return additional_authenticated_data_prefix_size.GetIndex();
}

void ParquetAdditionalAuthenticatedData::Rewind() const {
	additional_authenticated_data->SetPosition(GetPrefixSize());
}

void ParquetAdditionalAuthenticatedData::WriteParquetAAD(const CryptoMetaData &crypto_meta_data) {
	// For the parquet encryption spec, additional authenticated data (AAD) consists of:
	// (1) a unique prefix constructed by:
	// an optional aad-prefix (arbitrary length -- ignored for now)
	// + a unique file identifier (default 8 bytes)
	if (GetPrefixSize() == 0) {
		WritePrefix(crypto_meta_data.unique_file_identifier);
	}
	// (2) a suffix, which length varies according to the module type, consisting of:
	// + module type (1 byte)
	// + row group ordinal (2 bytes, optional)
	// + column ordinal (2 bytes, optional)
	// + page ordinal (2 bytes, optional)
	WriteSuffix(crypto_meta_data);
}

void ParquetAdditionalAuthenticatedData::WritePrefix(const std::string &prefix) {
	if (prefix.empty()) {
		throw InvalidInputException("Prefix for Additional Authenticated Data is empty");
	}
	WriteStringData(prefix);
	additional_authenticated_data_prefix_size = additional_authenticated_data->GetPosition();
}

void ParquetAdditionalAuthenticatedData::WriteSuffix(const CryptoMetaData &crypto_meta_data) {
	if (!additional_authenticated_data_prefix_size.IsValid()) {
		throw InvalidInputException("Prefix for Parquet additional authenticated data is not set");
	}

	if (crypto_meta_data.module < 0) {
		throw InvalidInputException("Parquet Crypto Module not initialized");
	}
	WriteData<int8_t>(crypto_meta_data.module);

	if (crypto_meta_data.row_group_ordinal < 0) {
		if (crypto_meta_data.module != ParquetCrypto::FOOTER) {
			throw InvalidInputException("Parquet Encryption: Row group not initialized");
		}
		// Footer
		return;
	}
	WriteData<int16_t>(crypto_meta_data.row_group_ordinal);

	if (crypto_meta_data.column_ordinal < 0) {
		return;
	}
	WriteData<int16_t>(crypto_meta_data.column_ordinal);

	if (crypto_meta_data.page_ordinal < 0) {
		return;
	}
	WriteData<int16_t>(crypto_meta_data.page_ordinal);
}

ParquetEncryptionConfig::ParquetEncryptionConfig() {
}

ParquetEncryptionConfig::ParquetEncryptionConfig(string footer_key_p) : footer_key(std::move(footer_key_p)) {
}

ParquetEncryptionConfig::ParquetEncryptionConfig(ClientContext &context, const Value &arg) {
	if (arg.type().id() != LogicalTypeId::STRUCT) {
		throw BinderException("Parquet encryption_config must be of type STRUCT");
	}
	const auto &child_types = StructType::GetChildTypes(arg.type());
	auto &children = StructValue::GetChildren(arg);
	const auto &keys = ParquetKeys::Get(context);
	for (idx_t i = 0; i < StructType::GetChildCount(arg.type()); i++) {
		auto &struct_key = child_types[i].first;
		if ((struct_key == "footer_key" || struct_key == "footer_key_value") && children[i].IsNull()) {
			throw BinderException("Parquet encryption_config %s cannot be NULL", struct_key);
		}
		if (struct_key == "footer_key") {
			const auto footer_key_name = StringValue::Get(children[i].CastAs(context, LogicalType::VARCHAR));
			if (!keys.HasKey(footer_key_name)) {
				throw BinderException(
				    "No key with name \"%s\" exists. Add it with PRAGMA add_parquet_key('<key_name>','<key>');",
				    footer_key_name);
			}
			// footer key name provided - read the key from the config
			const auto &keys = ParquetKeys::Get(context);
			footer_key = keys.GetKey(footer_key_name);
		} else if (struct_key == "footer_key_value") {
			footer_key = StringValue::Get(children[i].CastAs(context, LogicalType::BLOB));
		} else if (struct_key == "column_keys") {
			throw NotImplementedException("Parquet encryption_config column_keys not yet implemented");
		} else {
			throw BinderException("Unknown key in encryption_config %s", struct_key);
		}
	}
}

shared_ptr<ParquetEncryptionConfig> ParquetEncryptionConfig::Create(ClientContext &context, const Value &arg) {
	return shared_ptr<ParquetEncryptionConfig>(new ParquetEncryptionConfig(context, arg));
}

const string &ParquetEncryptionConfig::GetFooterKey() const {
	return footer_key;
}

//! Decrypts one module read from a transport: its length, its nonce, its ciphertext and its tag
class ModuleDecryptor {
public:
	ModuleDecryptor(ThriftFileTransport &trans_p, const string &key, const EncryptionUtil &encryption_util_p,
	                const CryptoMetaData &crypto_meta_data)
	    : trans(trans_p) {
		auto metadata = make_uniq<EncryptionStateMetadata>(EncryptionTypes::GCM, key.size(),
		                                                   EncryptionTypes::EncryptionVersion::NONE);
		aes = encryption_util_p.CreateEncryptionState(std::move(metadata));

		data_t length_buf[ParquetCrypto::LENGTH_BYTES];
		trans.read(length_buf, ParquetCrypto::LENGTH_BYTES);
		const auto total_bytes = Load<uint32_t>(length_buf);
		if (total_bytes < ParquetCrypto::NONCE_BYTES + ParquetCrypto::TAG_BYTES) {
			throw InvalidInputException("Encoded ciphertext length %d is smaller than the nonce and tag", total_bytes);
		}
		if (trans.GetLocation() > trans.GetSize() || total_bytes > trans.GetSize() - trans.GetLocation()) {
			throw InvalidInputException("Encoded ciphertext length %d is larger than the rest of the file",
			                            total_bytes);
		}
		plain_size = total_bytes - ParquetCrypto::NONCE_BYTES - ParquetCrypto::TAG_BYTES;

		EncryptionNonce nonce;
		trans.read(nonce.data(), nonce.total_size());
		if (crypto_meta_data.IsEmpty()) {
			aes->InitializeDecryption(nonce, reinterpret_cast<const_data_ptr_t>(key.data()));
			return;
		}
		aes->InitializeDecryption(nonce, reinterpret_cast<const_data_ptr_t>(key.data()),
		                          crypto_meta_data.additional_authenticated_data->data(),
		                          crypto_meta_data.additional_authenticated_data->size());
		crypto_meta_data.additional_authenticated_data->Rewind();
	}

	uint32_t PlainSize() const {
		return plain_size;
	}

	void Read(data_ptr_t result, uint32_t size) {
		if (size != plain_size) {
			throw DataCorruptionException("Encrypted Parquet module size mismatch (expected %u bytes, actual %u bytes)",
			                              size, plain_size);
		}
		data_t ciphertext[ParquetCrypto::CRYPTO_BLOCK_SIZE];
		for (uint32_t pos = 0; pos < size;) {
			const auto count = MinValue<uint32_t>(ParquetCrypto::CRYPTO_BLOCK_SIZE, size - pos);
			trans.read(ciphertext, count);
			aes->Process(ciphertext, count, result + pos, size - pos);
			pos += count;
		}
		data_t tag[ParquetCrypto::TAG_BYTES];
		trans.read(tag, ParquetCrypto::TAG_BYTES);
		aes->Finalize(ciphertext, 0, tag, ParquetCrypto::TAG_BYTES);
	}

private:
	ThriftFileTransport &trans;
	shared_ptr<EncryptionState> aes;
	uint32_t plain_size;
};

AllocatedData ParquetCrypto::ReadPlain(ThriftFileTransport &transport, const string &key,
                                       const EncryptionUtil &encryption_util_p,
                                       const CryptoMetaData &crypto_meta_data) {
	ModuleDecryptor module(transport, key, encryption_util_p, crypto_meta_data);
	AllocatedData result;
	if (module.PlainSize() != 0) {
		result = Allocator::DefaultAllocator().Allocate(module.PlainSize());
	}
	module.Read(result.get(), module.PlainSize());
	return result;
}

uint32_t ParquetCrypto::ReadData(ThriftFileTransport &transport, const data_ptr_t buffer, const uint32_t buffer_size,
                                 const string &key, const EncryptionUtil &encryption_util_p,
                                 const CryptoMetaData &crypto_meta_data) {
	ModuleDecryptor module(transport, key, encryption_util_p, crypto_meta_data);
	module.Read(buffer, buffer_size);
	return LENGTH_BYTES + NONCE_BYTES + buffer_size + TAG_BYTES;
}

uint32_t ParquetCrypto::WriteData(WriteStream &out, const const_data_ptr_t buffer, const uint32_t buffer_size,
                                  const string &key, const EncryptionUtil &encryption_util_p) {
	auto metadata =
	    make_uniq<EncryptionStateMetadata>(EncryptionTypes::GCM, key.size(), EncryptionTypes::EncryptionVersion::NONE);
	auto aes = encryption_util_p.CreateEncryptionState(std::move(metadata));
	EncryptionNonce nonce;
	aes->GenerateRandomData(nonce.data(), nonce.size());
	aes->InitializeEncryption(nonce, reinterpret_cast<const_data_ptr_t>(key.data()));

	const uint32_t total_length = ParquetCrypto::NONCE_BYTES + buffer_size + ParquetCrypto::TAG_BYTES;
	out.WriteData(const_data_ptr_cast(&total_length), ParquetCrypto::LENGTH_BYTES);
	out.WriteData(nonce.data(), ParquetCrypto::NONCE_BYTES);

	data_t aes_buffer[ParquetCrypto::CRYPTO_BLOCK_SIZE];
	for (idx_t pos = 0; pos < buffer_size; pos += ParquetCrypto::CRYPTO_BLOCK_SIZE) {
		const auto next = MinValue<idx_t>(buffer_size - pos, ParquetCrypto::CRYPTO_BLOCK_SIZE);
		const auto write_size = aes->Process(buffer + pos, next, aes_buffer, ParquetCrypto::CRYPTO_BLOCK_SIZE);
		out.WriteData(aes_buffer, write_size);
	}

	data_t tag[ParquetCrypto::TAG_BYTES];
	const auto write_size = aes->Finalize(aes_buffer, 0, tag, ParquetCrypto::TAG_BYTES);
	out.WriteData(aes_buffer, write_size);
	out.WriteData(tag, ParquetCrypto::TAG_BYTES);

	return ParquetCrypto::LENGTH_BYTES + total_length;
}

std::string_view ParquetCrypto::UniqueFileIdentifier(const duckdb_parquet::EncryptionAlgorithm &encryption_algorithm) {
	if (encryption_algorithm.__isset.AES_GCM_V1) {
		return encryption_algorithm.AES_GCM_V1.aad_file_unique;
	}
	if (encryption_algorithm.__isset.AES_GCM_CTR_V1) {
		throw InvalidInputException("File is encrypted with AES_GCM_CTR_V1, which is not supported");
	}
	throw InvalidInputException("File is encrypted but no encryption algorithm is set");
}

int8_t ParquetCrypto::GetModuleHeader(const ColumnChunk &chunk, uint16_t page_ordinal) {
	if (page_ordinal > 0) {
		// always return data page header if ordinal > 0
		return DATA_PAGE_HEADER;
	}
	// There is at maximum 1 dictionary or index page header per column chunk.
	// Bloom filters are not interleaved with the pages: they are read separately via bloom_filter_offset.
	if (chunk.meta_data.__isset.dictionary_page_offset) {
		return DICTIONARY_PAGE_HEADER;
	} else if (chunk.meta_data.__isset.index_page_offset) {
		return OFFSET_INDEX;
	}

	return DATA_PAGE_HEADER;
}

int8_t ParquetCrypto::GetModule(const ColumnChunk &chunk, PageType::type page_type) {
	switch (page_type) {
	case PageType::DATA_PAGE:
	case PageType::DATA_PAGE_V2:
		return DATA_PAGE;
	case PageType::DICTIONARY_PAGE:
		return DICTIONARY_PAGE;
	case PageType::INDEX_PAGE:
		if (chunk.meta_data.__isset.index_page_offset) {
			return OFFSET_INDEX;
		}
		return COLUMN_INDEX;
	default:
		throw InvalidInputException("Module not found");
	}
}

static int16_t CheckedPageOrdinal(uint16_t page_ordinal) {
	if (page_ordinal > NumericCast<uint16_t>(NumericLimits<int16_t>::Maximum())) {
		throw InvalidInputException("An encrypted column chunk has more than %d data pages, exceeding the maximum "
		                            "page ordinal supported by Parquet modular encryption",
		                            NumericLimits<int16_t>::Maximum() + 1);
	}
	return NumericCast<int16_t>(page_ordinal);
}

int16_t ParquetCrypto::GetFinalPageOrdinal(const ColumnChunk &chunk, uint8_t module, uint16_t page_ordinal) {
	switch (module) {
	case DATA_PAGE_HEADER:
		if (chunk.meta_data.__isset.dictionary_page_offset) {
			page_ordinal -= 1;
		} else if (chunk.meta_data.__isset.index_page_offset) {
			page_ordinal -= 1;
		}
		return CheckedPageOrdinal(page_ordinal);
	case DATA_PAGE:
		return CheckedPageOrdinal(page_ordinal);
	default:
		// All modules except DataPage(Header) are -1 (absent)
		return -1;
	}
}

void ParquetCrypto::GenerateAdditionalAuthenticatedData(Allocator &allocator, CryptoMetaData &aad_crypto_metadata) {
	if (aad_crypto_metadata.IsEmpty()) {
		// no aad, old duckdb-parquet crypto implementation
		aad_crypto_metadata.ClearAdditionalAuthenticatedData();
		return;
	}
	aad_crypto_metadata.additional_authenticated_data->WriteParquetAAD(aad_crypto_metadata);
}

bool ParquetCrypto::ValidKey(const std::string &key) {
	switch (key.size()) {
	case 16:
	case 24:
	case 32:
		return true;
	default:
		return false;
	}
}

static string Base64Decode(const string &key) {
	return Blob::FromBase64(key);
}

void ParquetCrypto::AddKey(ClientContext &context, const FunctionParameters &parameters) {
	if (parameters.values[0].IsNull() || parameters.values[1].IsNull()) {
		throw InvalidInputException("add_parquet_key: key name and key cannot be NULL");
	}
	const auto &key_name = StringValue::Get(parameters.values[0]);
	const auto &key = StringValue::Get(parameters.values[1]);

	auto &keys = ParquetKeys::Get(context);
	if (ValidKey(key)) {
		keys.AddKey(key_name, key);
	} else {
		string decoded_key;
		try {
			decoded_key = Base64Decode(key);
		} catch (const ConversionException &e) {
			throw InvalidInputException("Invalid AES key. Not a plain AES key NOR a base64 encoded string");
		}
		if (!ValidKey(decoded_key)) {
			throw InvalidInputException(
			    "Invalid AES key. Must have a length of 128, 192, or 256 bits (16, 24, or 32 bytes)");
		}
		keys.AddKey(key_name, decoded_key);
	}
}

CryptoMetaData::CryptoMetaData(Allocator &allocator) {
	additional_authenticated_data = make_uniq<ParquetAdditionalAuthenticatedData>(allocator);
}

void CryptoMetaData::Initialize(std::string_view unique_file_identifier_p, int16_t row_group_ordinal_p,
                                int16_t column_ordinal_p, int8_t module_p, int16_t page_ordinal_p) {
	if (unique_file_identifier_p.empty()) {
		// aad not used for encryption
		// this happens with old duckdb-parquet encryption
		return;
	}
	unique_file_identifier = unique_file_identifier_p;
	module = module_p;
	row_group_ordinal = row_group_ordinal_p;
	column_ordinal = column_ordinal_p;
	page_ordinal = page_ordinal_p;
}

void CryptoMetaData::SetModule(int8_t module_p) {
	module = module_p;
}

void CryptoMetaData::ClearAdditionalAuthenticatedData() {
	additional_authenticated_data = nullptr;
}

bool CryptoMetaData::IsEmpty() const {
	return unique_file_identifier.empty();
}

} // namespace duckdb
