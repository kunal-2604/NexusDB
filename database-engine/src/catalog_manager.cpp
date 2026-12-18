#include "nexus/catalog_manager.hpp"

#include "nexus/checksum.hpp"
#include "nexus/endian.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <limits>
#include <span>
#include <utility>

#if defined(_WIN32)
#include <io.h>
#else
#include <unistd.h>
#endif

namespace nexus {

namespace {

constexpr std::string_view kCatalogFilename = "catalog.nxcat";
constexpr std::string_view kCatalogTempFilename = "catalog.nxcat.tmp";
constexpr std::string_view kWalFilename = "nexus.wal";
constexpr std::string_view kWalTempFilename = "nexus.wal.tmp";
constexpr std::string_view kCollectionsDir = "collections";

bool is_ascii_alnum(char ch) noexcept {
    return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9');
}

bool is_allowed_rest_char(char ch) noexcept {
    return is_ascii_alnum(ch) || ch == '_' || ch == '-';
}

std::string make_collection_relpath(std::uint64_t id, std::string_view name) {
    return std::string(kCollectionsDir) + "/col_" + std::to_string(id) + "_" + std::string(name) +
           ".nxdb";
}

Status write_all_and_sync(const std::filesystem::path& path,
                          std::span<const std::uint8_t> bytes) {
    std::FILE* fp = nullptr;
#if defined(_WIN32)
    if (_wfopen_s(&fp, path.c_str(), L"wb") != 0 || fp == nullptr) {
        return make_error(ErrorCode::IoError, "Failed to open catalog file for writing",
                          path.string());
    }
#else
    fp = std::fopen(path.c_str(), "wb");
    if (fp == nullptr) {
        return make_error(ErrorCode::IoError, "Failed to open catalog file for writing",
                          path.string());
    }
#endif

    const std::size_t written = std::fwrite(bytes.data(), 1, bytes.size(), fp);
    const bool flush_ok = (std::fflush(fp) == 0);
#if defined(_WIN32)
    const int fd = _fileno(fp);
    const bool sync_ok = (fd >= 0 && _commit(fd) == 0);
#else
    const int fd = fileno(fp);
    const bool sync_ok = (fd >= 0 && fsync(fd) == 0);
#endif
    const bool close_ok = (std::fclose(fp) == 0);

    if (written != bytes.size() || !flush_ok || !sync_ok || !close_ok) {
        return make_error(ErrorCode::IoError, "Failed to write or sync catalog file",
                          path.string());
    }
    return Status::success();
}

Result<std::vector<std::uint8_t>> read_entire_file(const std::filesystem::path& path,
                                                   std::size_t max_bytes) {
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return make_error(ErrorCode::FileNotFound, "Catalog file does not exist", path.string());
    }
    const std::uintmax_t sz = std::filesystem::file_size(path, ec);
    if (ec) {
        return make_error(ErrorCode::IoError, "Failed to read catalog file size", ec.message());
    }
    if (sz > max_bytes) {
        return make_error(ErrorCode::CorruptPage, "Catalog file exceeds maximum allowed size");
    }

    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return make_error(ErrorCode::IoError, "Failed to open catalog file", path.string());
    }
    std::vector<std::uint8_t> out(static_cast<std::size_t>(sz));
    if (!out.empty()) {
        std::vector<char> chars(out.size());
        in.read(chars.data(), static_cast<std::streamsize>(chars.size()));
        if (!in || static_cast<std::size_t>(in.gcount()) != out.size()) {
            return make_error(ErrorCode::IoError, "Short read reading catalog file", path.string());
        }
        for (std::size_t i = 0; i < out.size(); ++i) {
            out[i] = static_cast<std::uint8_t>(chars[i]);
        }
    }
    return out;
}

}  // namespace

CatalogManager::CatalogManager(CatalogManager&& other) noexcept
    : persistent_(other.persistent_),
      open_(other.open_),
      directory_(std::move(other.directory_)),
      database_name_(std::move(other.database_name_)),
      buffer_pool_frames_(other.buffer_pool_frames_),
      next_collection_id_(other.next_collection_id_),
      wal_runtime_(std::move(other.wal_runtime_)),
      last_recovery_report_(other.last_recovery_report_),
      collections_by_name_(std::move(other.collections_by_name_)),
      names_by_id_(std::move(other.names_by_id_)),
      relpaths_by_name_(std::move(other.relpaths_by_name_)) {
    other.open_ = false;
    rebind_hooks();
}

