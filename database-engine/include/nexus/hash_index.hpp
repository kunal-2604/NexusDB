#pragma once

#include "nexus/error.hpp"
#include "nexus/index.hpp"
#include "nexus/storage_types.hpp"

#include <cstddef>
#include <vector>

namespace nexus {

/// Secondary hash index with explicit separate-chaining buckets for collision handling.
class HashIndex final : public IIndex {
public:
    explicit HashIndex(IndexMetadata metadata, std::size_t initial_buckets = 64,
                       bool enable_rehash = true);

    [[nodiscard]] const IndexMetadata& metadata() const noexcept override {
        return metadata_;
    }

    [[nodiscard]] Status insert(const IndexKey& key, const RecordId& rid) override;
    [[nodiscard]] Status remove(const IndexKey& key, const RecordId& rid) override;
    [[nodiscard]] std::vector<RecordId> find_eq(const IndexKey& key) const override;
    [[nodiscard]] Result<std::vector<RecordId>> range_scan(
        const std::optional<IndexKey>& min_key, bool min_inclusive,
        const std::optional<IndexKey>& max_key, bool max_inclusive) const override;
    [[nodiscard]] std::vector<std::pair<IndexKey, RecordId>> all_entries() const override;
    void clear() override;
    [[nodiscard]] IndexStats stats() const override;

private:
    struct BucketEntry {
        IndexKey key;
        std::vector<RecordId> rids;
    };

    [[nodiscard]] std::size_t bucket_for(const IndexKey& key) const noexcept;
    void rehash(std::size_t new_bucket_count);

    IndexMetadata metadata_;
    std::vector<std::vector<BucketEntry>> buckets_;
    std::size_t key_count_{0};
    std::size_t entry_count_{0};
    bool enable_rehash_{true};
};

}  // namespace nexus
