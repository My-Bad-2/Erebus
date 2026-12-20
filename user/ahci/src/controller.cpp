#include "ahci/controller.hpp"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <format/kformat.hpp>
#include <math/maths.hpp>
#include <time/chrono.hpp>
#include <utility>

#include "rt/log.hpp"
#include "sys/syscalls.hpp"

namespace user::ahci {
namespace {
using namespace ulib::literals;

constexpr std::size_t ABAR_MAX_WINDOW = 0x1100;  // generic regs + up to 32 ports
constexpr std::uint64_t POLL_SLEEP_NS = (1_ms).to_ns();
constexpr std::uint64_t CMD_TIMEOUT_NS = (5_s).to_ns();
constexpr std::uint64_t PORT_STOP_TIMEOUT_NS = (500_ms).to_ns();
constexpr std::uint64_t COMRESET_HOLD_NS = (2_ms).to_ns();
constexpr std::uint64_t COMRESET_LINK_TIMEOUT_NS = (500_ms).to_ns();
constexpr std::uint64_t SPINUP_TIMEOUT_NS = (100_ms).to_ns();
constexpr std::uint64_t IPM_TIMEOUT_NS = (50_ms).to_ns();

// Single-page per-port metadata layout (fits comfortably within 4 KiB).
constexpr std::size_t OFF_CLB = 0x000;   // 1024-byte aligned, 1024 B (32 * 32 B)
constexpr std::size_t OFF_FB = 0x400;    // 256-byte aligned, 256 B
constexpr std::size_t OFF_CTBA = 0x500;  // 128-byte aligned, 128 B CFIS/ACMD + 64 * 16 B PRDT
constexpr std::size_t OFF_PRDT = OFF_CTBA + 0x80;
static_assert(OFF_PRDT + 64 * sizeof(PrdtEntry) <= sys::PAGE_SIZE);

template <typename Pred>
[[nodiscard]] bool poll_until(std::uint64_t timeout_ns, Pred&& pred) noexcept {
  if (pred()) {
    return true;
  }

  const std::uint64_t start = sys::time::now();
  const std::uint64_t deadline = start + timeout_ns;
  std::uint64_t sleep_ns = (50_us).to_ns();

  while (true) {
    if (pred()) {
      return true;
    }

    if (sys::time::now() >= deadline) [[unlikely]] {
      return false;
    }

    (void)sys::time::sleep_for(sleep_ns);
    sleep_ns = std::min(sleep_ns * 2u, POLL_SLEEP_NS);
  }
}

[[nodiscard]] bool segments_fit_32bit(std::span<const sys::DmaSegment> segs) noexcept {
  for (const sys::DmaSegment& seg : segs) {
    if (seg.size_bytes == 0) {
      continue;
    }

    const std::uint64_t end = seg.phys_addr + seg.size_bytes - 1u;
    if ((end >> 32) != 0) {
      return false;
    }
  }

  return true;
}
}  // namespace

AhciController::AhciController(AhciController&& other) noexcept
    : m_dev(std::move(other.m_dev)),
      m_dma(std::move(other.m_dma)),
      m_abar(std::move(other.m_abar)),
      m_bounce_buf(std::move(other.m_bounce_buf)),
      m_irq(std::exchange(other.m_irq, sys::NULL_CAP)),
      m_irq_notif(std::exchange(other.m_irq_notif, sys::NULL_CAP)),
      m_irq_is_level(std::exchange(other.m_irq_is_level, false)),
      m_s64a(std::exchange(other.m_s64a, false)),
      m_sss(std::exchange(other.m_sss, false)),
      m_cmd_slots(std::exchange(other.m_cmd_slots, 1)),
      m_port_slot(other.m_port_slot),
      m_ports(std::move(other.m_ports)),
      m_port_infos(std::move(other.m_port_infos)) {
  other.m_port_slot.fill(-1);
}

AhciController& AhciController::operator=(AhciController&& other) noexcept {
  if (this != &other) {
    release();
    m_dev = std::move(other.m_dev);
    m_dma = std::move(other.m_dma);
    m_abar = std::move(other.m_abar);
    m_bounce_buf = std::move(other.m_bounce_buf);
    m_irq = std::exchange(other.m_irq, sys::NULL_CAP);
    m_irq_notif = std::exchange(other.m_irq_notif, sys::NULL_CAP);
    m_irq_is_level = std::exchange(other.m_irq_is_level, false);
    m_s64a = std::exchange(other.m_s64a, false);
    m_sss = std::exchange(other.m_sss, false);
    m_cmd_slots = std::exchange(other.m_cmd_slots, 1);
    m_port_slot = other.m_port_slot;
    other.m_port_slot.fill(-1);
    m_ports = std::move(other.m_ports);
    m_port_infos = std::move(other.m_port_infos);
  }

  return *this;
}

AhciController::~AhciController() noexcept { release(); }

void AhciController::release() noexcept {
  if (m_abar.valid()) {
    const HbaGhcReg ghc{read_hba_raw(hba_reg::GHC)};
    write_hba_raw(hba_reg::GHC, ghc.without_ie().raw());

    for (const ActivePort& p : m_ports) {
      quiesce_port(p.index);
    }

    write_hba_raw(hba_reg::IS, 0xFFFF'FFFFu);
  }

  if (!m_irq.is_null()) {
    (void)sys::dev::irq_unbind(m_irq);
    (void)sys::cap::remove(sys::NULL_CAP, m_irq);
    m_irq = sys::NULL_CAP;
  }

  if (!m_irq_notif.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, m_irq_notif);
    m_irq_notif = sys::NULL_CAP;
  }

  m_irq_is_level = false;
  m_port_infos.clear();
  m_ports.clear();
  m_port_slot.fill(-1);

  m_bounce_buf.release();
  m_abar.release();
  m_dma.release();
  (void)m_dev.release_irqs();
  (void)m_dev.enable_bus_master(false, false);
  m_dev.release();
}

AhciController::ActivePort* AhciController::find_port(std::uint32_t port_index) noexcept {
  if (port_index >= MAX_PORTS) [[unlikely]] {
    return nullptr;
  }

  const std::int8_t slot = m_port_slot[port_index];
  if (slot < 0 || static_cast<std::size_t>(slot) >= m_ports.size()) [[unlikely]] {
    return nullptr;
  }

  return &m_ports[static_cast<std::size_t>(slot)];
}

sys::Result<void> AhciController::bios_handoff() noexcept {
  const HbaCap2Reg cap2{read_hba_raw(hba_reg::CAP2)};
  if (!cap2.get_boh()) {
    return {};
  }

  const HbaBohcReg bohc{read_hba_raw(hba_reg::BOHC)};
  if (!bohc.get_bos()) {
    write_hba_raw(hba_reg::BOHC, bohc.with_oos().raw());
    return {};
  }

  write_hba_raw(hba_reg::BOHC, bohc.with_oos().raw());

  if (poll_until((25_ms).to_ns(), [this]() noexcept {
        return !HbaBohcReg{read_hba_raw(hba_reg::BOHC)}.get_bos();
      })) {
    return {};
  }

  const HbaBohcReg cur{read_hba_raw(hba_reg::BOHC)};
  if (cur.get_bb()) {
    if (poll_until((2_s).to_ns(), [this]() noexcept {
          return !HbaBohcReg{read_hba_raw(hba_reg::BOHC)}.get_bos();
        })) {
      return {};
    }
  }

  if (HbaBohcReg{read_hba_raw(hba_reg::BOHC)}.get_bos()) {
    rt::log::warn("BIOS handoff timed out (BOHC.BOS still set), proceeding");
  }

  return {};
}

sys::Result<void> AhciController::stop_port(std::uint32_t port) noexcept {
  // AHCI 1.3.1 §10.1.2: clear PxCMD.ST and wait for PxCMD.CR == 0 before clearing PxCMD.FRE.
  PortCmdReg cmd{read_port_raw(port, port_reg::CMD)};
  if (cmd.get_st() || cmd.get_cr()) {
    cmd.clear_st();
    write_port_raw(port, port_reg::CMD, cmd.raw());

    if (!poll_until(PORT_STOP_TIMEOUT_NS, [this, port]() noexcept {
          return !PortCmdReg{read_port_raw(port, port_reg::CMD)}.get_cr();
        })) [[unlikely]] {
      return std::unexpected(sys::Error::Timeout);
    }
  }

  cmd = PortCmdReg{read_port_raw(port, port_reg::CMD)};
  if (cmd.get_fre() || cmd.get_fr()) {
    cmd.clear_fre();
    write_port_raw(port, port_reg::CMD, cmd.raw());

    if (!poll_until(PORT_STOP_TIMEOUT_NS, [this, port]() noexcept {
          return !PortCmdReg{read_port_raw(port, port_reg::CMD)}.get_fr();
        })) [[unlikely]] {
      return std::unexpected(sys::Error::Timeout);
    }
  }

  return {};
}

sys::Result<void> AhciController::start_port(std::uint32_t port) noexcept {
  if (!poll_until(PORT_STOP_TIMEOUT_NS, [this, port]() noexcept {
        return !PortCmdReg{read_port_raw(port, port_reg::CMD)}.get_cr();
      })) [[unlikely]] {
    return std::unexpected(sys::Error::Timeout);
  }

  PortCmdReg cmd{read_port_raw(port, port_reg::CMD)};
  cmd.clear_atapi();
  cmd.clear_alpe();
  cmd.set_fre();
  write_port_raw(port, port_reg::CMD, cmd.raw());

  if (const auto ready = wait_port_ready(port); !ready) [[unlikely]] {
    return ready;
  }

  cmd = PortCmdReg{read_port_raw(port, port_reg::CMD)};
  cmd.set_st();
  write_port_raw(port, port_reg::CMD, cmd.raw());
  return {};
}

sys::Result<void> AhciController::wait_port_ready(std::uint32_t port) const noexcept {
  if (!poll_until(CMD_TIMEOUT_NS, [this, port]() noexcept {
        return !PortTfdReg{read_port_raw(port, port_reg::TFD)}.is_busy();
      })) [[unlikely]] {
    return std::unexpected(sys::Error::Timeout);
  }

  return {};
}

void AhciController::quiesce_port(std::uint32_t port) noexcept {
  write_port_raw(port, port_reg::IE, 0);
  (void)stop_port(port);
  write_port_raw(port, port_reg::SERR, 0xFFFF'FFFFu);
  write_port_raw(port, port_reg::IS, 0xFFFF'FFFFu);
}

sys::Result<void> AhciController::comreset_port(std::uint32_t port) noexcept {
  if (const auto stopped = stop_port(port); !stopped) [[unlikely]] {
    return stopped;
  }

  PortSctlReg sctl{read_port_raw(port, port_reg::SCTL)};
  sctl.set_det(SCTL_DET_COMRESET);
  write_port_raw(port, port_reg::SCTL, sctl.raw());

  (void)sys::time::sleep_for(COMRESET_HOLD_NS);

  sctl.set_det(SCTL_DET_NONE);
  write_port_raw(port, port_reg::SCTL, sctl.raw());

  if (!poll_until(COMRESET_LINK_TIMEOUT_NS, [this, port]() noexcept {
        return PortSstsReg{read_port_raw(port, port_reg::SSTS)}.get_det() == SSTS_DET_PRESENT_PHY;
      })) [[unlikely]] {
    return std::unexpected(sys::Error::Timeout);
  }

  write_port_raw(port, port_reg::SERR, 0xFFFF'FFFFu);
  return {};
}

void AhciController::recover_port(ActivePort& port, bool hard_reset) noexcept {
  const std::uint32_t p = port.index;
  write_port_raw(p, port_reg::IE, 0);
  (void)stop_port(p);

  write_port_raw(p, port_reg::SERR, 0xFFFF'FFFFu);
  write_port_raw(p, port_reg::IS, 0xFFFF'FFFFu);
  write_hba_raw(hba_reg::IS, std::uint32_t{1} << p);

  const PortTfdReg tfd{read_port_raw(p, port_reg::TFD)};
  if (hard_reset || tfd.is_busy()) {
    (void)comreset_port(p);
  }

  write_port_raw(p, port_reg::IS, 0xFFFF'FFFFu);
  write_port_raw(p, port_reg::IE, PortIsReg::DEFAULT_IE_MASK);
  (void)start_port(p);
}

sys::Result<void> AhciController::issue_slot0(ActivePort& port, const FisRegH2D& fis, bool is_write,
                                              std::span<const sys::DmaSegment> segs,
                                              std::size_t byte_len, bool use_irq) noexcept {
  if (const auto ready = wait_port_ready(port.index); !ready) [[unlikely]] {
    return ready;
  }

  if (!poll_until(CMD_TIMEOUT_NS, [this, p = port.index]() noexcept {
        return (read_port_raw(p, port_reg::CI) & 1u) == 0;
      })) [[unlikely]] {
    return std::unexpected(sys::Error::Timeout);
  }

  std::byte* base = port.meta_buf.virt();
  std::memcpy(base + OFF_CTBA, &fis, sizeof(fis));

  auto* prdt = reinterpret_cast<PrdtEntry*>(base + OFF_PRDT);
  const auto prdt_count = build_prdt(std::span{prdt, MAX_PRDT}, segs, byte_len, m_s64a);
  if (!prdt_count) [[unlikely]] {
    return std::unexpected(prdt_count.error());
  }

  auto* hdr = reinterpret_cast<CmdHeader*>(base + OFF_CLB);
  hdr[0].flags = static_cast<std::uint16_t>((sizeof(FisRegH2D) / 4u) |
                                            (is_write ? CMD_HDR_WRITE : std::uint16_t{0}));
  hdr[0].prdtl = *prdt_count;
  hdr[0].prdbc = 0;

  // Clear stale interrupt status before issuing slot 0.
  if (const std::uint32_t stale = read_port_raw(port.index, port_reg::IS); stale != 0) {
    write_port_raw(port.index, port_reg::IS, stale);
  }

  write_hba_raw(hba_reg::IS, std::uint32_t{1} << port.index);

  std::atomic_thread_fence(std::memory_order_release);
  write_port_raw(port.index, port_reg::CI, 1u);

  const std::uint64_t deadline = sys::time::now() + CMD_TIMEOUT_NS;
  std::uint64_t sleep_ns = (50_us).to_ns();
  std::uint32_t spin_iters = 0;
  constexpr std::uint32_t FAST_SPIN_ITERS = 64;

  while (true) {
    const std::uint32_t ci = read_port_raw(port.index, port_reg::CI);
    const PortIsReg pxis{read_port_raw(port.index, port_reg::IS)};
    const bool fatal = pxis.has_fatal_error();

    if ((ci & 1u) == 0 || fatal) {
      std::atomic_thread_fence(std::memory_order_acquire);

      const std::uint32_t final_is = pxis.raw() | read_port_raw(port.index, port_reg::IS);
      if (final_is != 0) {
        write_port_raw(port.index, port_reg::IS, final_is);
      }

      write_hba_raw(hba_reg::IS, std::uint32_t{1} << port.index);

      if (use_irq && m_irq_is_level) {
        (void)sys::dev::irq_ack(m_irq);
      }

      const PortTfdReg tfd{read_port_raw(port.index, port_reg::TFD)};
      if (fatal || tfd.get_err()) [[unlikely]] {
        recover_port(port, fatal);
        return std::unexpected(sys::Error::HardwareError);
      }

      return {};
    }

    if (spin_iters < FAST_SPIN_ITERS) {
      ++spin_iters;
      asm volatile("pause");
      continue;
    }

    std::uint64_t now = sys::time::now();
    if (now >= deadline) [[unlikely]] {
      break;
    }

    if (use_irq && !m_irq_notif.is_null()) {
      const auto waited = sys::ipc::wait(m_irq_notif, deadline - now);
      if (!waited) [[unlikely]] {
        if (waited.error() == sys::Error::Timeout) {
          break;
        }

        return std::unexpected(waited.error());
      }

      const std::uint32_t cur_ci = read_port_raw(port.index, port_reg::CI);
      const PortIsReg cur_is{read_port_raw(port.index, port_reg::IS)};
      if ((cur_ci & 1u) == 0 || cur_is.has_fatal_error()) {
        continue;
      }

      // Spurious/shared IRQ or non-fatal status while slot 0 is still active.
      const std::uint32_t clearable = cur_is.raw() & ~PortIsReg::FATAL_ERR_MASK;
      if (clearable != 0) {
        write_port_raw(port.index, port_reg::IS, clearable);
      }

      if ((read_hba_raw(hba_reg::IS) & (1u << port.index)) != 0 && !cur_is.has_fatal_error()) {
        write_hba_raw(hba_reg::IS, 1u << port.index);
      }

      if (m_irq_is_level) {
        (void)sys::dev::irq_ack(m_irq);
      }
    } else {
      (void)sys::time::sleep_for(sleep_ns);
      sleep_ns = std::min(sleep_ns * 2u, POLL_SLEEP_NS);
    }
  }

  write_port_raw(port.index, port_reg::IS, 0xFFFF'FFFFu);
  write_hba_raw(hba_reg::IS, std::uint32_t{1} << port.index);
  if (use_irq && m_irq_is_level) {
    (void)sys::dev::irq_ack(m_irq);
  }

  recover_port(port, true);
  return std::unexpected(sys::Error::Timeout);
}

sys::Result<void> AhciController::probe_port(std::uint32_t port,
                                             std::uint32_t& disk_counter) noexcept {
  PortSstsReg ssts{read_port_raw(port, port_reg::SSTS)};
  if (m_sss && ssts.get_det() == 0) {
    PortCmdReg cmd{read_port_raw(port, port_reg::CMD)};
    if (!cmd.get_sud()) {
      cmd.set_sud();
      cmd.set_pod();
      write_port_raw(port, port_reg::CMD, cmd.raw());

      (void)poll_until(SPINUP_TIMEOUT_NS, [this, port]() noexcept {
        return PortSstsReg{read_port_raw(port, port_reg::SSTS)}.get_det() == SSTS_DET_PRESENT_PHY;
      });

      ssts = PortSstsReg{read_port_raw(port, port_reg::SSTS)};
    }
  }

  if (ssts.get_det() != SSTS_DET_PRESENT_PHY) {
    return std::unexpected(sys::Error::NotFound);
  }

  if (ssts.get_ipm() != SSTS_IPM_ACTIVE) {
    PortCmdReg cmd{read_port_raw(port, port_reg::CMD)};
    cmd.set_icc(PXCMD_ICC_ACTIVE);
    write_port_raw(port, port_reg::CMD, cmd.raw());
    (void)poll_until(IPM_TIMEOUT_NS, [this, port]() noexcept {
      return PortSstsReg{read_port_raw(port, port_reg::SSTS)}.get_ipm() == SSTS_IPM_ACTIVE;
    });
    ssts = PortSstsReg{read_port_raw(port, port_reg::SSTS)};
  }

  if (ssts.get_ipm() != SSTS_IPM_ACTIVE) {
    return std::unexpected(sys::Error::NotFound);
  }

  const std::uint32_t sig = read_port_raw(port, port_reg::SIG);
  if (sig != SATA_SIG_ATA) {
    return std::unexpected(sys::Error::NotFound);
  }

  const auto stopped = stop_port(port);
  if (!stopped) [[unlikely]] {
    return stopped;
  }

  auto meta = m_dma.alloc(sys::PAGE_SIZE);
  if (!meta) [[unlikely]] {
    return std::unexpected(meta.error());
  }

  const std::uint64_t clb = meta->device_addr() + OFF_CLB;
  const std::uint64_t fb = meta->device_addr() + OFF_FB;
  const std::uint64_t ctba = meta->device_addr() + OFF_CTBA;
  if (!m_s64a && (((clb + 1023) >> 32) != 0 || ((fb + 255) >> 32) != 0 ||
                  ((ctba + OFF_PRDT - OFF_CTBA + MAX_PRDT * sizeof(PrdtEntry) - 1) >> 32) != 0))
      [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  auto* hdr = reinterpret_cast<CmdHeader*>(meta->virt() + OFF_CLB);
  hdr[0].ctba = static_cast<std::uint32_t>(ctba);
  hdr[0].ctbau = m_s64a ? static_cast<std::uint32_t>(ctba >> 32) : 0;

  write_port_raw(port, port_reg::CLB, static_cast<std::uint32_t>(clb));
  write_port_raw(port, port_reg::CLBU, m_s64a ? static_cast<std::uint32_t>(clb >> 32) : 0);
  write_port_raw(port, port_reg::FB, static_cast<std::uint32_t>(fb));
  write_port_raw(port, port_reg::FBU, m_s64a ? static_cast<std::uint32_t>(fb >> 32) : 0);

  write_port_raw(port, port_reg::SERR, 0xFFFFFFFF);
  write_port_raw(port, port_reg::IS, 0xFFFFFFFF);
  write_port_raw(port, port_reg::IE, 0);

  // Enable FRE before checking pxSIG so cold-spun-up ports can receive the initial D2H Register FIS
  // into PxFB and latch the device signature.
  PortCmdReg fre_cmd{read_port_raw(port, port_reg::CMD)};
  fre_cmd.clear_atapi();
  fre_cmd.clear_alpe();
  fre_cmd.set_fre();
  write_port_raw(port, port_reg::CMD, fre_cmd.raw());

  if (!wait_port_ready(port)) {
    if (!comreset_port(port)) [[unlikely]] {
      (void)stop_port(port);
      return std::unexpected(sys::Error::Timeout);
    }

    fre_cmd = PortCmdReg{read_port_raw(port, port_reg::CMD)};
    fre_cmd.clear_atapi();
    fre_cmd.clear_alpe();
    fre_cmd.set_fre();
    write_port_raw(port, port_reg::CMD, fre_cmd.raw());

    if (const auto ready = wait_port_ready(port); !ready) [[unlikely]] {
      (void)stop_port(port);
      return ready;
    }
  }

  const std::uint32_t sig2 = read_port_raw(port, port_reg::SIG);
  if (sig2 != SATA_SIG_ATA) {
    (void)stop_port(port);
    return std::unexpected(sys::Error::NotFound);
  }

  const auto started = start_port(port);
  if (!started) {
    if (started.error() != sys::Error::Timeout || !comreset_port(port)) [[unlikely]] {
      return started;
    }

    const auto restarted = start_port(port);
    if (!restarted) [[unlikely]] {
      return restarted;
    }
  }

  ActivePort active{
      .index = port,
      .meta_buf = std::move(*meta),
      .link_speed = ssts.get_spd(),
  };

  // IDENTIFY DEVICE (0xEC) into the first 512 B of m_bounce_buf (polled, before GHC.IE).
  std::memset(m_bounce_buf.virt(), 0, 512);
  const auto res =
      issue_slot0(active, FisRegH2D::identify(), false, m_bounce_buf.segments(), 512, false);
  if (!res) [[unlikely]] {
    write_port_raw(port, port_reg::IE, 0);
    (void)stop_port(port);
    return res;
  }

  std::array<std::uint16_t, 256> ident_words{};
  std::memcpy(ident_words.data(), m_bounce_buf.virt(), sizeof(ident_words));

  const auto ident = parse_identify(ident_words);
  if (!ident) [[unlikely]] {
    write_port_raw(port, port_reg::IE, 0);
    (void)stop_port(port);
    return std::unexpected(ident.error());
  }

  active.lba48 = ident->lba48;
  active.supports_flush = ident->supports_flush;
  active.supports_flush_ext = ident->supports_flush_ext;
  active.supports_trim = ident->supports_trim;
  active.max_dsm_blocks = ident->max_dsm_blocks;
  active.ncq_depth = ident->ncq_depth;

  rt::blk::DeviceFlags flags = rt::blk::DeviceFlags::None;
  if (ident->supports_flush || ident->supports_flush_ext) {
    flags = flags | rt::blk::DeviceFlags::SupportsFlush | rt::blk::DeviceFlags::SupportsFua;
  }

  if (ident->supports_trim) {
    flags = flags | rt::blk::DeviceFlags::SupportsDiscard;
  }

  active.dev_info = rt::blk::DeviceInfo{
      .block_size = ident->block_size,
      .block_count = ident->sector_count,
      .flags = flags,
  };

  char name_buf[rt::blk::MAX_NAME_LEN]{};
  const std::size_t len = ulib::kprint(name_buf, sizeof(name_buf) - 1, "sata{}", disk_counter);
  name_buf[len] = '\0';
  active.dev_info.set_name({name_buf, len});

  const PortInfo info{
      .port_index = port,
      .dev_info = active.dev_info,
      .model = ident->model,
      .link_speed = active.link_speed,
      .lba48 = active.lba48,
      .ncq_depth = active.ncq_depth,
  };

  if (!m_ports.push_back(std::move(active))) [[unlikely]] {
    write_port_raw(port, port_reg::IE, 0);
    (void)stop_port(port);
    return std::unexpected(sys::Error::OutOfMemory);
  }

  if (!m_port_infos.push_back(info)) [[unlikely]] {
    m_ports.pop_back();
    write_port_raw(port, port_reg::IE, 0);
    (void)stop_port(port);
    return std::unexpected(sys::Error::OutOfMemory);
  }

  ++disk_counter;
  m_port_slot[port] = static_cast<std::int8_t>(m_ports.size() - 1);
  write_port_raw(port, port_reg::IS, 0xFFFF'FFFFu);
  write_port_raw(port, port_reg::IE, PortIsReg::DEFAULT_IE_MASK);
  return {};
}

sys::Result<AhciController> AhciController::create(rt::pci::DeviceHandle dev,
                                                   const rt::pci::DeviceInfo& pci_info,
                                                   std::uint32_t& disk_counter) noexcept {
  if (pci_info.bars[5].present == 0 || pci_info.bars[5].is_io != 0 || pci_info.bars[5].size < 0x180)
      [[unlikely]] {
    return std::unexpected(sys::Error::NotFound);
  }

  // Enable Memory Space first; defer Bus Master until IOMMU domain attachment completes.
  if (const auto mm = dev.enable_bus_master(false, true); !mm) [[unlikely]] {
    return std::unexpected(mm.error());
  }

  AhciController out{};
  out.m_dev = std::move(dev);

  const std::uint64_t map_len = std::min<std::uint64_t>(pci_info.bars[5].size, ABAR_MAX_WINDOW);
  auto abar = dma::MmioWindow::map_bar(out.m_dev, 5, 0, map_len);
  if (!abar) [[unlikely]] {
    return std::unexpected(abar.error());
  }

  out.m_abar = std::move(*abar);
  if (!out.m_abar.in_bounds(hba_reg::BOHC, sizeof(std::uint32_t))) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  // BIOS/OS handoff and enable AHCI mode with global IRQ masked.
  (void)out.bios_handoff();

  const HbaGhcReg ghc{out.read_hba_raw(hba_reg::GHC)};
  out.write_hba_raw(hba_reg::GHC, ghc.with_ae().without_ie().raw());

  const HbaCapReg cap{out.read_hba_raw(hba_reg::CAP)};
  const std::uint32_t pi = out.read_hba_raw(hba_reg::PI);
  out.m_s64a = cap.get_s64a();
  out.m_sss = cap.get_sss();
  out.m_cmd_slots = cap.cmd_slots();

  // Quiesce all implemented ports before enabling Bus Mastering or attaching IOMMU.
  for (std::uint32_t p = 0; p < MAX_PORTS; ++p) {
    if ((pi & (std::uint32_t{1} << p)) == 0) {
      continue;
    }

    if (!out.m_abar.in_bounds(port_off(p, port_reg::MIN_MAPPED_END), sizeof(std::uint32_t))) {
      break;
    }

    out.quiesce_port(p);
  }
  out.write_hba_raw(hba_reg::IS, 0xFFFF'FFFFu);

  // Allocate DMA pool (up to 32 ports * 4 KiB + 256 KiB bounce buffer + headroom).
  auto dma_ctx = dma::DmaContext::create(out.m_dev, DMA_POOL_QUOTA);
  if (!dma_ctx) [[unlikely]] {
    return std::unexpected(dma_ctx.error());
  }
  out.m_dma = std::move(*dma_ctx);

  auto bounce = out.m_dma.alloc(BOUNCE_BYTES);
  if (!bounce) [[unlikely]] {
    return std::unexpected(bounce.error());
  }

  if (!out.m_s64a && !segments_fit_32bit(bounce->segments())) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }
  out.m_bounce_buf = std::move(*bounce);

  // Enable PCI Bus Mastering only after ports are idle and IOMMU domain is active.
  if (const auto bm = out.m_dev.enable_bus_master(true, true); !bm) [[unlikely]] {
    return std::unexpected(bm.error());
  }

  // Probe implemented SATA ports (polled IDENTIFY before enabling global IRQ).
  for (std::uint32_t p = 0; p < MAX_PORTS; ++p) {
    if ((pi & (std::uint32_t{1} << p)) == 0) {
      continue;
    }

    if (!out.m_abar.in_bounds(port_off(p, port_reg::MIN_MAPPED_END), sizeof(std::uint32_t))) {
      break;
    }

    (void)out.probe_port(p, disk_counter);
  }

  if (out.m_ports.empty()) {
    return std::unexpected(sys::Error::NotFound);
  }

  // Configure IRQ (MSI-X -> MSI -> INTx fallback) and enable GHC.IE.
  if (pci_info.msix_vectors > 0) {
    if (const auto irq = out.m_dev.alloc_msix(0, 0)) {
      out.m_irq = *irq;
    }
  }

  if (out.m_irq.is_null() && pci_info.msi_vectors > 0) {
    if (const auto irq = out.m_dev.alloc_msi(0, 1)) {
      out.m_irq = *irq;
    }
  }

  if (out.m_irq.is_null()) {
    if (const auto intx = out.m_dev.enable_intx(0)) {
      out.m_irq = intx->irq_handler;
      out.m_irq_is_level = (intx->info.level_triggered != 0);
    }
  }

  if (!out.m_irq.is_null()) {
    const auto notif = sys::cap::create_notification();
    if (!notif) [[unlikely]] {
      return std::unexpected(notif.error());
    }
    out.m_irq_notif = *notif;

    const auto bound = sys::dev::irq_bind(out.m_irq, out.m_irq_notif, 1);
    if (!bound) [[unlikely]] {
      return std::unexpected(bound.error());
    }

    for (const ActivePort& p : out.m_ports) {
      out.write_port_raw(p.index, port_reg::IS, 0xFFFF'FFFFu);
    }
    out.write_hba_raw(hba_reg::IS, 0xFFFF'FFFFu);

    const HbaGhcReg cur_ghc{out.read_hba_raw(hba_reg::GHC)};
    out.write_hba_raw(hba_reg::GHC, cur_ghc.with_ie().raw());
  }

  return out;
}

sys::Result<std::uint32_t> AhciController::execute_io(std::uint32_t port_index,
                                                      const blk_server::IoRequest& req) noexcept {
  ActivePort* port = find_port(port_index);
  if (port == nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::NotFound);
  }

  const bool use_irq = !m_irq.is_null();

  if (req.op == rt::blk::IoOp::Flush) {
    if (!port->supports_flush && !port->supports_flush_ext) {
      return 0;
    }

    return issue_slot0(*port, FisRegH2D::flush(port->supports_flush_ext), false, {}, 0, use_irq)
        .transform([] { return std::uint32_t{0}; });
  }

  const std::uint64_t total_blocks = port->dev_info.block_count;
  if (req.op == rt::blk::IoOp::Discard) {
    if (!port->supports_trim) {
      return std::unexpected(sys::Error::NotImplemented);
    }

    if (req.block_count == 0) {
      return 0;
    }

    if (req.lba > total_blocks || req.block_count > total_blocks - req.lba) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfBounds);
    }

    const std::span<std::byte> bounce_span{m_bounce_buf.virt(), BOUNCE_BYTES};
    std::uint32_t done_blocks = 0;
    while (done_blocks < req.block_count) {
      const TrimFillResult filled = fill_dsm_trim_ranges(
          req.lba + done_blocks, req.block_count - done_blocks, bounce_span, port->max_dsm_blocks);
      if (filled.blocks_packed == 0) [[unlikely]] {
        return std::unexpected(sys::Error::InvalidState);
      }

      const std::size_t payload_bytes =
          static_cast<std::size_t>(filled.range_blocks_512b) * DSM_SECTOR_BYTES;
      const auto res = issue_slot0(*port, FisRegH2D::dsm_trim(filled.range_blocks_512b), true,
                                   m_bounce_buf.segments(), payload_bytes, use_irq);
      if (!res) [[unlikely]] {
        return std::unexpected(res.error());
      }

      done_blocks += filled.blocks_packed;
    }

    return req.block_count;
  }

  if (req.op != rt::blk::IoOp::Read && req.op != rt::blk::IoOp::Write) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  if (req.block_count == 0) {
    return 0;
  }

  if (req.lba > total_blocks || req.block_count > total_blocks - req.lba) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const std::uint64_t lba_cap = port->lba48 ? LBA48_MAX_LBA : LBA28_MAX_LBA;
  if (req.lba >= lba_cap || req.block_count > lba_cap - req.lba) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const std::uint32_t block_size = port->dev_info.block_size;
  const auto total_bytes = ulib::maths::checked_mul<std::size_t>(req.block_count, block_size);
  if (!total_bytes || *total_bytes > req.data.size()) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  const std::uint32_t ata_max_blocks = port->lba48 ? LBA48_MAX_SECTORS : LBA28_MAX_SECTORS;
  const std::uint32_t max_blocks_per_cmd = std::min<std::uint32_t>(
      static_cast<std::uint32_t>(BOUNCE_BYTES / block_size), ata_max_blocks);
  if (max_blocks_per_cmd == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  const bool is_write = (req.op == rt::blk::IoOp::Write);
  const bool fua = is_write && rt::blk::has_flag(req.flags, rt::blk::IoFlags::Fua);
  if (fua && !port->supports_flush && !port->supports_flush_ext) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  std::uint32_t done_blocks = 0;
  while (done_blocks < req.block_count) {
    const std::uint32_t chunk_blocks = std::min(max_blocks_per_cmd, req.block_count - done_blocks);
    const std::size_t chunk_bytes = static_cast<std::size_t>(chunk_blocks) * block_size;
    const std::size_t byte_off = static_cast<std::size_t>(done_blocks) * block_size;
    const std::uint64_t lba = req.lba + done_blocks;

    if (is_write) {
      std::memcpy(m_bounce_buf.virt(), req.data.data() + byte_off, chunk_bytes);
    }

    const FisRegH2D fis =
        FisRegH2D::dma_rw(is_write, lba, static_cast<std::uint16_t>(chunk_blocks), port->lba48);
    const auto res =
        issue_slot0(*port, fis, is_write, m_bounce_buf.segments(), chunk_bytes, use_irq);
    if (!res) [[unlikely]] {
      return std::unexpected(res.error());
    }

    if (!is_write) {
      std::memcpy(req.data.data() + byte_off, m_bounce_buf.virt(), chunk_bytes);
    }

    done_blocks += chunk_blocks;
  }

  if (fua) {
    auto flushed =
        issue_slot0(*port, FisRegH2D::flush(port->supports_flush_ext), false, {}, 0, use_irq);
    if (!flushed) [[unlikely]] {
      return std::unexpected(flushed.error());
    }
  }

  return req.block_count;
}
}  // namespace user::ahci