CatalogManager& CatalogManager::operator=(CatalogManager&& other) noexcept {
    if (this != &other) {
        persistent_ = other.persistent_;
        open_ = other.open_;
        directory_ = std::move(other.directory_);
        database_name_ = std::move(other.database_name_);
        buffer_pool_frames_ = other.buffer_pool_frames_;
        next_collection_id_ = other.next_collection_id_;
        wal_runtime_ = std::move(other.wal_runtime_);
        last_recovery_report_ = other.last_recovery_report_;
        collections_by_name_ = std::move(other.collections_by_name_);
        names_by_id_ = std::move(other.names_by_id_);
        relpaths_by_name_ = std::move(other.relpaths_by_name_);
        other.open_ = false;
        rebind_hooks();
    }
    return *this;
}

void CatalogManager::rebind_hooks() {
    if (!persistent_) {
        return;
    }
    for (auto& [name, col] : collections_by_name_) {
        (void)name;
        col->set_metadata_change_hook([this]() { return save_catalog_file(); });
    }
}

Status validate_identifier(std::string_view name, std::string_view kind, ErrorCode error_code) {
    if (name.empty()) {
        return make_error(error_code, std::string(kind) + " name must not be empty");
    }
    if (name.size() > CatalogManager::kMaxCollectionNameLength) {
        return make_error(error_code,
                          std::string(kind) + " name exceeds maximum length (64 characters)",
                          std::string(name));
    }
    if (!is_ascii_alnum(name.front())) {
        return make_error(error_code,
                          std::string(kind) + " name must start with an ASCII letter or digit",
                          std::string(name));
    }
    for (const char ch : name) {
        if (!is_allowed_rest_char(ch)) {
            return make_error(error_code,
                              std::string(kind) + " name contains unsupported character",
                              std::string(name));
        }
    }
    return Status::success();
}

Status CatalogManager::validate_collection_name(std::string_view name) {
    return validate_identifier(name, "Collection", ErrorCode::InvalidCollectionName);
}

bool CatalogManager::is_safe_collection_relpath(const std::filesystem::path& relpath) {
    if (relpath.empty() || relpath.is_absolute() || relpath.has_root_name() ||
        relpath.has_root_directory()) {
        return false;
    }
    auto it = relpath.begin();
    if (it == relpath.end() || it->string() != kCollectionsDir) {
        return false;
    }
    for (const auto& part : relpath) {
        const std::string seg = part.string();
        if (seg.empty() || seg == "." || seg == "..") {
            return false;
        }
    }
    return relpath.extension() == ".nxdb";
}

Result<CatalogManager> CatalogManager::create_persistent(
    const std::filesystem::path& directory, std::string database_name,
    std::size_t buffer_pool_frames, bool overwrite) {
    const Status name_st =
        validate_identifier(database_name, "Database", ErrorCode::InvalidArgument);
    if (!name_st.ok()) {
        return name_st.error();
    }
    if (directory.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Database directory path must not be empty");
    }
    if (buffer_pool_frames == 0) {
        return make_error(ErrorCode::InvalidArgument, "buffer_pool_frames must be >= 1");
    }

    const std::filesystem::path cat_path = directory / kCatalogFilename;
    std::error_code ec;
    if (std::filesystem::exists(cat_path, ec) || std::filesystem::exists(directory / kWalFilename, ec)) {
        if (!overwrite) {
            return make_error(ErrorCode::FileAlreadyExists,
                              "Database already exists at directory", directory.string());
        }
        std::filesystem::remove_all(directory / kCollectionsDir, ec);
        std::filesystem::remove(cat_path, ec);
        std::filesystem::remove(directory / kWalFilename, ec);
        std::filesystem::remove(directory / kWalTempFilename, ec);
    }

    std::filesystem::create_directories(directory / kCollectionsDir, ec);
    if (ec) {
        return make_error(ErrorCode::IoError, "Failed to create database directories",
                          ec.message());
    }

    auto wal_res = WalManager::open_or_create(directory / kWalFilename, 0);
    if (!wal_res.ok()) {
        return wal_res.error();
    }

    CatalogManager mgr;
    mgr.persistent_ = true;
    mgr.open_ = true;
    mgr.directory_ = directory;
    mgr.database_name_ = std::move(database_name);
    mgr.buffer_pool_frames_ = buffer_pool_frames;
    mgr.wal_runtime_ = std::make_shared<WalRuntime>();
    mgr.wal_runtime_->wal = std::move(wal_res.value());
    mgr.wal_runtime_->txn.set_wal(&(*mgr.wal_runtime_->wal), 1);
    mgr.wal_runtime_->enabled = true;

    const Status save_st = mgr.save_catalog_file();
    if (!save_st.ok()) {
        return save_st.error();
    }
    return mgr;
}

