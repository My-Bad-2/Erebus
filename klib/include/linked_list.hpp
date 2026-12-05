#pragma once

#include <assert.h>

#include <concepts>
#include <cstddef>
#include <iterator>
#include <type_traits>
#include <utility>

#include "internal/compiler.h"

namespace KLIB_NAMESPACE {
template <typename T, typename Tag = void>
class SList;

template <typename T, typename Tag, bool Const>
class SListIterator;

template <typename T, typename Tag = void>
class SListNode {
  SListNode* m_next{nullptr};
  friend class SList<T, Tag>;
  friend class SListIterator<T, Tag, true>;
  friend class SListIterator<T, Tag, false>;

 public:
  constexpr SListNode() noexcept = default;
  constexpr ~SListNode() noexcept = default;

  SListNode(const SListNode&) = delete ("SListNode links cannot be copied");
  SListNode& operator=(const SListNode&) = delete ("SListNode links cannot be copied");
  SListNode(SListNode&&) =
      delete ("SListNode links cannot be moved while intrusive pointers exist");
  SListNode& operator=(SListNode&&) =
      delete ("SListNode links cannot be moved while intrusive pointers exist");

  [[nodiscard]] constexpr T* as_item() noexcept { return static_cast<T*>(this); }
  [[nodiscard]] constexpr const T* as_item() const noexcept { return static_cast<const T*>(this); }

  [[nodiscard]] constexpr bool is_linked() const noexcept { return m_next != nullptr; }
};

namespace detail {
// End of every SList<T, Tag>. Never dereferenced as an item.
template <typename T, typename Tag>
inline constinit SListNode<T, Tag> slist_end{};
}  // namespace detail

template <typename T, typename Tag, bool Const>
class SListIterator {
  using node_type = std::conditional_t<Const, const SListNode<T, Tag>, SListNode<T, Tag>>;
  node_type* m_current{nullptr};

  friend class SList<T, Tag>;
  template <typename, typename, bool>
  friend class SListIterator;

  explicit constexpr SListIterator(node_type* node) noexcept : m_current(node) {}

 public:
  using iterator_category = std::forward_iterator_tag;
  using iterator_concept = std::forward_iterator_tag;
  using value_type = T;
  using difference_type = std::ptrdiff_t;
  using pointer = std::conditional_t<Const, const T*, T*>;
  using reference = std::conditional_t<Const, const T&, T&>;

  constexpr SListIterator() noexcept = default;
  constexpr SListIterator(const SListIterator&) noexcept = default;
  constexpr SListIterator& operator=(const SListIterator&) noexcept = default;
  constexpr SListIterator(SListIterator&&) noexcept = default;
  constexpr SListIterator& operator=(SListIterator&&) noexcept = default;

  constexpr SListIterator(const SListIterator<T, Tag, false>& other) noexcept
    requires Const
      : m_current(other.m_current) {}

  [[nodiscard]] constexpr reference operator*() const noexcept {
    if !consteval {
      assert((m_current != nullptr && m_current != &detail::slist_end<T, Tag>));
    }

    return *m_current->as_item();
  }

  [[nodiscard]] constexpr pointer operator->() const noexcept {
    if !consteval {
      assert((m_current != nullptr && m_current != &detail::slist_end<T, Tag>));
    }

    return m_current->as_item();
  }

  constexpr SListIterator& operator++() noexcept {
    if !consteval {
      assert((m_current != nullptr && m_current != &detail::slist_end<T, Tag>));
    }

    m_current = m_current->m_next;
    return *this;
  }

  constexpr SListIterator operator++(int) noexcept {
    const SListIterator tmp = *this;
    ++(*this);
    return tmp;
  }

  [[nodiscard]] friend constexpr bool operator==(const SListIterator&,
                                                 const SListIterator&) noexcept = default;
};

template <typename T, typename Tag>
class SList {
  using node_type = SListNode<T, Tag>;

  [[nodiscard]] static constexpr node_type* sentinel() noexcept {
    return &detail::slist_end<T, Tag>;
  }

  [[nodiscard]] static constexpr node_type* node_of(T& item) noexcept {
    static_assert(std::derived_from<T, node_type>,
                  "SList type T must derive from SListNode<T, Tag>");
    return static_cast<node_type*>(&item);
  }

  [[nodiscard]] static constexpr const node_type* node_of(const T& item) noexcept {
    static_assert(std::derived_from<T, node_type>,
                  "SList type T must derive from SListNode<T, Tag>");
    return static_cast<const node_type*>(&item);
  }

  node_type m_head{};

  template <class Self>
  using iterator_for = std::conditional_t<std::is_const_v<Self>, SListIterator<T, Tag, true>,
                                          SListIterator<T, Tag, false>>;

