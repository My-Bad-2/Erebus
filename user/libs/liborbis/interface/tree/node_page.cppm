export module erebus.orbis:tree_node_page;

import std;
export import :concepts;
export import :format;

export namespace orbis::tree_page {
inline constexpr std::uint8_t MAX_DEPTH = 16;

[[nodiscard]] NodeHeader load_header(std::span<const std::byte> page) noexcept;

void store_header(std::span<std::byte> page, const NodeHeader& hdr) noexcept;

[[nodiscard]] LeafSlot load_leaf_slot(std::span<const std::byte> page, std::uint16_t idx) noexcept;

void store_leaf_slot(std::span<std::byte> page, std::uint16_t idx, const LeafSlot& slot) noexcept;

[[nodiscard]] InternalSlot load_internal_slot(std::span<const std::byte> page,
                                              std::uint16_t idx) noexcept;

void store_internal_slot(std::span<std::byte> page, std::uint16_t idx,
                         const InternalSlot& slot) noexcept;

// Validates checksum before parsing header, then checks header invariants, slot bounds, and order.
[[nodiscard]] Result<NodeHeader> validate_node_page(const TreePtr& ptr,
                                                    std::span<const std::byte> node_span,
                                                    std::optional<std::uint8_t> expected_level,
                                                    bool allow_multi_device) noexcept;

[[nodiscard]] std::uint16_t leaf_lower_bound(std::span<const std::byte> page, std::uint16_t count,
                                             const Key& key) noexcept;

[[nodiscard]] std::uint16_t internal_find_child(std::span<const std::byte> page,
                                                std::uint16_t count, const Key& key) noexcept;

void init_empty_node(std::span<std::byte> page, std::uint16_t level) noexcept;

[[nodiscard]] bool append_leaf_entry(std::span<std::byte> page, NodeHeader& hdr, const Key& k,
                                     std::span<const std::byte> v) noexcept;

[[nodiscard]] bool rebuild_leaf(std::span<const std::byte> src, std::span<std::byte> dst,
                                const Key& target_key,
                                std::optional<std::span<const std::byte>> new_val,
                                bool& changed) noexcept;
}  // namespace orbis::tree_page