Result<std::pair<CatalogManager, std::string>> CatalogManager::open_persistent(
    const std::filesystem::path& directory, std::size_t buffer_pool_frames, CrashPoint crash_point) {
    if (directory.empty()) {
        return make_error(ErrorCode::InvalidArgument, "Database directory path must not be empty");
    }
    if (buffer_pool_frames == 0) {
        return make_error(ErrorCode::InvalidArgument, "buffer_pool_frames must be >= 1");
    }

    const std::filesystem::path cat_path = directory / kCatalogFilename;
    auto bytes_res = read_entire_file(cat_path, 16U * 1024U * 1024U);
    if (!bytes_res.ok()) {
        return bytes_res.error();
    }
    const auto& bytes = bytes_res.value();
    if (bytes.size() < kCatalogHeaderSize) {
        return make_error(ErrorCode::CorruptPage, "Catalog file smaller than 20-byte header");
    }
    if (!std::equal(kCatalogMagic.begin(), kCatalogMagic.end(), bytes.begin())) {
        return make_error(ErrorCode::InvalidMagic, "Invalid catalog magic bytes");
    }

    const std::uint16_t version = endian::read_u16_le(bytes, 8);
    if (version != kCatalogFormatVersion) {
        return make_error(ErrorCode::UnsupportedFormatVersion, "Unsupported catalog format version",
                          std::to_string(version));
    }
    const std::uint32_t payload_len = endian::read_u32_le(bytes, 12);
    const std::uint32_t expected_crc = endian::read_u32_le(bytes, 16);
    if (bytes.size() != kCatalogHeaderSize + static_cast<std::size_t>(payload_len)) {
        return make_error(ErrorCode::CorruptPage, "Catalog payload length mismatch");
    }

    const auto payload_span =
        std::span<const std::uint8_t>(bytes).subspan(kCatalogHeaderSize, payload_len);
    if (crc32(payload_span) != expected_crc) {
        return make_error(ErrorCode::ChecksumMismatch, "Catalog file checksum mismatch");
    }

    nlohmann::json root =
        nlohmann::json::parse(payload_span.begin(), payload_span.end(), nullptr, false);
    if (root.is_discarded() || !root.is_object()) {
        return make_error(ErrorCode::CorruptPage, "Malformed JSON in catalog payload");
    }
    if (!root.contains("database_name") || !root["database_name"].is_string() ||
        !root.contains("next_collection_id") || !root["next_collection_id"].is_number_unsigned() ||
        !root.contains("collections") || !root["collections"].is_array()) {
        return make_error(ErrorCode::CorruptPage, "Missing required fields in catalog JSON");
    }

    std::string db_name = root["database_name"].get<std::string>();
    const Status db_name_st = validate_identifier(db_name, "Database", ErrorCode::CorruptPage);
    if (!db_name_st.ok()) {
        return db_name_st.error();
    }

    CatalogManager mgr;
    mgr.persistent_ = true;
    mgr.open_ = true;
    mgr.directory_ = directory;
    mgr.database_name_ = db_name;
    mgr.buffer_pool_frames_ = buffer_pool_frames;
    mgr.next_collection_id_ = root["next_collection_id"].get<std::uint64_t>();

    struct ParsedCollectionSpec {
        std::uint64_t id{0};
        std::string name;
        std::string rel_str;
        std::filesystem::path rel_path;
        std::vector<IndexMetadata> initial_indexes;
        std::optional<PersistedSchemaConfig> initial_schema;
    };
    std::vector<ParsedCollectionSpec> specs;
    std::unordered_map<std::uint64_t, std::filesystem::path> collection_paths;
    std::unordered_map<std::string, bool> seen_names;

    for (const auto& entry : root["collections"]) {
        if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_number_unsigned() ||
            !entry.contains("name") || !entry["name"].is_string() || !entry.contains("file") ||
            !entry["file"].is_string()) {
            return make_error(ErrorCode::CorruptPage, "Invalid collection entry in catalog JSON");
        }
        const std::uint64_t col_id = entry["id"].get<std::uint64_t>();
        const std::string col_name = entry["name"].get<std::string>();
        const std::string rel_str = entry["file"].get<std::string>();

        const Status col_name_st = validate_collection_name(col_name);
        if (!col_name_st.ok()) {
            return col_name_st.error();
        }
        const std::filesystem::path rel_path(rel_str);
        if (!is_safe_collection_relpath(rel_path)) {
            return make_error(ErrorCode::CorruptPage, "Unsafe collection file path in catalog",
                              rel_str);
        }
        if (seen_names.contains(col_name) || collection_paths.contains(col_id)) {
            return make_error(ErrorCode::CorruptPage, "Duplicate collection entry in catalog",
                              col_name);
        }

        std::vector<IndexMetadata> initial_indexes;
        if (entry.contains("indexes")) {
            if (!entry["indexes"].is_array()) {
                return make_error(ErrorCode::CorruptPage,
                                  "Catalog collection 'indexes' must be an array", col_name);
            }
            for (const auto& idx_json : entry["indexes"]) {
                if (!idx_json.is_object() || !idx_json.contains("name") ||
                    !idx_json["name"].is_string() || !idx_json.contains("field_path") ||
                    !idx_json["field_path"].is_string() || !idx_json.contains("type") ||
                    !idx_json["type"].is_string()) {
                    return make_error(ErrorCode::CorruptPage,
                                      "Invalid index definition in catalog JSON", col_name);
                }
                const std::string type_str = idx_json["type"].get<std::string>();
                IndexType idx_type = IndexType::Hash;
                if (type_str == "hash") {
                    idx_type = IndexType::Hash;
                } else if (type_str == "btree") {
                    idx_type = IndexType::BPlusTree;
                } else {
                    return make_error(ErrorCode::CorruptPage,
                                      "Unsupported index type in catalog JSON", type_str);
                }
                const bool unique =
                    idx_json.contains("unique") && idx_json["unique"].is_boolean()
                        ? idx_json["unique"].get<bool>()
                        : false;
                initial_indexes.push_back(IndexMetadata{
                    idx_json["name"].get<std::string>(),
                    idx_json["field_path"].get<std::string>(),
                    idx_type,
                    unique,
                });
            }
        }

        std::optional<PersistedSchemaConfig> initial_schema;
        if (entry.contains("schema")) {
            const auto& sch = entry["schema"];
            if (!sch.is_object()) {
                return make_error(ErrorCode::CorruptPage,
                                  "Catalog collection 'schema' must be an object", col_name);
            }
            PersistedSchemaConfig cfg;
            if (sch.contains("schema_version") && sch["schema_version"].is_number_unsigned()) {
                cfg.schema_version = sch["schema_version"].get<std::uint64_t>();
            }
            if (sch.contains("sample_policy") && sch["sample_policy"].is_string()) {
                auto pol_res = parse_sample_policy(sch["sample_policy"].get<std::string>());
                if (!pol_res.ok()) {
                    return pol_res.error();
                }
                cfg.sample_policy = pol_res.value();
            }
            if (sch.contains("enforced")) {
                auto enf_res = EnforcedSchema::from_json(sch["enforced"]);
                if (!enf_res.ok()) {
                    return enf_res.error();
                }
                cfg.enforced = std::move(enf_res.value());
            }
            initial_schema = std::move(cfg);
        }

        seen_names.emplace(col_name, true);
        collection_paths.emplace(col_id, directory / rel_path);
        specs.push_back(ParsedCollectionSpec{
            col_id,
            col_name,
            rel_str,
            rel_path,
            std::move(initial_indexes),
            std::move(initial_schema),
        });
    }

    // Run crash recovery BEFORE opening any .nxdb collection files so page_count and sizes agree.
    auto rec_res = RecoveryManager::recover(directory / kWalFilename, collection_paths, crash_point);
    if (!rec_res.ok()) {
        return rec_res.error();
    }
    const RecoveryReport recovery = rec_res.value();

    auto wal_res = WalManager::open_or_create(directory / kWalFilename, recovery.max_lsn);
    if (!wal_res.ok()) {
        return wal_res.error();
    }

    mgr.last_recovery_report_ = recovery;
    mgr.wal_runtime_ = std::make_shared<WalRuntime>();
    mgr.wal_runtime_->wal = std::move(wal_res.value());
    mgr.wal_runtime_->txn.set_wal(&(*mgr.wal_runtime_->wal), recovery.next_txn_id);
    mgr.wal_runtime_->crash_point = crash_point;
    mgr.wal_runtime_->enabled = true;

    for (auto& spec : specs) {
        auto col_res = Collection::open_persistent(
            spec.id, spec.name, directory / spec.rel_path, buffer_pool_frames,
            std::move(spec.initial_indexes), std::move(spec.initial_schema));
        if (!col_res.ok()) {
            return col_res.error();
        }
        col_res.value()->attach_wal(mgr.wal_runtime_);
        mgr.collections_by_name_.emplace(spec.name, std::move(col_res.value()));
        mgr.names_by_id_.emplace(spec.id, spec.name);
        mgr.relpaths_by_name_.emplace(spec.name, spec.rel_str);
        if (spec.id >= mgr.next_collection_id_) {
            mgr.next_collection_id_ = spec.id + 1ULL;
        }
    }

    mgr.rebind_hooks();
    return std::make_pair(std::move(mgr), std::move(db_name));
}

