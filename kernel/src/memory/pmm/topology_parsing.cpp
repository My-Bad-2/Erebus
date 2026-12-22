module;

#include <uacpi/acpi.h>

module erebus.kernel;

import std;
import :base;
import :hal_core;
import :hal_cpu_io;
import :hal_drivers;
import :hal_patch_irq;
import :heap_rcu;
import :pagemap_detail;
import :percpu;
import :pmm;
import :sched_core;
import :sched_sync;
import :thread;
import :vm;
import :vma;

namespace kernel::memory::pmm {
namespace {
template <typename T>
[[nodiscard]] T load_unaligned(const std::uint8_t* src) noexcept {
  T value;
  std::memcpy(&value, src, sizeof(T));
  return value;
}

[[nodiscard]] bool is_latency(std::uint8_t data_type) noexcept {
  return data_type == ACPI_HMAT_LOCALITY_DATA_TYPE_ACCESS_LATENCY ||
         data_type == ACPI_HMAT_LOCALITY_DATA_TYPE_READ_LATENCY ||
         data_type == ACPI_HMAT_LOCALITY_DATA_TYPE_WRITE_LATENCY;
}

[[nodiscard]] bool is_bandwidth(std::uint8_t data_type) noexcept {
  return data_type == ACPI_HMAT_LOCALITY_DATA_TYPE_ACCESS_BANDWIDTH ||
         data_type == ACPI_HMAT_LOCALITY_DATA_TYPE_READ_BANDWIDTH ||
         data_type == ACPI_HMAT_LOCALITY_DATA_TYPE_WRITE_BANDWIDTH;
}

[[nodiscard]] const acpi_srat_memory_affinity* enabled_srat_memory(
    const acpi_entry_hdr* hdr) noexcept {
  if (hdr->type != ACPI_SRAT_ENTRY_TYPE_MEMORY_AFFINITY) {
    return nullptr;
  }

  const auto* mem = drivers::acpi::entry_as<acpi_srat_memory_affinity>(hdr);
  if (!mem || !(mem->flags & ACPI_SRAT_MEMORY_ENABLED)) {
    return nullptr;
  }

  auto end = klib::maths::checked_add(mem->address, mem->length);
  if (!end) [[unlikely]] {
    return nullptr;
  }

  return mem;
}
}  // namespace

void TopologyParser::parse_srat(EarlyAllocFn alloc) noexcept {
  using namespace drivers::acpi;
  auto srat_res = Table::find<"SRAT">();
  if (!srat_res.has_value()) {
    return;
  }

  Table srat = std::move(*srat_res);
  auto payload_res = srat.payload<acpi_srat>();
  if (!payload_res.has_value()) {
    return;
  }

  for (const acpi_entry_hdr* hdr : *payload_res) {
    if (enabled_srat_memory(hdr)) {
      m_domain_count++;
    }
  }

  if (m_domain_count == 0) {
    return;
  }

  // Collect the proximity domains, then sort and dedupe them: the index of a domain in the
  // resulting array is its dense node ID. The array is kept for SLIT/HMAT lookups.
  auto* acpi_domains =
      alloc(sizeof(std::uint32_t) * m_domain_count, alignof(std::uint32_t)).as<std::uint32_t>();

  std::size_t map_idx = 0;
  for (const acpi_entry_hdr* hdr : *payload_res) {
    if (const auto* mem = enabled_srat_memory(hdr)) {
      acpi_domains[map_idx++] = mem->proximity_domain;
    }
  }

  auto domain_span = std::span{acpi_domains, m_domain_count};
  std::ranges::sort(domain_span);
  auto unique_tail = std::ranges::unique(domain_span);

  m_active_nodes =
      static_cast<std::uint32_t>(std::distance(domain_span.begin(), unique_tail.begin()));

  // The per-node tables are quadratic in the node count. A count past the limit is firmware
  // nonsense, and pretending to be one node is the safe way out of it.
  if (m_active_nodes > hw::smp::MAX_NUMA_NODES) [[unlikely]] {
    utils::logger::warn("SRAT lists {} memory domains (limit {}), ignoring NUMA\n", m_active_nodes,
                        hw::smp::MAX_NUMA_NODES);
    m_active_nodes = 0;
    m_domain_count = 0;
    return;
  }

  m_acpi_to_internal_map = acpi_domains;

  m_domains =
      alloc(sizeof(MemoryDomain) * m_domain_count, alignof(MemoryDomain)).as<MemoryDomain>();

  std::size_t domain_idx = 0;
  for (const acpi_entry_hdr* hdr : *payload_res) {
    if (const auto* mem = enabled_srat_memory(hdr)) {
      m_domains[domain_idx++] = {PhysicalAddress{mem->address},
                                 PhysicalAddress{mem->address + mem->length},
                                 get_internal_node_id(mem->proximity_domain)};
    }
  }
}

void TopologyParser::parse_slit(EarlyAllocFn alloc) noexcept {
  using namespace drivers::acpi;
  auto slit_res = Table::find<"SLIT">();
  if (!slit_res.has_value()) {
    return;
  }

  Table slit = std::move(*slit_res);
  auto slit_ptr_res = slit.as<acpi_slit>();
  if (!slit_ptr_res.has_value()) {
    return;
  }

  const auto* slit_ptr = *slit_ptr_res;
  // SLIT is indexed by raw ACPI proximity domain, so its size is unrelated to m_active_nodes.
  std::uint64_t count = slit_ptr->num_localities;

  auto expected_matrix_size = klib::maths::checked_mul(count, count);
  if (!expected_matrix_size) {
    utils::logger::warn("SLIT dimensions overflow. Ignoring SLIT.\n");
    return;
  }

  std::size_t payload_len = slit_ptr->hdr.length - sizeof(acpi_slit);
  if (payload_len < expected_matrix_size) {
    utils::logger::warn("SLIT payload length mismatch. Ignoring SLIT.\n");
    return;
  }

  m_latencies =
      alloc(m_active_nodes * m_active_nodes * sizeof(std::uint32_t), alignof(std::uint32_t))
          .as<std::uint32_t>();

  // Defaults in case SLIT does not cover every pair.
  for (std::uint32_t src = 0; src < m_active_nodes; ++src) {
    for (std::uint32_t tgt = 0; tgt < m_active_nodes; ++tgt) {
      m_latencies[src * m_active_nodes + tgt] = (src == tgt) ? 10 : 20;
    }
  }

  const auto* raw_matrix = reinterpret_cast<const std::uint8_t*>(slit_ptr) + sizeof(acpi_slit);

  for (std::uint32_t src_acpi = 0; src_acpi < count; ++src_acpi) {
    std::uint32_t src_internal = get_internal_node_id(src_acpi);
    if (src_internal == INVALID_NODE) {
      continue;
    }

    for (std::uint32_t tgt_acpi = 0; tgt_acpi < count; ++tgt_acpi) {
      std::uint32_t tgt_internal = get_internal_node_id(tgt_acpi);
      if (tgt_internal == INVALID_NODE) {
        continue;
      }

      std::uint8_t raw_dist = raw_matrix[src_acpi * count + tgt_acpi];
      if (raw_dist == 0xFF) {
        m_latencies[src_internal * m_active_nodes + tgt_internal] =
            std::numeric_limits<std::uint32_t>::max();
      } else if (raw_dist >= 10) {
        // ACPI SLIT distance is normalized to local = 10 (~80 ns baseline here -> 8 ns per unit).
        m_latencies[src_internal * m_active_nodes + tgt_internal] =
            static_cast<std::uint32_t>(raw_dist) * 8u;
      }
    }
  }
}

void TopologyParser::process_hmat_locality(const void* slb) const noexcept {
  const auto* loc = static_cast<const acpi_hmat_locality*>(slb);
  if ((loc->flags & ACPI_HMAT_LOCALITY_MEM_HIERARCHY_MASK) !=
      ACPI_HMAT_LOCALITY_MEM_HIERARCHY_MEMORY) {
    return;
  }

  const auto* base = static_cast<const std::uint8_t*>(slb);

  std::uint64_t num_init = loc->num_initiator_proximity_domains;
  std::uint64_t num_tgt = loc->num_target_proximity_domains;

  // Layout after the fixed header: u32 initiators[num_init], u32 targets[num_tgt],
  // u16 matrix[num_init][num_tgt]. Refuse structures whose arrays do not fit in their length.
  struct HmatOffsets {
    std::uint64_t initiators;
    std::uint64_t targets;
    std::uint64_t matrix;
  };

  auto offsets = [&]() -> std::optional<HmatOffsets> {
    using klib::maths::checked_add;
    using klib::maths::checked_mul;

    constexpr std::uint64_t initiators_off = sizeof(acpi_hmat_locality);

    auto initiators_bytes = checked_mul(std::uint64_t{num_init}, sizeof(std::uint32_t));
    if (!initiators_bytes) return std::nullopt;

    auto targets_off = checked_add(initiators_off, *initiators_bytes);
    if (!targets_off) return std::nullopt;

    auto targets_bytes = checked_mul(std::uint64_t{num_tgt}, sizeof(std::uint32_t));
    if (!targets_bytes) return std::nullopt;

    auto matrix_off = checked_add(*targets_off, *targets_bytes);
    if (!matrix_off) return std::nullopt;

    auto cells = checked_mul(std::uint64_t{num_init}, std::uint64_t{num_tgt});
    if (!cells) return std::nullopt;

    auto matrix_bytes = checked_mul(*cells, sizeof(std::uint16_t));
    if (!matrix_bytes) return std::nullopt;

    auto needed = checked_add(*matrix_off, *matrix_bytes);
    if (!needed || *needed > loc->hdr.length) return std::nullopt;

    return HmatOffsets{initiators_off, *targets_off, *matrix_off};
  }();

  if (!offsets) {
    utils::logger::warn("HMAT locality structure is truncated. Ignoring it.\n");
    return;
  }

  const auto [initiators_off, targets_off, matrix_off] = *offsets;

  bool latency = is_latency(loc->data_type);
  bool bandwidth = is_bandwidth(loc->data_type);
  if (!latency && !bandwidth) {
    return;
  }

  auto initiator = [&](std::uint64_t i) {
    return load_unaligned<std::uint32_t>(base + initiators_off + i * sizeof(std::uint32_t));
  };
  const auto target = [&](std::uint64_t t) {
    return load_unaligned<std::uint32_t>(base + targets_off + t * sizeof(std::uint32_t));
  };

  auto entry = [&](std::uint64_t i, std::uint64_t t) {
    return load_unaligned<std::uint16_t>(base + matrix_off +
                                         (i * num_tgt + t) * sizeof(std::uint16_t));
  };

  for (std::uint64_t t = 0; t < num_tgt; ++t) {
    std::uint32_t target_domain = target(t);
    std::uint32_t target_internal = get_internal_node_id(target_domain);
    if (target_internal == INVALID_NODE) {
      continue;
    }

    // Only the node's view of its own memory is interesting for tiering.
    for (std::uint64_t i = 0; i < num_init; ++i) {
      if (initiator(i) != target_domain) {
        continue;
      }

      std::uint64_t raw_val = entry(i, t);
      if (raw_val == 0 || raw_val == 0xFFFF) {
        continue;
      }

      std::uint64_t scaled_val = klib::maths::checked_mul(raw_val, loc->entry_base_unit)
                                     .value_or(std::numeric_limits<std::uint64_t>::max());
      NodeMetrics& metrics = m_node_metrics[target_internal];

      if (latency) {
        // Latencies are reported in picoseconds.
        std::uint64_t ns64 = scaled_val / 1000u;
        std::uint32_t lat_ns = ns64 > std::numeric_limits<std::uint32_t>::max()
                                   ? std::numeric_limits<std::uint32_t>::max()
                                   : std::max(1u, static_cast<std::uint32_t>(ns64));
        metrics.base_latency_ns = lat_ns;

        if (lat_ns < 60) {
          metrics.tier = MemoryTier::HBM;
        } else if (lat_ns < 150) {
          metrics.tier = MemoryTier::DDR;
        } else {
          metrics.tier = MemoryTier::CXL_LOCAL;
        }
      } else {
        // Bandwidths are reported in MB/s.
        metrics.bandwidth_mbps = scaled_val > std::numeric_limits<std::uint32_t>::max()
                                     ? std::numeric_limits<std::uint32_t>::max()
                                     : static_cast<std::uint32_t>(scaled_val);
      }
    }
  }
}

void TopologyParser::parse_hmat() const noexcept {
  using namespace drivers::acpi;
  auto hmat_res = Table::find<"HMAT">();
  if (!hmat_res.has_value()) {
    return;
  }

  Table hmat = std::move(*hmat_res);
  auto tbl_res = hmat.as<acpi_hmat>();
  if (!tbl_res.has_value()) {
    return;
  }

  const auto* hmat_ptr = *tbl_res;
  auto current = reinterpret_cast<const std::uint8_t*>(hmat_ptr->entries);
  auto end = reinterpret_cast<const std::uint8_t*>(hmat_ptr) + hmat_ptr->hdr.length;

  while (current <= end && static_cast<std::size_t>(end - current) >= sizeof(acpi_hmat_entry_hdr)) {
    const auto* hdr = reinterpret_cast<const acpi_hmat_entry_hdr*>(current);
    if (hdr->length < sizeof(acpi_hmat_entry_hdr) ||
        hdr->length > static_cast<std::size_t>(end - current)) [[unlikely]] {
      break;
    }

    if (hdr->type == ACPI_HMAT_ENTRY_TYPE_LOCALITY && hdr->length >= sizeof(acpi_hmat_locality)) {
      process_hmat_locality(hdr);
    }

    current += hdr->length;
  }
}

std::uint32_t TopologyParser::estimate_max_nodes() noexcept {
  using namespace drivers::acpi;
  auto srat_res = Table::find<"SRAT">();
  if (!srat_res.has_value()) {
    return 1u;
  }

  Table srat = std::move(*srat_res);
  auto payload_res = srat.payload<acpi_srat>();
  if (!payload_res.has_value()) {
    return 1u;
  }

  std::uint32_t count = 0;
  for (const acpi_entry_hdr* hdr : *payload_res) {
    if (enabled_srat_memory(hdr)) {
      ++count;
    }
  }

  return count == 0 ? 1u : std::min(count, hw::smp::MAX_NUMA_NODES);
}

void TopologyParser::parse(EarlyAllocFn alloc) noexcept {
  parse_srat(alloc);

  // No usable SRAT: treat the machine as a single node.
  if (m_active_nodes == 0) {
    m_active_nodes = 1;
    m_acpi_to_internal_map =
        alloc(sizeof(std::uint32_t), alignof(std::uint32_t)).as<std::uint32_t>();
    m_acpi_to_internal_map[0] = 0;
  }

  m_node_metrics =
      alloc(sizeof(NodeMetrics) * m_active_nodes, alignof(NodeMetrics)).as<NodeMetrics>();
  for (std::uint32_t i = 0; i < m_active_nodes; ++i) {
    m_node_metrics[i] = NodeMetrics{};
  }

  parse_slit(alloc);
  parse_hmat();

  if (m_domains && m_domain_count > 0) {
    std::span domains_span{m_domains, m_domain_count};

    std::ranges::sort(domains_span,
                      [](const MemoryDomain& a, const MemoryDomain& b) { return a.base < b.base; });

    for (std::size_t i = 0; i + 1 < m_domain_count; ++i) {
      if (domains_span[i].end > domains_span[i + 1].base) {
        utils::logger::fatal("Firmware Bug: Overlapping ACPI SRAT memory domains detected!\n");
      }
    }
  }
}
}  // namespace kernel::memory::pmm
