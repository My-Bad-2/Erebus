module;

#include <macros/compiler.h>

export module erebus.entropy:fse;

import std;
import :bitstream;

export namespace KLIB_NAMESPACE::entropy::fse {
inline constexpr std::uint8_t MIN_TABLE_LOG = 5;
inline constexpr std::uint8_t MAX_TABLE_LOG = 12;
inline constexpr std::uint8_t MAX_SYMBOL = 255;

struct DecodeEntry {
  std::uint16_t baseline = 0;
  std::uint8_t symbol = 0;
  std::uint8_t num_bits = 0;
};

template <std::uint8_t MaxLog>
struct DecodeTable {
  static_assert(MaxLog <= MAX_TABLE_LOG, "FSE MaxLog exceeds protocol limit");
  static constexpr std::size_t MAX_SIZE = std::size_t{1} << MaxLog;

  std::array<DecodeEntry, MAX_SIZE> entries{};
  std::uint8_t accuracy_log = 0;
  bool valid = false;

  constexpr void set_rle(std::uint8_t sym) noexcept {
    accuracy_log = 0;
    entries[0] = DecodeEntry{0, sym, 0};
    valid = true;
  }

  [[nodiscard]] constexpr DecodeEntry step(std::uint32_t state) const noexcept {
    return entries[state];
  }

  [[nodiscard]] constexpr bool build(std::span<const std::int16_t> norm,
                                     std::uint8_t log) noexcept {
    if (log > MaxLog || norm.empty() || norm.size() > 256) {
      valid = false;
      return false;
    }

    std::uint32_t table_size = 1u << log;
    std::uint32_t table_mask = table_size - 1u;
    std::uint32_t step_val = (table_size >> 1) + (table_size >> 3) + 3u;

    std::array<std::uint16_t, 256> sym_next{};
    std::int32_t high_threshold = static_cast<std::int32_t>(table_size) - 1;
    std::uint32_t total = 0;

    for (std::size_t s = 0; s < norm.size(); ++s) {
      if (norm[s] == -1) {
        if (high_threshold < 0) {
          valid = false;
          return false;
        }

        entries[static_cast<std::size_t>(high_threshold--)].symbol = static_cast<std::uint8_t>(s);
        sym_next[s] = 1;
        total += 1;
      } else if (norm[s] > 0) {
        sym_next[s] = static_cast<std::uint16_t>(norm[s]);
        total += static_cast<std::uint32_t>(norm[s]);
      } else if (norm[s] < -1) {
        valid = false;
        return false;
      }
    }

    if (total != table_size || high_threshold < -1) {
      valid = false;
      return false;
    }

    std::uint32_t pos = 0;
    for (std::size_t s = 0; s < norm.size(); ++s) {
      if (norm[s] <= 0) {
        continue;
      }

      for (std::int16_t i = 0; i < norm[s]; ++i) {
        if (static_cast<std::int32_t>(pos) > high_threshold) {
          valid = false;
          return false;
        }

        entries[pos].symbol = static_cast<std::uint8_t>(s);
        do {
          pos = (pos + step_val) & table_mask;
        } while (static_cast<std::int32_t>(pos) > high_threshold);
      }
    }

    if (pos != 0) {
      valid = false;
      return false;
    }

    for (std::uint32_t u = 0; u < table_size; ++u) {
      std::uint8_t sym = entries[u].symbol;
      std::uint16_t next_state = sym_next[sym]++;
      std::uint8_t nb = static_cast<std::uint8_t>(
          log - static_cast<std::uint8_t>(
                    31u - std::countl_zero(static_cast<std::uint32_t>(next_state))));
      entries[u].num_bits = nb;
      entries[u].baseline =
          static_cast<std::uint16_t>((static_cast<std::uint32_t>(next_state) << nb) - table_size);
    }

    accuracy_log = log;
    valid = true;
    return true;
  }
};

template <std::uint8_t MaxLog, std::size_t MaxSyms>
struct EncodeTable {
  static_assert(MaxLog <= MAX_TABLE_LOG, "FSE MaxLog exceeds protocol limit");
  static_assert(MaxSyms >= 1 && MaxSyms <= 256, "FSE MaxSyms out of range");
  static constexpr std::size_t MAX_SIZE = std::size_t{1} << MaxLog;