Status CatalogManager::save_catalog_file() const {
    if (!persistent_) {
        return Status::success();
    }

    nlohmann::json cols_json = nlohmann::json::array();
    for (const auto& [name, col] : collections_by_name_) {
        const auto rel_it = relpaths_by_name_.find(name);
        const std::string rel =
            (rel_it != relpaths_by_name_.end()) ? rel_it->second : make_collection_relpath(col->id(), name);
        nlohmann::json idx_arr = nlohmann::json::array();
        for (const auto& idx_meta : col->secondary_indexes()) {
            idx_arr.push_back({
                {"name", idx_meta.name},
                {"field_path", idx_meta.field_path},
                {"type", std::string(to_string(idx_meta.type))},
                {"unique", idx_meta.unique},
            });
        }
        cols_json.push_back({
            {"id", col->id()},
            {"name", name},
            {"file", rel},
            {"indexes", std::move(idx_arr)},
            {"schema",
             {
                 {"schema_version", col->observed_schema().schema_version},
                 {"sample_policy", std::string(to_string(col->schema_sample_policy()))},
                 {"enforced", col->enforced_schema().to_json()},
             }},
        });
    }

    const nlohmann::json root = {
        {"format_version", kCatalogFormatVersion},
        {"database_name", database_name_},
        {"next_collection_id", next_collection_id_},
        {"collections", std::move(cols_json)},
    };
    const std::string payload = root.dump(2);
    if (payload.size() > (std::numeric_limits<std::uint32_t>::max)()) {
        return make_error(ErrorCode::InternalError, "Catalog payload too large");
    }

    std::vector<std::uint8_t> buf(kCatalogHeaderSize + payload.size(), 0);
    std::copy(kCatalogMagic.begin(), kCatalogMagic.end(), buf.begin());
    endian::write_u16_le(buf, 8, kCatalogFormatVersion);
    endian::write_u16_le(buf, 10, 0U);
    endian::write_u32_le(buf, 12, static_cast<std::uint32_t>(payload.size()));
    std::copy(payload.begin(), payload.end(), buf.begin() + kCatalogHeaderSize);

    const std::uint32_t crc = crc32(
        std::span<const std::uint8_t>(buf).subspan(kCatalogHeaderSize, payload.size()));
    endian::write_u32_le(buf, 16, crc);

    const std::filesystem::path tmp_path = directory_ / kCatalogTempFilename;
    const std::filesystem::path final_path = directory_ / kCatalogFilename;
    const Status wr = write_all_and_sync(tmp_path, buf);
    if (!wr.ok()) {
        return wr.error();
    }

    std::error_code ec;
    std::filesystem::rename(tmp_path, final_path, ec);
    if (ec) {
        return make_error(ErrorCode::IoError, "Failed to atomically replace catalog file",
                          ec.message());
    }
    return Status::success();
}

