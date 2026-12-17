#include "nexus/database.hpp"

namespace nexus {

Database::~Database() {
    if (catalog_.is_persistent() && catalog_.is_open()) {
        (void)catalog_.close();
    }
}

Result<Database> Database::create(std::string name) {
    const Status valid = validate_identifier(name, "Database", ErrorCode::InvalidArgument);
    if (!valid.ok()) {
        return valid.error();
    }
    return Database(std::move(name), CatalogManager{});
}

Result<Database> Database::create_at(const std::filesystem::path& directory, std::string name,
                                     DatabaseOptions options) {
    auto cat_res = CatalogManager::create_persistent(directory, name, options.buffer_pool_frames,
                                                     options.overwrite);
    if (!cat_res.ok()) {
        return cat_res.error();
    }
    return Database(std::move(name), std::move(cat_res.value()));
}

Result<Database> Database::open(const std::filesystem::path& directory, DatabaseOptions options) {
    auto cat_res = CatalogManager::open_persistent(directory, options.buffer_pool_frames);
    if (!cat_res.ok()) {
        return cat_res.error();
    }
    return Database(std::move(cat_res.value().second), std::move(cat_res.value().first));
}

Result<Database> Database::open_or_create(const std::filesystem::path& directory, std::string name,
                                          DatabaseOptions options) {
    std::error_code ec;
    if (!options.overwrite && std::filesystem::exists(directory / "catalog.nxcat", ec)) {
        return open(directory, options);
    }
    return create_at(directory, std::move(name), options);
}

Result<Collection*> Database::create_collection(std::string_view name) {
    return catalog_.create_collection(name);
}

Result<Collection*> Database::collection(std::string_view name) {
    return catalog_.get_collection(name);
}

Result<const Collection*> Database::collection(std::string_view name) const {
    return catalog_.get_collection(name);
}

std::vector<std::string> Database::list_collections() const {
    return catalog_.list_collections();
}

Status Database::drop_collection(std::string_view name) {
    return catalog_.drop_collection(name);
}

bool Database::has_collection(std::string_view name) const {
    return catalog_.has_collection(name);
}

Status Database::flush() {
    return catalog_.flush();
}

Status Database::close() {
    return catalog_.close();
}

}  // namespace nexus
