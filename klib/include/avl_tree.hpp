#pragma once

#include <assert.h>

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <type_traits>

#include "internal/compiler.h"

namespace KLIB_NAMESPACE {
template <typename Traits, typename T>
concept AvlTraits = requires(const T& a, const T& b) {
  { Traits::less(a, b) } noexcept -> std::same_as<bool>;
};

template <typename Traits, typename T>
concept AvlHasUpdate =
    requires(T& item) {
      { Traits::update(item) } noexcept;
    } && (std::same_as<decltype(Traits::update(std::declval<T&>())), void> ||
          std::same_as<decltype(Traits::update(std::declval<T&>())), bool>);

template <typename T, typename Traits>
  requires AvlTraits<Traits, T>
class AvlTree;

class AvlNode {
  template <typename T, typename Traits>
    requires AvlTraits<Traits, T>
  friend class AvlTree;

  AvlNode* m_parent{nullptr};
  AvlNode* m_left{nullptr};
  AvlNode* m_right{nullptr};
  std::int8_t m_height{0};  // In the tree. 0 means not in one.

 public:
  constexpr AvlNode() noexcept = default;

  AvlNode(const AvlNode&) = delete ("AvlNode links cannot be copied");
  AvlNode& operator=(const AvlNode&) = delete ("AvlNode links cannot be copied");
  AvlNode(AvlNode&&) = delete ("AvlNode links cannot be moved while intrusive pointers may exist");
  AvlNode& operator=(AvlNode&&) =
      delete ("AvlNode links cannot be moved while intrusive pointers may exist");

  [[nodiscard]] constexpr bool in_tree() const noexcept { return m_height != 0; }
};

template <typename Traits, typename T>
concept AvlMemberNode = requires(const T& item, const AvlNode* node) {
  { Traits::node(item) } noexcept -> std::same_as<const AvlNode&>;
  { Traits::item(node) } noexcept -> std::same_as<const T*>;
};

template <typename T, AvlNode T::* Member>
struct AvlMember {
  static_assert(std::is_standard_layout_v<T>, "AvlMember requires standard-layout T");

  [[nodiscard]] static const AvlNode& node(const T& item) noexcept { return item.*Member; }

  [[nodiscard]] static const T* item(const AvlNode* node) noexcept {
    if (node == nullptr) {
      return nullptr;
    }

    const auto offset = reinterpret_cast<std::uintptr_t>(&(static_cast<T*>(nullptr)->*Member));
    return reinterpret_cast<const T*>(reinterpret_cast<const std::byte*>(node) - offset);
  }
};

template <typename T, typename Traits>
  requires AvlTraits<Traits, T>
class AvlTree {
  static_assert(AvlMemberNode<Traits, T> || std::derived_from<T, AvlNode>,
                "T must derive from AvlNode or Traits must satisfy AvlMemberNode");

  AvlNode* m_root{nullptr};

  // Extracts mutable AvlNode* only for internal link mutation; public const APIs never expose T*.
  [[nodiscard]] static constexpr AvlNode* node_of(const T& item) noexcept {
    if constexpr (AvlMemberNode<Traits, T>) {
      return const_cast<AvlNode*>(&Traits::node(item));
    } else {
      return const_cast<AvlNode*>(static_cast<const AvlNode*>(&item));
    }
  }

  [[nodiscard]] static constexpr const T* const_item_of(const AvlNode* node) noexcept {
    if (node == nullptr) {
      return nullptr;
    }

    if constexpr (AvlMemberNode<Traits, T>) {
      return Traits::item(node);
    } else {
      return static_cast<const T*>(node);
    }
  }

  [[nodiscard]] static constexpr T* item_of(const AvlNode* node) noexcept {
    return const_cast<T*>(const_item_of(node));
  }

  [[nodiscard]] static constexpr int height(const AvlNode* node) noexcept {
    return node != nullptr ? node->m_height : 0;
  }

  // Returns true if augmented state changed (or may have changed for void update()).
  static constexpr bool refresh(AvlNode* node) noexcept {
    node->m_height =
        static_cast<std::int8_t>(1 + std::max(height(node->m_left), height(node->m_right)));

    if constexpr (AvlHasUpdate<Traits, T>) {
      if constexpr (std::same_as<decltype(Traits::update(*item_of(node))), bool>) {
        return Traits::update(*item_of(node));
      } else {
        Traits::update(*item_of(node));
        return true;
      }
    } else {
      return false;
    }
  }

