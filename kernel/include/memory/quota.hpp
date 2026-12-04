#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <utility>

#include "core/errors.hpp"

namespace kernel::memory {
class Quota {
 public:
  [[nodiscard]] static constexpr std::size_t root_limit_for(
      const std::size_t total_bytes) noexcept {
    return total_bytes / 4 * 3;
  }

  [[nodiscard]] static constexpr std::size_t tree_limit_for(
      const std::size_t total_bytes) noexcept {
    return total_bytes / 2;
  }

  // Requires: parent, if there is one, comes with a reference for this to keep.
  Quota(const std::size_t limit, Quota* const parent) noexcept : m_limit(limit), m_parent(parent) {}

  Quota(const Quota&) = delete;
  Quota& operator=(const Quota&) = delete;

  [[nodiscard]] static Quota* create(std::size_t limit, Quota* parent = nullptr) noexcept;
  static void initialize_root() noexcept;
  [[nodiscard]] static Quota* root() noexcept;
  [[nodiscard]] static Quota* create_tree() noexcept;

  // Requires: the caller has one.
  void retain() noexcept { m_refs.fetch_add(1, std::memory_order_relaxed); }
  void release() noexcept;

  [[nodiscard]] std::expected<void, Error> charge(std::size_t bytes) noexcept;

  // Requires: that much was charged and not given back yet.
  void uncharge(std::size_t bytes) noexcept;

  [[nodiscard]] std::size_t used() const noexcept { return m_used.load(std::memory_order_relaxed); }
  [[nodiscard]] std::size_t limit() const noexcept { return m_limit; }
  [[nodiscard]] Quota* parent() const noexcept { return m_parent; }

 private:
  [[nodiscard]] bool charge_here(std::size_t bytes) noexcept;
  void uncharge_here(std::size_t bytes) noexcept;

  const std::size_t m_limit;
  Quota* const m_parent;  // With a reference.
  std::atomic<std::size_t> m_used{0};
  std::atomic<std::uint32_t> m_refs{1};
};

class QuotaRef {
  Quota* m_quota{nullptr};

 public:
  constexpr QuotaRef() noexcept = default;

  [[nodiscard]] static QuotaRef adopt(Quota* quota) noexcept {
    QuotaRef ref;
    ref.m_quota = quota;
    return ref;
  }

  // Requires: the caller has one.
  [[nodiscard]] static QuotaRef share(Quota* quota) noexcept {
    if (quota != nullptr) {
      quota->retain();
    }

    return adopt(quota);
  }

  QuotaRef(QuotaRef&& other) noexcept : m_quota(std::exchange(other.m_quota, nullptr)) {}

  QuotaRef& operator=(QuotaRef&& other) noexcept {
    if (this != &other) {
      reset();
      m_quota = std::exchange(other.m_quota, nullptr);
    }

    return *this;
  }

  QuotaRef(const QuotaRef&) = delete;
  QuotaRef& operator=(const QuotaRef&) = delete;

  ~QuotaRef() noexcept { reset(); }

  void reset() noexcept {
    if (Quota* quota = std::exchange(m_quota, nullptr)) {
      quota->release();
    }
  }

  [[nodiscard]] Quota* get() const noexcept { return m_quota; }
};

class QuotaCharge {
 public:
  constexpr QuotaCharge() noexcept = default;

  [[nodiscard]] static std::expected<QuotaCharge, Error> take(Quota* quota,
                                                              std::size_t bytes) noexcept;

  QuotaCharge(QuotaCharge&& other) noexcept
      : m_quota(std::move(other.m_quota)),
        m_bytes(other.m_bytes.exchange(0, std::memory_order_relaxed)) {}

  QuotaCharge& operator=(QuotaCharge&& other) noexcept {
    if (this != &other) {
      reset();
      m_quota = std::move(other.m_quota);
      m_bytes.store(other.m_bytes.exchange(0, std::memory_order_relaxed),
                    std::memory_order_relaxed);
    }

    return *this;
  }

  QuotaCharge(const QuotaCharge&) = delete;
  QuotaCharge& operator=(const QuotaCharge&) = delete;

  ~QuotaCharge() noexcept { reset(); }

  [[nodiscard]] std::expected<void, Error> grow(std::size_t bytes) noexcept;
  void shrink(std::size_t bytes) noexcept;
  void reset() noexcept;

  [[nodiscard]] Quota* quota() const noexcept { return m_quota.get(); }
  [[nodiscard]] std::size_t bytes() const noexcept {
    return m_bytes.load(std::memory_order_relaxed);
  }

 private:
  QuotaRef m_quota;
  std::atomic<std::size_t> m_bytes{0};
};
}  // namespace kernel::memory
