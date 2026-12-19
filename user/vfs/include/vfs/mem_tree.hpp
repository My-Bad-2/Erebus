#pragma once

#include <algorithm>
#include <array>
#include <containers/avl_tree.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <utility>

#include "rt/vfs/path.hpp"
#include "rt/vfs/types.hpp"
#include "sys/errors.hpp"
#include "vfs_server/backend.hpp"

namespace user::vfs::mem_tree {
template <typename NodeT>
struct DirChild : ulib::AvlNode {
  std::uint8_t name_len{0};
  std::uint32_t subtree_size{1};
  std::array<char, rt::vfs::MAX_NAME> name{};
  NodeT* target{nullptr};

  [[nodiscard]] std::string_view name_view() const noexcept { return {name.data(), name_len}; }
};

template <typename NodeT>
struct DirChildTraits {
  [[nodiscard]] static bool less(const DirChild<NodeT>& a, const DirChild<NodeT>& b) noexcept {
    return a.name_view() < b.name_view();
  }

  static bool update(DirChild<NodeT>& node) noexcept {
    const auto* l = ulib::AvlTree<DirChild<NodeT>, DirChildTraits>::left(node);
    const auto* r = ulib::AvlTree<DirChild<NodeT>, DirChildTraits>::right(node);
    const std::uint32_t next_size =
        1 + (l != nullptr ? l->subtree_size : 0) + (r != nullptr ? r->subtree_size : 0);
    if (node.subtree_size == next_size) {
      return false;
    }

    node.subtree_size = next_size;
    return true;
  }
};

template <typename NodeT>
using ChildTree = ulib::AvlTree<DirChild<NodeT>, DirChildTraits<NodeT>>;

template <typename NodeT>
[[nodiscard]] DirChild<NodeT>* find_child(NodeT& dir, std::string_view name) noexcept {
  DirChild<NodeT>* c =
      dir.children.lower_bound(name, [](const DirChild<NodeT>& item, std::string_view k) noexcept {
        return item.name_view() < k;
      });
  return (c != nullptr && c->name_view() == name) ? c : nullptr;
}

template <typename NodeT>
[[nodiscard]] const DirChild<NodeT>* find_nth_child(const NodeT& dir,
                                                    std::uint64_t index) noexcept {
  const DirChild<NodeT>* cur = dir.children.root();
  while (cur != nullptr) {
    const auto* l = ChildTree<NodeT>::left(*cur);
    const std::uint32_t left_count = (l != nullptr) ? l->subtree_size : 0u;
    if (index < left_count) {
      cur = l;
    } else if (index == left_count) {
      return cur;
    } else {
      index -= (left_count + 1u);
      cur = ChildTree<NodeT>::right(*cur);
    }
  }

  return nullptr;
}

template <typename NodeT, typename FindNodeFn>
[[nodiscard]] sys::Result<NodeT*> resolve_path(FindNodeFn&& find_node, std::uint64_t dir_node_id,
                                               std::string_view rel_path) noexcept {
  NodeT* cur = find_node(dir_node_id);
  if (cur == nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::NotFound);
  }

  if (rel_path == "/") {
    return cur;
  }

  std::size_t i = 1;  // Skip leading '/'.
  while (i < rel_path.size()) {
    if (cur->kind != rt::vfs::NodeKind::Directory) {
      return std::unexpected(sys::Error::InvalidArgument);
    }

    const std::size_t next = rel_path.find('/', i);
    const std::string_view comp =
        (next == std::string_view::npos) ? rel_path.substr(i) : rel_path.substr(i, next - i);
    DirChild<NodeT>* entry = find_child(*cur, comp);
    if (entry == nullptr || entry->target == nullptr) {
      return std::unexpected(sys::Error::NotFound);
    }

    cur = entry->target;
    if (next == std::string_view::npos) {
      break;
    }

    i = next + 1;
  }

  return cur;
}

template <typename NodeT, typename FindNodeFn>
[[nodiscard]] sys::Result<std::pair<NodeT*, std::string_view>> resolve_parent(
    FindNodeFn&& find_node, std::uint64_t dir_node_id, std::string_view rel_path) noexcept {
  if (rel_path == "/") [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto [parent_path, leaf] = rt::vfs::split_parent_leaf(rel_path);
  if (leaf.empty() || leaf.size() > rt::vfs::MAX_NAME) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const auto parent = resolve_path<NodeT>(find_node, dir_node_id, parent_path);
  if (!parent) {
    return std::unexpected(parent.error());
  }

  if ((*parent)->kind != rt::vfs::NodeKind::Directory) {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  return std::pair{*parent, leaf};
}

template <typename NodeT>
[[nodiscard]] sys::Result<vfs_server::ReadDirBatch> fill_readdir_batch(
    const NodeT& dir, std::uint64_t cursor, std::span<rt::vfs::DirEntry> out) noexcept {
  if (dir.kind != rt::vfs::NodeKind::Directory) {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  vfs_server::ReadDirBatch batch{.next_cursor = cursor, .count = 0, .eof = true};
  if (cursor >= dir.child_count) {
    return batch;
  }

  std::uint64_t idx = cursor;
  const DirChild<NodeT>* child = find_nth_child(dir, cursor);
  while (child != nullptr) {
    if (batch.count >= out.size()) {
      batch.eof = false;
      break;
    }

    rt::vfs::DirEntry& dst = out[batch.count++];
    dst.node_id = child->target != nullptr ? child->target->id : 0;
    dst.kind = child->target != nullptr ? child->target->kind : rt::vfs::NodeKind::Unknown;
    dst.name_len = child->name_len;
    std::memcpy(dst.name.data(), child->name.data(), child->name_len);
    ++idx;
    batch.next_cursor = idx;
    child = ChildTree<NodeT>::next(*child);
  }

  return batch;
}

template <typename NodeT>
[[nodiscard]] bool is_ancestor(const NodeT* potential_ancestor, const NodeT* candidate) noexcept {
  while (candidate != nullptr) {
    if (candidate == potential_ancestor) {
      return true;
    }

    candidate = candidate->parent;
  }

  return false;
}
}  // namespace user::vfs::mem_tree