  constexpr void replace_child(const AvlNode* old_child, AvlNode* new_child) noexcept {
    AvlNode* parent = old_child->m_parent;
    if (parent == nullptr) {
      m_root = new_child;
    } else if (parent->m_left == old_child) {
      parent->m_left = new_child;
    } else {
      parent->m_right = new_child;
    }
  }

  constexpr AvlNode* rotate_left(AvlNode* node) noexcept {
    AvlNode* pivot = node->m_right;

    node->m_right = pivot->m_left;
    if (pivot->m_left != nullptr) {
      pivot->m_left->m_parent = node;
    }

    pivot->m_parent = node->m_parent;
    replace_child(node, pivot);
    pivot->m_left = node;
    node->m_parent = pivot;

    refresh(node);
    refresh(pivot);
    return pivot;
  }

  constexpr AvlNode* rotate_right(AvlNode* node) noexcept {
    AvlNode* pivot = node->m_left;

    node->m_left = pivot->m_right;
    if (pivot->m_right != nullptr) {
      pivot->m_right->m_parent = node;
    }

    pivot->m_parent = node->m_parent;
    replace_child(node, pivot);
    pivot->m_right = node;
    node->m_parent = pivot;

    refresh(node);
    refresh(pivot);
    return pivot;
  }

  constexpr void rebalance_upwards(AvlNode* node, const AvlNode* must_visit = nullptr) noexcept {
    while (node != nullptr) {
      const bool replaced_erased = (node == must_visit);
      if (replaced_erased) {
        must_visit = nullptr;
      }

      const std::int8_t old_height = node->m_height;
      bool aug_changed = refresh(node);
      if constexpr (AvlHasUpdate<Traits, T>) {
        // Spliced successor checks against its own pre-splice value, so force one parent walk.
        aug_changed |= replaced_erased;
      }

      const int balance = height(node->m_left) - height(node->m_right);
      if (balance > 1) {
        if !consteval {
          assert(node->m_left != nullptr);
        }

        if (height(node->m_left->m_left) < height(node->m_left->m_right)) {
          rotate_left(node->m_left);
        }

        node = rotate_right(node);
        if constexpr (AvlHasUpdate<Traits, T>) {
          aug_changed = true;
        }
      } else if (balance < -1) {
        if !consteval {
          assert(node->m_right != nullptr);
        }

        if (height(node->m_right->m_right) < height(node->m_right->m_left)) {
          rotate_right(node->m_right);
        }

        node = rotate_left(node);
        if constexpr (AvlHasUpdate<Traits, T>) {
          aug_changed = true;
        }
      }

      if (must_visit == nullptr && !aug_changed && node->m_height == old_height) {
        break;
      }

      node = node->m_parent;
    }
  }

  [[nodiscard]] static constexpr AvlNode* next_node(const AvlNode* node) noexcept {
    if (node->m_right != nullptr) {
      AvlNode* lowest = node->m_right;
      while (lowest->m_left != nullptr) {
        lowest = lowest->m_left;
      }

      return lowest;
    }

    AvlNode* parent = node->m_parent;
    while (parent != nullptr && parent->m_right == node) {
      node = parent;
      parent = parent->m_parent;
    }

    return parent;
  }

  [[nodiscard]] static constexpr AvlNode* prev_node(const AvlNode* node) noexcept {
    if (node->m_left != nullptr) {
      AvlNode* highest = node->m_left;
      while (highest->m_right != nullptr) {
        highest = highest->m_right;
      }

      return highest;
    }

    AvlNode* parent = node->m_parent;
    while (parent != nullptr && parent->m_left == node) {
      node = parent;
      parent = parent->m_parent;
    }

    return parent;
  }

  [[nodiscard]] constexpr bool is_subtree_consistent(const AvlNode* node, const T* min_item,
                                                     const T* max_item,
                                                     int depth = 0) const noexcept {
    if (node == nullptr) {
      return true;
    }

    // Bounds recursion against cyclic corruption (max AVL height in 64-bit space is ~92).
    constexpr int kMaxAvlDepth = 96;
    if (depth > kMaxAvlDepth) [[unlikely]] {
      return false;
    }

    const T* item = const_item_of(node);
    if ((min_item != nullptr && Traits::less(*item, *min_item)) ||
        (max_item != nullptr && Traits::less(*max_item, *item))) {
      return false;
    }

    const AvlNode* left = node->m_left;
    const AvlNode* right = node->m_right;

    const bool links_hold = (left == nullptr || left->m_parent == node) &&
                            (right == nullptr || right->m_parent == node);

    const int left_h = height(left);
    const int right_h = height(right);
    const int balance = left_h - right_h;
    const bool balance_holds =
        balance >= -1 && balance <= 1 && node->m_height == 1 + std::max(left_h, right_h);

    return links_hold && balance_holds && is_subtree_consistent(left, min_item, item, depth + 1) &&
           is_subtree_consistent(right, item, max_item, depth + 1);
  }