  struct SymTransform {
    std::uint32_t delta_nb_bits = 0;
    std::int32_t delta_find_state = 0;
  };

  std::array<std::uint16_t, MAX_SIZE> state_table{};
  std::array<SymTransform, MaxSyms> sym_tt{};
  std::uint16_t table_size = 0;
  std::uint8_t accuracy_log = 0;
  bool valid = false;

  [[nodiscard]] constexpr bool build(std::span<const std::int16_t> norm,
                                     std::uint8_t log) noexcept {
    if (log > MaxLog || norm.empty() || norm.size() > MaxSyms) {
      valid = false;
      return false;
    }

    std::uint32_t tsize = 1u << log;
    std::uint32_t tmask = tsize - 1u;
    std::uint32_t step_val = (tsize >> 1) + (tsize >> 3) + 3u;
    std::array<std::uint8_t, MAX_SIZE> table_sym{};
    std::array<std::uint32_t, MaxSyms + 1> cumul{};

    cumul[0] = 0;
    std::int32_t high_threshold = static_cast<std::int32_t>(tsize) - 1;
    std::uint32_t sum = 0;
    for (std::size_t s = 0; s < norm.size(); ++s) {
      if (norm[s] == -1) {
        if (high_threshold < 0) {
          valid = false;
          return false;
        }

        cumul[s + 1] = cumul[s] + 1;
        table_sym[static_cast<std::size_t>(high_threshold--)] = static_cast<std::uint8_t>(s);
        sum += 1;
      } else if (norm[s] >= 0) {
        cumul[s + 1] = cumul[s] + static_cast<std::uint32_t>(norm[s]);
        sum += static_cast<std::uint32_t>(norm[s]);
      } else {
        valid = false;
        return false;
      }
    }

    if (sum != tsize) {
      valid = false;
      return false;
    }

    std::uint32_t pos = 0;
    for (std::size_t s = 0; s < norm.size(); ++s) {
      if (norm[s] <= 0) {
        continue;
      }

      for (std::int16_t i = 0; i < norm[s]; ++i) {
        if (static_cast<std::int32_t>(pos) > high_threshold) {
          valid = false;
          return false;
        }

        table_sym[pos] = static_cast<std::uint8_t>(s);
        do {
          pos = (pos + step_val) & tmask;
        } while (static_cast<std::int32_t>(pos) > high_threshold);
      }
    }

    if (pos != 0) {
      valid = false;
      return false;
    }

    for (std::uint32_t u = 0; u < tsize; ++u) {
      std::uint8_t s = table_sym[u];
      state_table[cumul[s]++] = static_cast<std::uint16_t>(tsize + u);
    }

    std::int32_t total = 0;
    for (std::size_t s = 0; s < norm.size(); ++s) {
      std::int16_t c = norm[s];
      if (c == 0) {
        sym_tt[s].delta_nb_bits = ((static_cast<std::uint32_t>(log) + 1u) << 16) - tsize;
        sym_tt[s].delta_find_state = 0;
      } else if (c == -1 || c == 1) {
        sym_tt[s].delta_nb_bits = (static_cast<std::uint32_t>(log) << 16) - tsize;
        sym_tt[s].delta_find_state = total - 1;
        total += 1;
      } else {
        std::uint32_t max_bits_out =
            log - (31u - std::countl_zero(static_cast<std::uint32_t>(c) - 1u));
        std::uint32_t min_state_plus = static_cast<std::uint32_t>(c) << max_bits_out;
        sym_tt[s].delta_nb_bits = (max_bits_out << 16) - min_state_plus;
        sym_tt[s].delta_find_state = total - c;
        total += c;
      }
    }

    table_size = static_cast<std::uint16_t>(tsize);
    accuracy_log = log;
    valid = true;
    return true;
  }

