#include "nexus/database.hpp"

#include "nexus/query_engine.hpp"
#include "nexus/query_parser.hpp"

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
    cat_res.value().set_crash_point(options.crash_point);
    return Database(std::move(name), std::move(cat_res.value()));
}

Result<Database> Database::open(const std::filesystem::path& directory, DatabaseOptions options) {
    auto cat_res = CatalogManager::open_persistent(directory, options.buffer_pool_frames,
                                                   options.crash_point);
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

Result<QueryResult> Database::execute_query(const QueryRequest& request) const {
    auto col_res = collection(request.collection);
    if (!col_res.ok()) {
        return col_res.error();
    }
    return QueryEngine::execute(*col_res.value(), request);
}

Result<QueryResult> Database::execute_query(std::string_view query_json,
                                            const QueryLimits& limits) const {
    auto parsed = QueryParser::parse(query_json, limits);
    if (!parsed.ok()) {
        return parsed.error();
    }
    return execute_query(parsed.value());
}

Result<ExplainPlan> Database::explain_query(const QueryRequest& request) const {
    QueryRequest explain_req = request;
    explain_req.operation = QueryOperation::Explain;
    auto res = execute_query(explain_req);
    if (!res.ok()) {
        return res.error();
    }
    return res.value().explain;
}

Result<ExplainPlan> Database::explain_query(std::string_view query_json,
                                            const QueryLimits& limits) const {
    auto parsed = QueryParser::parse(query_json, limits);
    if (!parsed.ok()) {
        return parsed.error();
    }
    return explain_query(parsed.value());
}

Result<TxnId> Database::begin_transaction() {
    return catalog_.begin_transaction();
}

Status Database::commit_transaction(TxnId txn_id) {
    return catalog_.commit_transaction(txn_id);
}

Status Database::abort_transaction(TxnId txn_id) {
    return catalog_.abort_transaction(txn_id);
}

Status Database::checkpoint() {
    return catalog_.checkpoint();
}

bool Database::has_active_transaction() const noexcept {
    return catalog_.has_active_transaction();
}

std::optional<TxnId> Database::active_transaction_id() const noexcept {
    return catalog_.active_transaction_id();
}

void Database::set_crash_point(CrashPoint cp) noexcept {
    catalog_.set_crash_point(cp);
}

CrashPoint Database::crash_point() const noexcept {
    return catalog_.crash_point();
}

const RecoveryReport& Database::last_recovery_report() const noexcept {
    return catalog_.last_recovery_report();
}

Lsn Database::wal_flushed_lsn() const noexcept {
    return catalog_.wal_flushed_lsn();
}

Lsn Database::wal_last_lsn() const noexcept {
    return catalog_.wal_last_lsn();
}

}  // namespace nexus