 public:
  template <bool Const>
  class Iterator {
    using NodePtr = std::conditional_t<Const, const AvlNode*, AvlNode*>;
    NodePtr m_curr{nullptr};

   public:
    using iterator_category = std::forward_iterator_tag;
    using iterator_concept = std::forward_iterator_tag;
    using value_type = std::conditional_t<Const, const T, T>;
    using difference_type = std::ptrdiff_t;

    constexpr Iterator() noexcept = default;
    constexpr explicit Iterator(NodePtr curr) noexcept : m_curr(curr) {}
    constexpr Iterator(const Iterator<false>& other) noexcept
      requires Const
        : m_curr(other.m_curr) {}

    [[nodiscard]] constexpr value_type& operator*() const noexcept {
      if !consteval {
        assert(m_curr != nullptr);
      }

      if constexpr (Const) {
        return *const_item_of(m_curr);
      } else {
        return *item_of(m_curr);
      }
    }

    [[nodiscard]] constexpr value_type* operator->() const noexcept { return &(**this); }

    constexpr Iterator& operator++() noexcept {
      if !consteval {
        assert(m_curr != nullptr);
      }

      m_curr = next_node(m_curr);
      return *this;
    }

   private:
    friend class Iterator<true>;
    friend class Iterator<false>;

   public:
    constexpr Iterator operator++(int) noexcept {
      const Iterator tmp = *this;
      ++*this;
      return tmp;
    }

    [[nodiscard]] constexpr bool operator==(const Iterator& other) const noexcept = default;
    [[nodiscard]] constexpr bool operator==(std::default_sentinel_t) const noexcept {
      return m_curr == nullptr;
    }
  };

  constexpr AvlTree() noexcept = default;

  AvlTree(const AvlTree&) = delete ("Intrusive AvlTree cannot be copied");
  AvlTree& operator=(const AvlTree&) = delete ("Intrusive AvlTree cannot be copied");

  constexpr AvlTree(AvlTree&& other) noexcept : m_root(std::exchange(other.m_root, nullptr)) {}

  constexpr AvlTree& operator=(AvlTree&& other) noexcept {
    if (this != &other) {
      if !consteval {
        assert(empty());
      }

      m_root = std::exchange(other.m_root, nullptr);
    }

    return *this;
  }

  [[nodiscard]] constexpr bool empty() const noexcept { return m_root == nullptr; }

  template <typename Self>
  [[nodiscard]] constexpr auto* root(this Self& self) noexcept {
    if constexpr (std::is_const_v<Self>) {
      return const_item_of(self.m_root);
    } else {
      return item_of(self.m_root);
    }
  }

  [[nodiscard]] static constexpr T* left(T& item) noexcept {
    return item_of(node_of(item)->m_left);
  }

  [[nodiscard]] static constexpr const T* left(const T& item) noexcept {
    return const_item_of(node_of(item)->m_left);
  }

  [[nodiscard]] static constexpr T* right(T& item) noexcept {
    return item_of(node_of(item)->m_right);
  }

  [[nodiscard]] static constexpr const T* right(const T& item) noexcept {
    return const_item_of(node_of(item)->m_right);
  }

  [[nodiscard]] static constexpr T* next(T& item) noexcept {
    return item_of(next_node(node_of(item)));
  }

  [[nodiscard]] static constexpr const T* next(const T& item) noexcept {
    return const_item_of(next_node(node_of(item)));
  }

  [[nodiscard]] static constexpr T* prev(T& item) noexcept {
    return item_of(prev_node(node_of(item)));
  }

  [[nodiscard]] static constexpr const T* prev(const T& item) noexcept {
    return const_item_of(prev_node(node_of(item)));
  }