Result<Collection*> CatalogManager::create_collection(std::string_view name) {
    if (!open_) {
        return make_error(ErrorCode::DatabaseClosed, "Database is closed");
    }
    if (wal_runtime_ != nullptr && wal_runtime_->txn.has_active_transaction()) {
        return make_error(ErrorCode::TransactionError,
                          "Cannot create collection while transaction is active");
    }
    const Status valid = validate_collection_name(name);
    if (!valid.ok()) {
        return valid.error();
    }
    if (collections_by_name_.find(name) != collections_by_name_.end()) {
        return make_error(ErrorCode::CollectionAlreadyExists, "Collection already exists",
                          std::string(name));
    }

    const std::uint64_t id = next_collection_id_;
    std::string owned_name(name);

    if (!persistent_) {
        ++next_collection_id_;
        auto collection = std::make_unique<Collection>(id, owned_name);
        Collection* raw_ptr = collection.get();
        collections_by_name_.emplace(owned_name, std::move(collection));
        names_by_id_.emplace(id, std::move(owned_name));
        return raw_ptr;
    }

    const std::string rel = make_collection_relpath(id, owned_name);
    const std::filesystem::path full_path = directory_ / rel;
    auto col_res = Collection::create_persistent(id, owned_name, full_path, buffer_pool_frames_);
    if (!col_res.ok()) {
        return col_res.error();
    }

    ++next_collection_id_;
    Collection* raw_ptr = col_res.value().get();
    raw_ptr->attach_wal(wal_runtime_);
    raw_ptr->set_metadata_change_hook([this]() { return save_catalog_file(); });
    collections_by_name_.emplace(owned_name, std::move(col_res.value()));
    names_by_id_.emplace(id, owned_name);
    relpaths_by_name_.emplace(owned_name, rel);

    const Status save_st = save_catalog_file();
    if (!save_st.ok()) {
        auto it = collections_by_name_.find(owned_name);
        if (it != collections_by_name_.end()) {
            (void)it->second->close();
            collections_by_name_.erase(it);
        }
        names_by_id_.erase(id);
        relpaths_by_name_.erase(owned_name);
        --next_collection_id_;
        std::error_code ec;
        std::filesystem::remove(full_path, ec);
        return save_st.error();
    }

    return raw_ptr;
}