 public:
  using value_type = T;
  using size_type = std::size_t;
  using iterator = SListIterator<T, Tag, false>;
  using const_iterator = SListIterator<T, Tag, true>;

  constexpr SList() noexcept { m_head.m_next = sentinel(); }

  SList(const SList&) = delete ("Intrusive SList cannot be copied");
  SList& operator=(const SList&) = delete ("Intrusive SList cannot be copied");

  constexpr SList(SList&& other) noexcept {
    m_head.m_next = std::exchange(other.m_head.m_next, sentinel());
  }

  constexpr SList& operator=(SList&& other) noexcept {
    if (this != &other) {
      clear();
      m_head.m_next = std::exchange(other.m_head.m_next, sentinel());
    }

    return *this;
  }

  constexpr void swap(SList& other) noexcept { std::swap(m_head.m_next, other.m_head.m_next); }

  template <class Self>
  [[nodiscard]] constexpr auto begin(this Self& self) noexcept {
    return iterator_for<Self>(self.m_head.m_next);
  }

  template <class Self>
  [[nodiscard]] constexpr auto end(this Self&) noexcept {
    return iterator_for<Self>(sentinel());
  }

  template <class Self>
  [[nodiscard]] constexpr auto before_begin(this Self& self) noexcept {
    return iterator_for<Self>(&self.m_head);
  }

  [[nodiscard]] constexpr const_iterator cbegin() const noexcept { return begin(); }
  [[nodiscard]] constexpr const_iterator cend() const noexcept { return end(); }
  [[nodiscard]] constexpr const_iterator cbefore_begin() const noexcept { return before_begin(); }

  template <class Self>
  [[nodiscard]] constexpr decltype(auto) front(this Self& self) noexcept {
    if !consteval {
      assert(!self.empty());
    }

    return *iterator_for<Self>(self.m_head.m_next);
  }

  [[nodiscard]] constexpr iterator iterator_to(T& item) noexcept {
    node_type* node = node_of(item);
    if !consteval {
      assert(node->is_linked());
    }

    return iterator(node);
  }

  [[nodiscard]] constexpr const_iterator iterator_to(const T& item) const noexcept {
    const node_type* node = node_of(item);
    if !consteval {
      assert(node->is_linked());
    }

    return const_iterator(node);
  }

  [[nodiscard]] constexpr bool empty() const noexcept { return m_head.m_next == sentinel(); }

  constexpr void push_front(T& item) noexcept {
    node_type* node = node_of(item);
    if !consteval {
      assert(!node->is_linked());
    }

    node->m_next = m_head.m_next;
    m_head.m_next = node;
  }

  // Requires: the list is not empty.
  constexpr T* pop_front() noexcept {
    if !consteval {
      assert(!empty());
    }

    node_type* front_node = m_head.m_next;
    m_head.m_next = front_node->m_next;

    front_node->m_next = nullptr;
    return front_node->as_item();
  }

  constexpr iterator insert_after(const_iterator pos, T& item) noexcept {
    node_type* pos_node = const_cast<node_type*>(pos.m_current);
    node_type* new_node = node_of(item);
    if !consteval {
      assert(pos_node != nullptr && pos_node != sentinel() && !new_node->is_linked());
    }

    new_node->m_next = pos_node->m_next;
    pos_node->m_next = new_node;

    return iterator(new_node);
  }

  // Requires: there is an item after pos.
  constexpr T* erase_after(const_iterator pos) noexcept {
    node_type* pos_node = const_cast<node_type*>(pos.m_current);
    if !consteval {
      assert(pos_node != nullptr && pos_node != sentinel() && pos_node->m_next != sentinel());
    }

    node_type* target_node = pos_node->m_next;
    pos_node->m_next = target_node->m_next;

    target_node->m_next = nullptr;
    return target_node->as_item();
  }

  constexpr bool remove(T& item) noexcept {
    node_type* target = node_of(item);
    if (!target->is_linked()) {
      return false;
    }

    for (node_type* curr = &m_head; curr->m_next != sentinel(); curr = curr->m_next) {
      if (curr->m_next == target) {
        curr->m_next = target->m_next;
        target->m_next = nullptr;
        return true;
      }
    }

    return false;
  }

  constexpr void reverse() noexcept {
    node_type* prev = sentinel();
    node_type* curr = m_head.m_next;

    while (curr != sentinel()) {
      node_type* next = curr->m_next;
      curr->m_next = prev;
      prev = curr;
      curr = next;
    }

    m_head.m_next = prev;
  }

  constexpr void clear() noexcept {
    node_type* curr = m_head.m_next;
    while (curr != sentinel()) {
      curr = std::exchange(curr->m_next, nullptr);
    }

    m_head.m_next = sentinel();
  }
};
}  // namespace KLIB_NAMESPACE