  constexpr void insert(T& item) noexcept {
    AvlNode* node = node_of(item);
    if !consteval {
      assert(!node->in_tree());
    }

    AvlNode* parent = nullptr;
    AvlNode** link = &m_root;

    while (*link != nullptr) {
      parent = *link;
      link = Traits::less(item, *const_item_of(parent)) ? &parent->m_left : &parent->m_right;
    }

    node->m_parent = parent;
    node->m_left = nullptr;
    node->m_right = nullptr;
    node->m_height = 1;
    *link = node;

    if constexpr (AvlHasUpdate<Traits, T>) {
      Traits::update(*item_of(node));
    }

    rebalance_upwards(parent);
  }

  constexpr void erase(const T& item) noexcept {
    AvlNode* node = node_of(item);
    if !consteval {
      assert(node->in_tree());
    }

    AvlNode* retrace_from;
    AvlNode* must_visit = nullptr;

    if (node->m_left != nullptr && node->m_right != nullptr) {
      // Two children: the next node in order takes this one's place.
      AvlNode* next = node->m_right;
      while (next->m_left != nullptr) {
        next = next->m_left;
      }

      if (next->m_parent == node) {
        retrace_from = next;
      } else {
        retrace_from = next->m_parent;
        retrace_from->m_left = next->m_right;
        if (next->m_right != nullptr) {
          next->m_right->m_parent = retrace_from;
        }

        next->m_right = node->m_right;
        next->m_right->m_parent = next;
      }

      next->m_left = node->m_left;
      next->m_left->m_parent = next;
      next->m_parent = node->m_parent;
      next->m_height = node->m_height;
      replace_child(node, next);
      must_visit = next;
    } else {
      AvlNode* child = node->m_left != nullptr ? node->m_left : node->m_right;
      if (child != nullptr) {
        child->m_parent = node->m_parent;
      }

      replace_child(node, child);
      retrace_from = node->m_parent;
    }

    node->m_parent = nullptr;
    node->m_left = nullptr;
    node->m_right = nullptr;
    node->m_height = 0;

    rebalance_upwards(retrace_from, must_visit);
  }

  template <typename Self>
  [[nodiscard]] constexpr auto* first(this Self& self) noexcept {
    AvlNode* node = self.m_root;
    while (node != nullptr && node->m_left != nullptr) {
      node = node->m_left;
    }

    if constexpr (std::is_const_v<Self>) {
      return const_item_of(node);
    } else {
      return item_of(node);
    }
  }

  template <typename Self>
  [[nodiscard]] constexpr auto* last(this Self& self) noexcept {
    AvlNode* node = self.m_root;
    while (node != nullptr && node->m_right != nullptr) {
      node = node->m_right;
    }

    if constexpr (std::is_const_v<Self>) {
      return const_item_of(node);
    } else {
      return item_of(node);
    }
  }

  // First item where !less_fn(item, key). Useful for heterogeneous key lookups (e.g. VMA by addr).
  template <typename Self, typename Key, typename Less>
  [[nodiscard]] constexpr auto* lower_bound(this Self& self, const Key& key,
                                            Less&& less_fn) noexcept {
    AvlNode* curr = self.m_root;
    AvlNode* result = nullptr;
    while (curr != nullptr) {
      const bool go_right = less_fn(*const_item_of(curr), key);
      result = go_right ? result : curr;
      curr = go_right ? curr->m_right : curr->m_left;
    }

    if constexpr (std::is_const_v<Self>) {
      return const_item_of(result);
    } else {
      return item_of(result);
    }
  }

  [[nodiscard]] constexpr Iterator<false> begin() noexcept {
    AvlNode* node = m_root;
    while (node != nullptr && node->m_left != nullptr) {
      node = node->m_left;
    }

    return Iterator<false>{node};
  }

  [[nodiscard]] constexpr Iterator<true> begin() const noexcept {
    const AvlNode* node = m_root;
    while (node != nullptr && node->m_left != nullptr) {
      node = node->m_left;
    }

    return Iterator<true>{node};
  }

  [[nodiscard]] constexpr Iterator<true> cbegin() const noexcept { return begin(); }
  [[nodiscard]] static constexpr std::default_sentinel_t end() noexcept {
    return std::default_sentinel;
  }

  [[nodiscard]] static constexpr std::default_sentinel_t cend() noexcept {
    return std::default_sentinel;
  }

  [[nodiscard]] constexpr bool is_consistent() const noexcept {
    return (m_root == nullptr || m_root->m_parent == nullptr) &&
           is_subtree_consistent(m_root, nullptr, nullptr);
  }
};
}  // namespace KLIB_NAMESPACE
