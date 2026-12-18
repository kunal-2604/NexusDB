#include "nexus/database.hpp"
#include "nexus/version.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <numeric>
#include <string>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;

double elapsed_ms(Clock::time_point t0, Clock::time_point t1) {
    return std::chrono::duration<double, std::milli>(t1 - t0).count();
}

double percentile(std::vector<double> sorted_vals, double p) {
    if (sorted_vals.empty()) {
        return 0.0;
    }
    std::sort(sorted_vals.begin(), sorted_vals.end());
    const double idx = p * static_cast<double>(sorted_vals.size() - 1);
    const auto lo = static_cast<std::size_t>(idx);
    const auto hi = (std::min)(lo + 1, sorted_vals.size() - 1);
    const double frac = idx - static_cast<double>(lo);
    return sorted_vals[lo] * (1.0 - frac) + sorted_vals[hi] * frac;
}

double mean(const std::vector<double>& vals) {
    if (vals.empty()) {
        return 0.0;
    }
    const double total = std::accumulate(vals.begin(), vals.end(), 0.0);
    return total / static_cast<double>(vals.size());
}

void print_usage() {
    std::cout << "Usage: nexus_bench --work-dir <dir> [--count <N>] [--reps <R>]\n";
}

}  // namespace

int main(int argc, char** argv) {
    std::filesystem::path work_dir;
    std::size_t count = 2000;
    std::size_t reps = 3;

    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "--work-dir" && i + 1 < argc) {
            work_dir = argv[++i];
        } else if (arg == "--count" && i + 1 < argc) {
            count = static_cast<std::size_t>(std::stoull(argv[++i]));
        } else if (arg == "--reps" && i + 1 < argc) {
            reps = static_cast<std::size_t>(std::stoull(argv[++i]));
        } else if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        }
    }

    if (work_dir.empty() || count < 10 || reps == 0) {
        print_usage();
        return 1;
    }

    std::error_code ec;
    std::filesystem::remove_all(work_dir, ec);
    std::filesystem::create_directories(work_dir, ec);

    const auto vinfo = nexus::get_version_info();
    const std::filesystem::path db_dir = work_dir / "bench_db";

    auto db_res = nexus::Database::create_at(db_dir, "benchdb");
    if (!db_res.ok()) {
        std::cerr << db_res.error().format() << '\n';
        return 1;
    }
    nexus::Database db = std::move(db_res.value());
    auto col_scan_res = db.create_collection("items_scan");
    auto col_idx_res = db.create_collection("items_indexed");
    if (!col_scan_res.ok() || !col_idx_res.ok()) {
        std::cerr << "Failed creating benchmark collections\n";
        return 1;
    }
    nexus::Collection* col_scan = col_scan_res.value();
    nexus::Collection* col_idx = col_idx_res.value();
    if (!col_idx->create_index("idx_city", "city", nexus::IndexType::Hash).ok() ||
        !col_idx->create_index("idx_score", "score", nexus::IndexType::BPlusTree).ok()) {
        std::cerr << "Failed creating indexes\n";
        return 1;
    }

    const std::vector<std::string> cities = {"Pune", "Mumbai", "Delhi", "Bengaluru", "Hyderabad",
                                             "Chennai", "Kolkata", "Jaipur", "Kochi", "Indore"};

    // 1. Insert throughput inside batched WAL transactions (to avoid N fsyncs in Debug bench)
    const auto t_ins0 = Clock::now();
    {
        auto tx = db.begin_transaction();
        if (!tx.ok()) {
            std::cerr << tx.error().format() << '\n';
            return 1;
        }
        for (std::size_t i = 0; i < count; ++i) {
            nlohmann::json doc = {
                {"_id", "doc_" + std::to_string(i)},
                {"seq", i},
                {"city", cities[i % cities.size()]},
                {"score", static_cast<std::int64_t>((i * 17) % 1000)},
                {"tag", (i % 2 == 0) ? "alpha" : "beta"},
            };
            if (!col_scan->insert(doc).ok() || !col_idx->insert(std::move(doc)).ok()) {
                std::cerr << "Insert failed at " << i << '\n';
                return 1;
            }
        }
        if (!db.commit_transaction(tx.value()).ok()) {
            std::cerr << "Commit failed\n";
            return 1;
        }
    }
    const auto t_ins1 = Clock::now();
    const double ins_total_ms = elapsed_ms(t_ins0, t_ins1);
    const std::size_t total_inserted = count * 2;
    const double ins_docs_sec =
        ins_total_ms > 0.0 ? (static_cast<double>(total_inserted) * 1000.0 / ins_total_ms) : 0.0;

    // 2. ID lookup latency (warm buffer pool, sample across dataset)
    const std::size_t lookup_samples = (std::min)(count, std::size_t{200});
    std::vector<double> id_lat_ms;
    id_lat_ms.reserve(lookup_samples * reps);
    for (std::size_t r = 0; r < reps; ++r) {
        for (std::size_t i = 0; i < lookup_samples; ++i) {
            const std::size_t target = (i * (count / lookup_samples)) % count;
            const auto id_res = nexus::DocumentId::from_string("doc_" + std::to_string(target));
            const auto t0 = Clock::now();
            auto doc_res = col_idx->find_by_id(id_res.value());
            const auto t1 = Clock::now();
            if (!doc_res.ok()) {
                std::cerr << "ID lookup failed\n";
                return 1;
            }
            id_lat_ms.push_back(elapsed_ms(t0, t1));
        }
    }

    // 3 & 4. Collection scan vs Hash index equality query on same dataset size
    const std::string eq_query_scan =
        R"({"collection":"items_scan","filter":{"city":"Pune"},"limit":500})";
    const std::string eq_query_idx =
        R"({"collection":"items_indexed","filter":{"city":"Pune"},"limit":500})";
    std::vector<double> scan_eq_ms;
    std::vector<double> idx_eq_ms;
    std::size_t scan_eq_hits = 0;
    std::size_t idx_eq_hits = 0;
    for (std::size_t r = 0; r < reps; ++r) {
        auto t0 = Clock::now();
        auto r_scan = db.execute_query(eq_query_scan);
        auto t1 = Clock::now();
        if (!r_scan.ok()) {
            std::cerr << r_scan.error().format() << '\n';
            return 1;
        }
        scan_eq_hits = r_scan.value().documents.size();
        scan_eq_ms.push_back(elapsed_ms(t0, t1));

        auto t2 = Clock::now();
        auto r_idx = db.execute_query(eq_query_idx);
        auto t3 = Clock::now();
        if (!r_idx.ok()) {
            std::cerr << r_idx.error().format() << '\n';
            return 1;
        }
        idx_eq_hits = r_idx.value().documents.size();
        idx_eq_ms.push_back(elapsed_ms(t2, t3));
    }

    // 5. B+ tree range query vs collection scan
    const std::string rng_query_scan =
        R"({"collection":"items_scan","filter":{"score":{"$gte":100,"$lte":200}},"limit":500})";
    const std::string rng_query_idx =
        R"({"collection":"items_indexed","filter":{"score":{"$gte":100,"$lte":200}},"limit":500})";
    std::vector<double> scan_rng_ms;
    std::vector<double> idx_rng_ms;
    std::size_t scan_rng_hits = 0;
    std::size_t idx_rng_hits = 0;
    for (std::size_t r = 0; r < reps; ++r) {
        auto t0 = Clock::now();
        auto r_scan = db.execute_query(rng_query_scan);
        auto t1 = Clock::now();
        if (!r_scan.ok()) {
            return 1;
        }
        scan_rng_hits = r_scan.value().documents.size();
        scan_rng_ms.push_back(elapsed_ms(t0, t1));

        auto t2 = Clock::now();
        auto r_idx = db.execute_query(rng_query_idx);
        auto t3 = Clock::now();
        if (!r_idx.ok()) {
            return 1;
        }
        idx_rng_hits = r_idx.value().documents.size();
        idx_rng_ms.push_back(elapsed_ms(t2, t3));
    }

    // 6. Full collection scan_all throughput
    std::vector<double> full_scan_ms;
    for (std::size_t r = 0; r < reps; ++r) {
        auto t0 = Clock::now();
        auto all_res = col_scan->scan_all();
        auto t1 = Clock::now();
        if (!all_res.ok() || all_res.value().size() != count) {
            return 1;
        }
        full_scan_ms.push_back(elapsed_ms(t0, t1));
    }

    // 7. Update and Delete throughput
    const std::size_t mutate_count = (std::min)(count / 5, std::size_t{200});
    const auto t_upd0 = Clock::now();
    {
        auto tx = db.begin_transaction();
        for (std::size_t i = 0; i < mutate_count; ++i) {
            auto id_res = nexus::DocumentId::from_string("doc_" + std::to_string(i));
            const nlohmann::json patch = {{"$set", {{"score", 9999}}}};
            if (!col_idx->update_by_id(id_res.value(), patch).ok()) {
                return 1;
            }
        }
        if (!db.commit_transaction(tx.value()).ok()) {
            return 1;
        }
    }
    const auto t_upd1 = Clock::now();

    const auto t_del0 = Clock::now();
    {
        auto tx = db.begin_transaction();
        for (std::size_t i = 0; i < mutate_count; ++i) {
            auto id_res = nexus::DocumentId::from_string("doc_" + std::to_string(i));
            if (!col_idx->delete_by_id(id_res.value()).ok()) {
                return 1;
            }
        }
        if (!db.commit_transaction(tx.value()).ok()) {
            return 1;
        }
    }
    const auto t_del1 = Clock::now();

    // 8. Close + Reopen / WAL Recovery time
    if (!db.close().ok()) {
        return 1;
    }
    std::vector<double> reopen_ms;
    for (std::size_t r = 0; r < reps; ++r) {
        const auto t0 = Clock::now();
        auto reopened = nexus::Database::open(db_dir);
        const auto t1 = Clock::now();
        if (!reopened.ok()) {
            return 1;
        }
        reopen_ms.push_back(elapsed_ms(t0, t1));
        (void)reopened.value().close();
    }

    const double upd_ms = elapsed_ms(t_upd0, t_upd1);
    const double del_ms = elapsed_ms(t_del0, t_del1);
    const double avg_scan_ms = mean(full_scan_ms);

    nlohmann::json report = {
        {"environment",
         {
             {"nexus_version", std::string(vinfo.version)},
             {"build_type", std::string(vinfo.build_type)},
             {"compiler_id", std::string(vinfo.compiler_id)},
             {"page_size_bytes", nexus::kPageSize},
         }},
        {"methodology",
         {
             {"dataset_size_per_collection", count},
             {"repetitions", reps},
             {"cache_assumption", "warm_buffer_pool_for_queries_and_lookups; disk_reopen_measured_per_open"},
         }},
        {"workloads",
         {
             {"insert_batched",
              {
                  {"documents", total_inserted},
                  {"total_ms", ins_total_ms},
                  {"docs_per_sec", ins_docs_sec},
              }},
             {"id_lookup",
              {
                  {"samples", id_lat_ms.size()},
                  {"avg_ms", mean(id_lat_ms)},
                  {"p50_ms", percentile(id_lat_ms, 0.50)},
                  {"p95_ms", percentile(id_lat_ms, 0.95)},
              }},
             {"collection_scan_all",
              {
                  {"documents", count},
                  {"avg_ms", avg_scan_ms},
                  {"docs_per_sec", avg_scan_ms > 0.0 ? (static_cast<double>(count) * 1000.0 / avg_scan_ms) : 0.0},
              }},
             {"equality_lookup_scan_vs_hash",
              {
                  {"hits_scan", scan_eq_hits},
                  {"hits_hash_index", idx_eq_hits},
                  {"scan_avg_ms", mean(scan_eq_ms)},
                  {"hash_index_avg_ms", mean(idx_eq_ms)},
                  {"speedup_x", mean(idx_eq_ms) > 0.0 ? (mean(scan_eq_ms) / mean(idx_eq_ms)) : 0.0},
              }},
             {"range_query_scan_vs_btree",
              {
                  {"hits_scan", scan_rng_hits},
                  {"hits_btree_index", idx_rng_hits},
                  {"scan_avg_ms", mean(scan_rng_ms)},
                  {"btree_index_avg_ms", mean(idx_rng_ms)},
                  {"speedup_x", mean(idx_rng_ms) > 0.0 ? (mean(scan_rng_ms) / mean(idx_rng_ms)) : 0.0},
              }},
             {"update",
              {
                  {"documents", mutate_count},
                  {"total_ms", upd_ms},
                  {"docs_per_sec", upd_ms > 0.0 ? (static_cast<double>(mutate_count) * 1000.0 / upd_ms) : 0.0},
              }},
             {"delete",
              {
                  {"documents", mutate_count},
                  {"total_ms", del_ms},
                  {"docs_per_sec", del_ms > 0.0 ? (static_cast<double>(mutate_count) * 1000.0 / del_ms) : 0.0},
              }},
             {"restart_recovery",
              {
                  {"avg_ms", mean(reopen_ms)},
                  {"p95_ms", percentile(reopen_ms, 0.95)},
              }},
         }},
    };

    std::cout << report.dump(2) << '\n';
    std::filesystem::remove_all(work_dir, ec);
    return 0;
}
