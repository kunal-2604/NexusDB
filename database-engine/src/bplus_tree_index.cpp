#include "nexus/bplus_tree_index.hpp"

#include <algorithm>
#include <utility>

namespace nexus {

namespace {

std::size_t normalize_max_keys(std::size_t raw) noexcept {
    if (raw < 4U) {
        return 4U;
    }
    return (raw % 2U == 0U) ? raw : (raw + 1U);
}

std::size_t child_index_for_key(const std::vector<IndexKey>& keys, const IndexKey& key) noexcept {
    // Route keys < keys[i] to child[i], keys >= keys[i] to child[i+1].
    const auto it = std::upper_bound(keys.begin(), keys.end(), key);
    return static_cast<std::size_t>(it - keys.begin());
}

}  // namespace

BPlusTreeIndex::BPlusTreeIndex(IndexMetadata metadata, std::size_t max_keys)
    : metadata_(std::move(metadata)),
      max_keys_(normalize_max_keys(max_keys)),
      root_(std::make_unique<Node>()) {}

const BPlusTreeIndex::Node* BPlusTreeIndex::find_leaf(const IndexKey& key) const noexcept {
    const Node* curr = root_.get();
    while (curr != nullptr && !curr->is_leaf) {
        const std::size_t idx = child_index_for_key(curr->keys, key);
        curr = curr->children[idx].get();
    }
    return curr;
}

const BPlusTreeIndex::Node* BPlusTreeIndex::leftmost_leaf() const noexcept {
    const Node* curr = root_.get();
    while (curr != nullptr && !curr->is_leaf) {
        curr = curr->children.front().get();
    }
    return curr;
}

Status BPlusTreeIndex::insert(const IndexKey& key, const RecordId& rid) {
    std::optional<SplitResult> split;
    const Status st = insert_recursive(root_.get(), key, rid, split);
    if (!st.ok()) {
        return st.error();
    }
    if (split.has_value()) {
        auto new_root = std::make_unique<Node>();
        new_root->is_leaf = false;
        new_root->keys.push_back(std::move(split->promoted_key));
        new_root->children.push_back(std::move(root_));
        new_root->children.push_back(std::move(split->right_child));
        root_ = std::move(new_root);
    }
    return Status::success();
}

Status BPlusTreeIndex::insert_recursive(Node* node, const IndexKey& key, const RecordId& rid,
                                        std::optional<SplitResult>& split_out) {
    if (node->is_leaf) {
        const auto it = std::lower_bound(node->keys.begin(), node->keys.end(), key);
        const auto idx = static_cast<std::size_t>(it - node->keys.begin());
        if (it != node->keys.end() && *it == key) {
            if (metadata_.unique) {
                return make_error(ErrorCode::DuplicateKey,
                                  "Duplicate key in unique B+ tree index", metadata_.name);
            }
            auto& rids = node->leaf_rids[idx];
            if (std::find(rids.begin(), rids.end(), rid) == rids.end()) {
                rids.push_back(rid);
                ++entry_count_;
            }
            return Status::success();
        }

        node->keys.insert(it, key);
        node->leaf_rids.insert(node->leaf_rids.begin() + static_cast<std::ptrdiff_t>(idx),
                               std::vector<RecordId>{rid});
        ++key_count_;
        ++entry_count_;

        if (node->keys.size() > max_keys_) {
            const std::size_t split_at = max_keys_ / 2U;
            auto right = std::make_unique<Node>();
            right->is_leaf = true;
            right->keys.assign(std::make_move_iterator(node->keys.begin() +
                                                      static_cast<std::ptrdiff_t>(split_at)),
                               std::make_move_iterator(node->keys.end()));
            right->leaf_rids.assign(
                std::make_move_iterator(node->leaf_rids.begin() +
                                        static_cast<std::ptrdiff_t>(split_at)),
                std::make_move_iterator(node->leaf_rids.end()));

            node->keys.erase(node->keys.begin() + static_cast<std::ptrdiff_t>(split_at),
                             node->keys.end());
            node->leaf_rids.erase(
                node->leaf_rids.begin() + static_cast<std::ptrdiff_t>(split_at),
                node->leaf_rids.end());

            right->next = node->next;
            right->prev = node;
            if (node->next != nullptr) {
                node->next->prev = right.get();
            }
            node->next = right.get();

            split_out = SplitResult{right->keys.front(), std::move(right)};
        }
        return Status::success();
    }

    const std::size_t child_idx = child_index_for_key(node->keys, key);
    std::optional<SplitResult> child_split;
    const Status st = insert_recursive(node->children[child_idx].get(), key, rid, child_split);
    if (!st.ok()) {
        return st.error();
    }
    if (!child_split.has_value()) {
        return Status::success();
    }

    node->keys.insert(node->keys.begin() + static_cast<std::ptrdiff_t>(child_idx),
                      std::move(child_split->promoted_key));
    node->children.insert(node->children.begin() + static_cast<std::ptrdiff_t>(child_idx + 1U),
                          std::move(child_split->right_child));

    if (node->keys.size() > max_keys_) {
        const std::size_t mid = max_keys_ / 2U;
        IndexKey promoted = std::move(node->keys[mid]);

        auto right = std::make_unique<Node>();
        right->is_leaf = false;
        right->keys.assign(
            std::make_move_iterator(node->keys.begin() + static_cast<std::ptrdiff_t>(mid + 1U)),
            std::make_move_iterator(node->keys.end()));
        right->children.assign(
            std::make_move_iterator(node->children.begin() +
                                    static_cast<std::ptrdiff_t>(mid + 1U)),
            std::make_move_iterator(node->children.end()));

        node->keys.erase(node->keys.begin() + static_cast<std::ptrdiff_t>(mid), node->keys.end());
        node->children.erase(
            node->children.begin() + static_cast<std::ptrdiff_t>(mid + 1U),
            node->children.end());

        split_out = SplitResult{std::move(promoted), std::move(right)};
    }
    return Status::success();
}

Status BPlusTreeIndex::remove(const IndexKey& key, const RecordId& rid) {
    bool underflow = false;
    const Status st = remove_recursive(root_.get(), key, rid, underflow);
    if (!st.ok()) {
        return st.error();
    }
    if (!root_->is_leaf && root_->keys.empty() && root_->children.size() == 1U) {
        root_ = std::move(root_->children.front());
    }
    return Status::success();
}

Status BPlusTreeIndex::remove_recursive(Node* node, const IndexKey& key, const RecordId& rid,
                                        bool& underflow_out) {
    if (node->is_leaf) {
        const auto it = std::lower_bound(node->keys.begin(), node->keys.end(), key);
        if (it == node->keys.end() || *it != key) {
            return make_error(ErrorCode::RecordNotFound, "Key not found in B+ tree index",
                              metadata_.name);
        }
        const auto idx = static_cast<std::size_t>(it - node->keys.begin());
        auto& rids = node->leaf_rids[idx];
        const auto rid_it = std::find(rids.begin(), rids.end(), rid);
        if (rid_it == rids.end()) {
            return make_error(ErrorCode::RecordNotFound,
                              "RID not found under key in B+ tree index", metadata_.name);
        }
        rids.erase(rid_it);
        --entry_count_;
        if (rids.empty()) {
            node->keys.erase(it);
            node->leaf_rids.erase(node->leaf_rids.begin() + static_cast<std::ptrdiff_t>(idx));
            --key_count_;
        }
        underflow_out = (node != root_.get()) && (node->keys.size() < min_keys());
        return Status::success();
    }

    const std::size_t child_idx = child_index_for_key(node->keys, key);
    bool child_underflow = false;
    const Status st = remove_recursive(node->children[child_idx].get(), key, rid, child_underflow);
    if (!st.ok()) {
        return st.error();
    }
    if (child_underflow) {
        rebalance_child(node, child_idx);
    }
    underflow_out = (node != root_.get()) && (node->keys.size() < min_keys());
    return Status::success();
}

void BPlusTreeIndex::rebalance_child(Node* parent, std::size_t child_idx) {
    Node* child = parent->children[child_idx].get();
    const std::size_t min_k = min_keys();

    // 1. Try borrowing from left sibling.
    if (child_idx > 0 && parent->children[child_idx - 1U]->keys.size() > min_k) {
        Node* left = parent->children[child_idx - 1U].get();
        if (child->is_leaf) {
            child->keys.insert(child->keys.begin(), std::move(left->keys.back()));
            child->leaf_rids.insert(child->leaf_rids.begin(), std::move(left->leaf_rids.back()));
            left->keys.pop_back();
            left->leaf_rids.pop_back();
            parent->keys[child_idx - 1U] = child->keys.front();
        } else {
            child->keys.insert(child->keys.begin(), std::move(parent->keys[child_idx - 1U]));
            child->children.insert(child->children.begin(), std::move(left->children.back()));
            parent->keys[child_idx - 1U] = std::move(left->keys.back());
            left->keys.pop_back();
            left->children.pop_back();
        }
        return;
    }

    // 2. Try borrowing from right sibling.
    if (child_idx + 1U < parent->children.size() &&
        parent->children[child_idx + 1U]->keys.size() > min_k) {
        Node* right = parent->children[child_idx + 1U].get();
        if (child->is_leaf) {
            child->keys.push_back(std::move(right->keys.front()));
            child->leaf_rids.push_back(std::move(right->leaf_rids.front()));
            right->keys.erase(right->keys.begin());
            right->leaf_rids.erase(right->leaf_rids.begin());
            parent->keys[child_idx] = right->keys.front();
        } else {
            child->keys.push_back(std::move(parent->keys[child_idx]));
            child->children.push_back(std::move(right->children.front()));
            parent->keys[child_idx] = std::move(right->keys.front());
            right->keys.erase(right->keys.begin());
            right->children.erase(right->children.begin());
        }
        return;
    }

    // 3. Merge into left sibling (if exists) or merge right sibling into child.
    const std::size_t left_idx = (child_idx > 0) ? (child_idx - 1U) : child_idx;
    const std::size_t right_idx = left_idx + 1U;
    Node* left = parent->children[left_idx].get();
    Node* right = parent->children[right_idx].get();

    if (left->is_leaf) {
        left->keys.insert(left->keys.end(), std::make_move_iterator(right->keys.begin()),
                          std::make_move_iterator(right->keys.end()));
        left->leaf_rids.insert(left->leaf_rids.end(),
                               std::make_move_iterator(right->leaf_rids.begin()),
                               std::make_move_iterator(right->leaf_rids.end()));
        left->next = right->next;
        if (right->next != nullptr) {
            right->next->prev = left;
        }
    } else {
        left->keys.push_back(std::move(parent->keys[left_idx]));
        left->keys.insert(left->keys.end(), std::make_move_iterator(right->keys.begin()),
                          std::make_move_iterator(right->keys.end()));
        left->children.insert(left->children.end(),
                              std::make_move_iterator(right->children.begin()),
                              std::make_move_iterator(right->children.end()));
    }

    parent->keys.erase(parent->keys.begin() + static_cast<std::ptrdiff_t>(left_idx));
    parent->children.erase(parent->children.begin() + static_cast<std::ptrdiff_t>(right_idx));
}

std::vector<RecordId> BPlusTreeIndex::find_eq(const IndexKey& key) const {
    const Node* leaf = find_leaf(key);
    if (leaf == nullptr) {
        return {};
    }
    const auto it = std::lower_bound(leaf->keys.begin(), leaf->keys.end(), key);
    if (it == leaf->keys.end() || *it != key) {
        return {};
    }
    const auto idx = static_cast<std::size_t>(it - leaf->keys.begin());
    return leaf->leaf_rids[idx];
}

Result<std::vector<RecordId>> BPlusTreeIndex::range_scan(
    const std::optional<IndexKey>& min_key, bool min_inclusive,
    const std::optional<IndexKey>& max_key, bool max_inclusive) const {
    if (min_key.has_value() && max_key.has_value()) {
        if (*min_key > *max_key || (*min_key == *max_key && (!min_inclusive || !max_inclusive))) {
            return std::vector<RecordId>{};
        }
    }

    std::vector<RecordId> results;
    const Node* leaf = min_key.has_value() ? find_leaf(*min_key) : leftmost_leaf();
    if (leaf == nullptr) {
        return results;
    }

    std::size_t start_idx = 0;
    if (min_key.has_value()) {
        const auto it = min_inclusive
                            ? std::lower_bound(leaf->keys.begin(), leaf->keys.end(), *min_key)
                            : std::upper_bound(leaf->keys.begin(), leaf->keys.end(), *min_key);
        start_idx = static_cast<std::size_t>(it - leaf->keys.begin());
    }

    while (leaf != nullptr) {
        for (std::size_t i = start_idx; i < leaf->keys.size(); ++i) {
            const IndexKey& k = leaf->keys[i];
            if (min_key.has_value()) {
                if (min_inclusive ? (k < *min_key) : (k <= *min_key)) {
                    continue;
                }
            }
            if (max_key.has_value()) {
                if (max_inclusive ? (k > *max_key) : (k >= *max_key)) {
                    return results;
                }
            }
            const auto& rids = leaf->leaf_rids[i];
            results.insert(results.end(), rids.begin(), rids.end());
        }
        leaf = leaf->next;
        start_idx = 0;
    }

    return results;
}

std::vector<std::pair<IndexKey, RecordId>> BPlusTreeIndex::all_entries() const {
    std::vector<std::pair<IndexKey, RecordId>> out;
    out.reserve(entry_count_);
    const Node* leaf = leftmost_leaf();
    while (leaf != nullptr) {
        for (std::size_t i = 0; i < leaf->keys.size(); ++i) {
            for (const RecordId& rid : leaf->leaf_rids[i]) {
                out.emplace_back(leaf->keys[i], rid);
            }
        }
        leaf = leaf->next;
    }
    return out;
}

void BPlusTreeIndex::clear() {
    root_ = std::make_unique<Node>();
    key_count_ = 0;
    entry_count_ = 0;
}

IndexStats BPlusTreeIndex::stats() const {
    std::size_t nodes = 0;
    std::size_t height = 0;
    if (key_count_ > 0) {
        count_nodes_and_height(root_.get(), 1U, nodes, height);
    } else {
        nodes = 1U;
        height = 0U;
    }
    return IndexStats{
        .key_count = key_count_,
        .entry_count = entry_count_,
        .height = height,
        .node_count = nodes,
    };
}

void BPlusTreeIndex::count_nodes_and_height(const Node* node, std::size_t depth,
                                            std::size_t& nodes_out,
                                            std::size_t& height_out) const noexcept {
    if (node == nullptr) {
        return;
    }
    ++nodes_out;
    if (node->is_leaf) {
        if (depth > height_out) {
            height_out = depth;
        }
        return;
    }
    for (const auto& child : node->children) {
        count_nodes_and_height(child.get(), depth + 1U, nodes_out, height_out);
    }
}

Status BPlusTreeIndex::validate_tree() const {
    if (root_ == nullptr) {
        return make_error(ErrorCode::InternalError, "B+ tree root is null");
    }
    std::optional<std::size_t> leaf_depth;
    std::vector<const Node*> leaves;
    const Status st = validate_node(root_.get(), true, 1U, leaf_depth, std::nullopt, std::nullopt,
                                    leaves);
    if (!st.ok()) {
        return st.error();
    }

    if (leaves.empty()) {
        return make_error(ErrorCode::InternalError, "B+ tree has zero leaves");
    }
    if (leaves.front()->prev != nullptr || leaves.back()->next != nullptr) {
        return make_error(ErrorCode::InternalError, "B+ tree leaf list endpoints are non-null");
    }
    for (std::size_t i = 0; i + 1U < leaves.size(); ++i) {
        if (leaves[i]->next != leaves[i + 1U] || leaves[i + 1U]->prev != leaves[i]) {
            return make_error(ErrorCode::InternalError, "B+ tree leaf sibling links corrupted");
        }
    }
    return Status::success();
}

Status BPlusTreeIndex::validate_node(const Node* node, bool is_root, std::size_t depth,
                                     std::optional<std::size_t>& leaf_depth,
                                     const std::optional<IndexKey>& lower_bound,
                                     const std::optional<IndexKey>& upper_bound,
                                     std::vector<const Node*>& leaves_in_order) const {
    if (node == nullptr) {
        return make_error(ErrorCode::InternalError, "Null child in B+ tree");
    }
    if (!is_root) {
        if (node->keys.size() < min_keys() || node->keys.size() > max_keys_) {
            return make_error(ErrorCode::InternalError, "B+ tree node key count out of bounds");
        }
    } else {
        if (node->keys.size() > max_keys_) {
            return make_error(ErrorCode::InternalError, "B+ tree root exceeds max_keys");
        }
        if (!node->is_leaf && node->keys.empty()) {
            return make_error(ErrorCode::InternalError, "Non-leaf B+ tree root has zero keys");
        }
    }

    for (std::size_t i = 0; i < node->keys.size(); ++i) {
        if (i > 0 && !(node->keys[i - 1U] < node->keys[i])) {
            return make_error(ErrorCode::InternalError, "B+ tree node keys not strictly sorted");
        }
        if (lower_bound.has_value() && node->keys[i] < *lower_bound) {
            return make_error(ErrorCode::InternalError, "B+ tree key violates lower bound");
        }
        if (upper_bound.has_value() && !(node->keys[i] < *upper_bound)) {
            return make_error(ErrorCode::InternalError, "B+ tree key violates upper bound");
        }
    }

    if (node->is_leaf) {
        if (node->leaf_rids.size() != node->keys.size()) {
            return make_error(ErrorCode::InternalError, "Leaf RID vector count mismatch");
        }
        for (const auto& rids : node->leaf_rids) {
            if (rids.empty()) {
                return make_error(ErrorCode::InternalError, "Leaf key has empty RID list");
            }
        }
        if (!leaf_depth.has_value()) {
            leaf_depth = depth;
        } else if (*leaf_depth != depth) {
            return make_error(ErrorCode::InternalError, "B+ tree leaves are not at uniform depth");
        }
        leaves_in_order.push_back(node);
        return Status::success();
    }

    if (node->children.size() != node->keys.size() + 1U) {
        return make_error(ErrorCode::InternalError, "Internal node children count mismatch");
    }
    for (std::size_t i = 0; i < node->children.size(); ++i) {
        const std::optional<IndexKey> child_lower =
            (i == 0) ? lower_bound : std::optional<IndexKey>(node->keys[i - 1U]);
        const std::optional<IndexKey> child_upper =
            (i == node->keys.size()) ? upper_bound : std::optional<IndexKey>(node->keys[i]);
        const Status st = validate_node(node->children[i].get(), false, depth + 1U, leaf_depth,
                                        child_lower, child_upper, leaves_in_order);
        if (!st.ok()) {
            return st.error();
        }
    }
    return Status::success();
}

}  // namespace nexus
