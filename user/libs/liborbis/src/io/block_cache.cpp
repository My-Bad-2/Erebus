module erebus.orbis;

import std;
import :block_cache;

namespace orbis {
StridePrefetcher::Plan StridePrefetcher::observe(std::uint64_t stream_id,
                                                 std::uint64_t lba) noexcept {
  if (stream_id == 0) {
    return {};
  }

  ++m_tick;
  Stream* match = nullptr;
  Stream* victim = &m_streams[0];

  for (auto& s : m_streams) {
    if (s.stream_id == stream_id) {
      match = &s;
      break;
    }

    if (s.stream_id == 0 || s.last_tick < victim->last_tick) {
      victim = &s;
    }
  }

  if (match == nullptr) {
    *victim = Stream{
        .stream_id = stream_id,
        .last_lba = lba,
        .stride = 0,
        .last_tick = m_tick,
        .confidence = 0,
        .window = 1,
    };
    return {};
  }

  std::uint64_t prev_lba = match->last_lba;
  match->last_lba = lba;
  match->last_tick = m_tick;

  // Use unsigned deltas to avoid signed overflow on extreme LBAs.
  constexpr std::uint64_t MAX_STRIDE = 64;
  if (lba == prev_lba) {
    return {};
  }

  bool forward = lba > prev_lba;
  std::uint64_t mag = forward ? (lba - prev_lba) : (prev_lba - lba);
  if (mag > MAX_STRIDE) {
    match->stride = 0;
    match->confidence = 0;
    match->window = 1;
    return {};
  }

  std::int64_t delta = forward ? static_cast<std::int64_t>(mag) : -static_cast<std::int64_t>(mag);
  if (delta != match->stride) {
    match->stride = delta;
    match->confidence = 1;
    match->window = 1;
    return {};
  }

  if (match->confidence < 3) {
    ++match->confidence;
  }

  if (match->confidence < 2) {
    return {};
  }

  std::uint8_t count = match->window;
  if (match->window < MAX_WINDOW) {
    match->window = static_cast<std::uint8_t>(std::min<unsigned>(match->window * 2u, MAX_WINDOW));
  }

  return Plan{.stride = delta, .count = count};
}

void StridePrefetcher::reset() noexcept {
  m_streams = {};
  m_tick = 0;
}
}  // namespace orbis