Result<Collection*> CatalogManager::get_collection(std::string_view name) {
    if (!open_) {
        return make_error(ErrorCode::DatabaseClosed, "Database is closed");
    }
    const Status valid = validate_collection_name(name);
    if (!valid.ok()) {
        return valid.error();
    }
    const auto it = collections_by_name_.find(name);
    if (it == collections_by_name_.end()) {
        return make_error(ErrorCode::CollectionNotFound, "Collection not found",
                          std::string(name));
    }
    return it->second.get();
}

Result<const Collection*> CatalogManager::get_collection(std::string_view name) const {
    if (!open_) {
        return make_error(ErrorCode::DatabaseClosed, "Database is closed");
    }
    const Status valid = validate_collection_name(name);
    if (!valid.ok()) {
        return valid.error();
    }
    const auto it = collections_by_name_.find(name);
    if (it == collections_by_name_.end()) {
        return make_error(ErrorCode::CollectionNotFound, "Collection not found",
                          std::string(name));
    }
    return it->second.get();
}

Result<CollectionMetadata> CatalogManager::get_collection_metadata(std::string_view name) const {
    auto col = get_collection(name);
    if (!col.ok()) {
        return col.error();
    }
    return col.value()->metadata();
}

Result<std::string> CatalogManager::find_collection_name_by_id(std::uint64_t id) const {
    if (!open_) {
        return make_error(ErrorCode::DatabaseClosed, "Database is closed");
    }
    const auto it = names_by_id_.find(id);
    if (it == names_by_id_.end()) {
        return make_error(ErrorCode::CollectionNotFound, "Collection ID not found",
                          std::to_string(id));
    }
    return it->second;
}