  [[nodiscard]] std::uint16_t init_state(std::uint8_t sym) const noexcept {
    const auto& tt = sym_tt[sym];
    std::uint32_t nb_bits_out = (tt.delta_nb_bits + (1u << 15)) >> 16;
    std::int32_t value = static_cast<std::int32_t>((nb_bits_out << 16) - tt.delta_nb_bits);
    return state_table[static_cast<std::size_t>((value >> nb_bits_out) + tt.delta_find_state)];
  }

  [[nodiscard]] bool encode_symbol(std::uint16_t& state, std::uint8_t sym,
                                   bitstream::ForwardBitWriter& bw) const noexcept {
    const auto& tt = sym_tt[sym];
    std::uint8_t nb_bits_out = static_cast<std::uint8_t>((state + tt.delta_nb_bits) >> 16);
    if (!bw.write_bits(state, nb_bits_out)) {
      return false;
    }

    state = state_table[static_cast<std::size_t>((state >> nb_bits_out) + tt.delta_find_state)];
    return true;
  }

  [[nodiscard]] bool flush_state(std::uint16_t state,
                                 bitstream::ForwardBitWriter& bw) const noexcept {
    return bw.write_bits(state - table_size, accuracy_log);
  }
};

[[nodiscard]] std::uint8_t optimal_table_log(std::size_t total, std::uint8_t max_sym,
                                             std::uint8_t max_log) noexcept;

[[nodiscard]] bool normalize_counts(std::span<const std::uint32_t> counts, std::size_t total,
                                    std::uint8_t max_sym, std::uint8_t table_log,
                                    std::span<std::int16_t> norm_out) noexcept;

[[nodiscard]] std::optional<std::size_t> write_ncount_header(std::span<const std::int16_t> norm,
                                                             std::uint8_t max_sym,
                                                             std::uint8_t table_log,
                                                             std::span<std::byte> dst) noexcept;

[[nodiscard]] std::optional<std::size_t> read_ncount_header_raw(
    std::span<const std::byte> src, std::uint8_t max_sym, std::uint8_t max_log,
    std::span<std::int16_t> norm_out, std::uint16_t& sym_count_out, std::uint8_t& log_out) noexcept;

template <std::uint8_t MaxLog>
[[nodiscard]] std::optional<std::size_t> read_ncount_header(std::span<const std::byte> src,
                                                            std::uint8_t max_sym,
                                                            DecodeTable<MaxLog>& out) noexcept {
  std::array<std::int16_t, 256> norm{};
  std::uint16_t sym_count = 0;
  std::uint8_t log = 0;
  auto used = read_ncount_header_raw(src, max_sym, MaxLog, norm, sym_count, log);
  if (!used) {
    return std::nullopt;
  }

  if (!out.build(std::span<const std::int16_t>(norm.data(), sym_count), log)) {
    return std::nullopt;
  }

  return used;
}

[[nodiscard]] std::optional<std::size_t> compress_1x(std::span<const std::byte> src,
                                                     std::span<std::byte> dst,
                                                     std::uint8_t max_log = 11) noexcept;

[[nodiscard]] std::optional<std::size_t> decompress_1x(std::span<const std::byte> src,
                                                       std::span<std::byte> dst,
                                                       std::uint8_t max_log = 11) noexcept;

// Interleaved 2-state RFC 8878 FSE codec (used standalone and for Huffman weight headers).
[[nodiscard]] std::optional<std::size_t> compress_2x(std::span<const std::byte> src,
                                                     std::span<std::byte> dst,
                                                     std::uint8_t max_log = 11,
                                                     std::uint8_t max_sym_hint = 255) noexcept;

[[nodiscard]] std::optional<std::size_t> decompress_2x(std::span<const std::byte> src,
                                                       std::span<std::byte> dst,
                                                       std::uint8_t max_log = 11,
                                                       std::uint8_t max_sym_limit = 255) noexcept;
}  // namespace KLIB_NAMESPACE::entropy::fse
