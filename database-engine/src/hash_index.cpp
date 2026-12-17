#include "nexus/hash_index.hpp"

#include <algorithm>

namespace nexus {

HashIndex::HashIndex(IndexMetadata metadata, std::size_t initial_buckets, bool enable_rehash)
    : metadata_(std::move(metadata)),
      buckets_(initial_buckets == 0 ? 1U : initial_buckets),
      enable_rehash_(enable_rehash) {}

std::size_t HashIndex::bucket_for(const IndexKey& key) const noexcept {
    return static_cast<std::size_t>(key.hash64() % buckets_.size());
}

void HashIndex::rehash(std::size_t new_bucket_count) {
    std::vector<std::vector<BucketEntry>> next(new_bucket_count);
    for (auto& chain : buckets_) {
        for (auto& entry : chain) {
            const std::size_t idx = static_cast<std::size_t>(entry.key.hash64() % next.size());
            next[idx].push_back(std::move(entry));
        }
    }
    buckets_ = std::move(next);
}

Status HashIndex::insert(const IndexKey& key, const RecordId& rid) {
    if (enable_rehash_ && (key_count_ + 1) * 4 > buckets_.size() * 3) {
        rehash(buckets_.size() * 2U);
    }

    auto& chain = buckets_[bucket_for(key)];
    for (auto& entry : chain) {
        if (entry.key == key) {
            if (metadata_.unique) {
                return make_error(ErrorCode::DuplicateKey,
                                  "Duplicate key in unique hash index", metadata_.name);
            }
            if (std::find(entry.rids.begin(), entry.rids.end(), rid) != entry.rids.end()) {
                return Status::success();
            }
            entry.rids.push_back(rid);
            ++entry_count_;
            return Status::success();
        }
    }

    chain.push_back(BucketEntry{key, {rid}});
    ++key_count_;
    ++entry_count_;
    return Status::success();
}

Status HashIndex::remove(const IndexKey& key, const RecordId& rid) {
    auto& chain = buckets_[bucket_for(key)];
    for (auto it = chain.begin(); it != chain.end(); ++it) {
        if (it->key == key) {
            auto rid_it = std::find(it->rids.begin(), it->rids.end(), rid);
            if (rid_it == it->rids.end()) {
                return make_error(ErrorCode::RecordNotFound, "RID not found under key in hash index",
                                  metadata_.name);
            }
            it->rids.erase(rid_it);
            --entry_count_;
            if (it->rids.empty()) {
                chain.erase(it);
                --key_count_;
            }
            return Status::success();
        }
    }
    return make_error(ErrorCode::RecordNotFound, "Key not found in hash index", metadata_.name);
}

std::vector<RecordId> HashIndex::find_eq(const IndexKey& key) const {
    const auto& chain = buckets_[bucket_for(key)];
    for (const auto& entry : chain) {
        if (entry.key == key) {
            return entry.rids;
        }
    }
    return {};
}

Result<std::vector<RecordId>> HashIndex::range_scan(
    const std::optional<IndexKey>& /*min_key*/, bool /*min_inclusive*/,
    const std::optional<IndexKey>& /*max_key*/, bool /*max_inclusive*/) const {
    return make_error(ErrorCode::InvalidArgument, "Hash index does not support range scans",
                      metadata_.name);
}

std::vector<std::pair<IndexKey, RecordId>> HashIndex::all_entries() const {
    std::vector<std::pair<IndexKey, RecordId>> out;
    out.reserve(entry_count_);
    for (const auto& chain : buckets_) {
        for (const auto& entry : chain) {
            for (const RecordId& rid : entry.rids) {
                out.emplace_back(entry.key, rid);
            }
        }
    }
    return out;
}

void HashIndex::clear() {
    for (auto& chain : buckets_) {
        chain.clear();
    }
    key_count_ = 0;
    entry_count_ = 0;
}

IndexStats HashIndex::stats() const {
    return IndexStats{
        .key_count = key_count_,
        .entry_count = entry_count_,
        .height = 0,
        .node_count = buckets_.size(),
    };
}

}  // namespace nexus