Status CatalogManager::drop_collection(std::string_view name) {
    if (!open_) {
        return make_error(ErrorCode::DatabaseClosed, "Database is closed");
    }
    if (wal_runtime_ != nullptr && wal_runtime_->txn.has_active_transaction()) {
        return make_error(ErrorCode::TransactionError,
                          "Cannot drop collection while transaction is active");
    }
    const Status valid = validate_collection_name(name);
    if (!valid.ok()) {
        return valid.error();
    }
    const auto it = collections_by_name_.find(name);
    if (it == collections_by_name_.end()) {
        return make_error(ErrorCode::CollectionNotFound, "Collection not found",
                          std::string(name));
    }

    const std::uint64_t id = it->second->id();
    std::filesystem::path file_to_remove;
    if (persistent_) {
        const auto rel_it = relpaths_by_name_.find(name);
        if (rel_it != relpaths_by_name_.end()) {
            file_to_remove = directory_ / rel_it->second;
        }
        const Status cl = it->second->close();
        if (!cl.ok()) {
            return cl.error();
        }
    }

    names_by_id_.erase(id);
    collections_by_name_.erase(it);
    if (persistent_) {
        const auto rel_it = relpaths_by_name_.find(name);
        if (rel_it != relpaths_by_name_.end()) {
            relpaths_by_name_.erase(rel_it);
        }
        const Status save_st = save_catalog_file();
        if (!save_st.ok()) {
            return save_st.error();
        }
        if (!file_to_remove.empty()) {
            std::error_code ec;
            std::filesystem::remove(file_to_remove, ec);
        }
        if (wal_runtime_ != nullptr && wal_runtime_->enabled) {
            return checkpoint();
        }
    }
    return Status::success();
}

bool CatalogManager::has_collection(std::string_view name) const {
    return open_ && collections_by_name_.find(name) != collections_by_name_.end();
}

std::vector<std::string> CatalogManager::list_collections() const {
    std::vector<std::string> names;
    if (!open_) {
        return names;
    }
    names.reserve(collections_by_name_.size());
    for (const auto& [name, col] : collections_by_name_) {
        (void)col;
        names.push_back(name);
    }
    return names;
}

Status CatalogManager::flush() {
    if (!open_) {
        return make_error(ErrorCode::DatabaseClosed, "Database is closed");
    }
    if (!persistent_) {
        return Status::success();
    }
    for (auto& [name, col] : collections_by_name_) {
        (void)name;
        const Status fl = col->flush();
        if (!fl.ok()) {
            return fl.error();
        }
    }
    return save_catalog_file();
}

Status CatalogManager::close() {
    if (!open_) {
        return Status::success();
    }
    if (!persistent_) {
        open_ = false;
        return Status::success();
    }

    if (wal_runtime_ != nullptr && wal_runtime_->enabled &&
        wal_runtime_->txn.has_active_transaction()) {
        const TxnId open_tid = *wal_runtime_->txn.active_txn_id();
        (void)abort_transaction(open_tid);
    }

    const Status fl = flush();
    Status close_err = Status::success();
    for (auto& [name, col] : collections_by_name_) {
        (void)name;
        const Status cl = col->close();
        if (!cl.ok() && close_err.ok()) {
            close_err = cl.error();
        }
    }
    collections_by_name_.clear();
    names_by_id_.clear();
    relpaths_by_name_.clear();

    if (wal_runtime_ != nullptr && wal_runtime_->wal.has_value()) {
        const Status wfl = wal_runtime_->wal->flush();
        if (!wfl.ok() && close_err.ok()) {
            close_err = wfl.error();
        }
        const Status wcl = wal_runtime_->wal->close();
        if (!wcl.ok() && close_err.ok()) {
            close_err = wcl.error();
        }
    }
    open_ = false;

    if (!fl.ok()) {
        return fl.error();
    }
    return close_err;
}

Result<TxnId> CatalogManager::begin_transaction() {
    if (!open_) {
        return make_error(ErrorCode::DatabaseClosed, "Database is closed");
    }
    if (!persistent_ || wal_runtime_ == nullptr || !wal_runtime_->enabled) {
        return make_error(ErrorCode::TransactionError,
                          "Transactions require a persistent WAL-backed database");
    }
    return wal_runtime_->txn.begin();
}

