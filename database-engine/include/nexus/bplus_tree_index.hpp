#pragma once

#include "nexus/error.hpp"
#include "nexus/index.hpp"
#include "nexus/storage_types.hpp"

#include <cstddef>
#include <memory>
#include <optional>
#include <vector>

namespace nexus {

/// Ordered secondary B+ tree index supporting point equality and bounded range scans.
///
/// `max_keys` is normalized to an even integer >= 4 (`min_keys = max_keys / 2`).
class BPlusTreeIndex final : public IIndex {
public:
    static constexpr std::size_t kDefaultMaxKeys = 32;

    explicit BPlusTreeIndex(IndexMetadata metadata, std::size_t max_keys = kDefaultMaxKeys);
    ~BPlusTreeIndex() override = default;

    BPlusTreeIndex(const BPlusTreeIndex&) = delete;
    BPlusTreeIndex& operator=(const BPlusTreeIndex&) = delete;
    BPlusTreeIndex(BPlusTreeIndex&&) noexcept = default;
    BPlusTreeIndex& operator=(BPlusTreeIndex&&) noexcept = default;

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

    [[nodiscard]] std::size_t max_keys() const noexcept {
        return max_keys_;
    }

    [[nodiscard]] std::size_t min_keys() const noexcept {
        return max_keys_ / 2U;
    }

    /// Validates all B+ tree structural, ordering, occupancy, and leaf-link invariants.
    [[nodiscard]] Status validate_tree() const;

private:
    struct Node {
        bool is_leaf{true};
        std::vector<IndexKey> keys;
        std::vector<std::vector<RecordId>> leaf_rids;
        std::vector<std::unique_ptr<Node>> children;
        Node* next{nullptr};
        Node* prev{nullptr};
    };

    struct SplitResult {
        IndexKey promoted_key;
        std::unique_ptr<Node> right_child;
    };

    [[nodiscard]] const Node* find_leaf(const IndexKey& key) const noexcept;
    [[nodiscard]] const Node* leftmost_leaf() const noexcept;
    [[nodiscard]] Status insert_recursive(Node* node, const IndexKey& key, const RecordId& rid,
                                          std::optional<SplitResult>& split_out);
    [[nodiscard]] Status remove_recursive(Node* node, const IndexKey& key, const RecordId& rid,
                                          bool& underflow_out);
    void rebalance_child(Node* parent, std::size_t child_idx);
    void count_nodes_and_height(const Node* node, std::size_t depth, std::size_t& nodes_out,
                                std::size_t& height_out) const noexcept;
    [[nodiscard]] Status validate_node(const Node* node, bool is_root, std::size_t depth,
                                       std::optional<std::size_t>& leaf_depth,
                                       const std::optional<IndexKey>& lower_bound,
                                       const std::optional<IndexKey>& upper_bound,
                                       std::vector<const Node*>& leaves_in_order) const;

    IndexMetadata metadata_;
    std::size_t max_keys_;
    std::unique_ptr<Node> root_;
    std::size_t key_count_{0};
    std::size_t entry_count_{0};
};

}  // namespace nexus