Status CatalogManager::commit_transaction(TxnId txn_id) {
    if (!open_) {
        return make_error(ErrorCode::DatabaseClosed, "Database is closed");
    }
    if (!persistent_ || wal_runtime_ == nullptr || !wal_runtime_->enabled) {
        return make_error(ErrorCode::TransactionError,
                          "Transactions require a persistent WAL-backed database");
    }
    if (wal_runtime_->txn.active_txn_id() != txn_id) {
        return make_error(ErrorCode::NoActiveTransaction, "No matching active transaction",
                          std::to_string(txn_id));
    }

    if (wal_runtime_->crash_point == CrashPoint::AfterDataPageWriteBeforeCommit) {
        (void)flush();
        std::_Exit(99);
    }

    const Status cm = wal_runtime_->txn.commit(txn_id);
    if (!cm.ok()) {
        return cm.error();
    }
    if (wal_runtime_->crash_point == CrashPoint::AfterCommitRecordFlushBeforeDataFlush) {
        std::_Exit(99);
    }
    return Status::success();
}

Status CatalogManager::abort_transaction(TxnId txn_id) {
    if (!open_) {
        return make_error(ErrorCode::DatabaseClosed, "Database is closed");
    }
    if (!persistent_ || wal_runtime_ == nullptr || !wal_runtime_->enabled) {
        return make_error(ErrorCode::TransactionError,
                          "Transactions require a persistent WAL-backed database");
    }

    auto undo_res = wal_runtime_->txn.take_undo_for_abort(txn_id);
    if (!undo_res.ok()) {
        return undo_res.error();
    }

    const auto& undo_pages = undo_res.value();
    std::unordered_map<std::uint64_t, bool> touched_collections;
    for (const TxnUndoPage& up : undo_pages) {
        touched_collections[up.collection_id] = true;
    }

    Status first_err = Status::success();
    for (const auto& [col_id, unused] : touched_collections) {
        (void)unused;
        const auto name_it = names_by_id_.find(col_id);
        if (name_it == names_by_id_.end()) {
            continue;
        }
        const auto col_it = collections_by_name_.find(name_it->second);
        if (col_it == collections_by_name_.end()) {
            continue;
        }
        const Status rb = col_it->second->rollback_pages_and_reload(undo_pages);
        if (!rb.ok() && first_err.ok()) {
            first_err = rb;
        }
    }

    const Status fin = wal_runtime_->txn.finalize_abort(txn_id);
    if (!first_err.ok()) {
        return first_err;
    }
    return fin;
}

Status CatalogManager::checkpoint() {
    if (!open_) {
        return make_error(ErrorCode::DatabaseClosed, "Database is closed");
    }
    if (!persistent_ || wal_runtime_ == nullptr || !wal_runtime_->enabled ||
        !wal_runtime_->wal.has_value()) {
        return make_error(ErrorCode::WalError,
                          "Checkpoints require a persistent WAL-backed database");
    }
    if (wal_runtime_->txn.has_active_transaction()) {
        return make_error(ErrorCode::TransactionError,
                          "Cannot checkpoint while a transaction is active");
    }

    const Status fl = flush();
    if (!fl.ok()) {
        return fl.error();
    }
    return wal_runtime_->wal->reset_with_checkpoint(wal_runtime_->wal->last_assigned_lsn(),
                                                    wal_runtime_->crash_point);
}

bool CatalogManager::has_active_transaction() const noexcept {
    return wal_runtime_ != nullptr && wal_runtime_->txn.has_active_transaction();
}

std::optional<TxnId> CatalogManager::active_transaction_id() const noexcept {
    if (wal_runtime_ == nullptr) {
        return std::nullopt;
    }
    return wal_runtime_->txn.active_txn_id();
}

void CatalogManager::set_crash_point(CrashPoint cp) noexcept {
    if (wal_runtime_ != nullptr) {
        wal_runtime_->crash_point = cp;
    }
}

CrashPoint CatalogManager::crash_point() const noexcept {
    return wal_runtime_ != nullptr ? wal_runtime_->crash_point : CrashPoint::None;
}

Lsn CatalogManager::wal_flushed_lsn() const noexcept {
    if (wal_runtime_ == nullptr || !wal_runtime_->wal.has_value()) {
        return 0;
    }
    return wal_runtime_->wal->flushed_lsn();
}

Lsn CatalogManager::wal_last_lsn() const noexcept {
    if (wal_runtime_ == nullptr || !wal_runtime_->wal.has_value()) {
        return 0;
    }
    return wal_runtime_->wal->last_assigned_lsn();
}

}  // namespace nexus
