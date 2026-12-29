module erebus.svc.nvme;

import erebus.base;
import erebus.format;
import erebus.libc;
import erebus.sys;
import std;

namespace user::nvme {
namespace {
using namespace ulib::literals;

constexpr std::size_t BAR0_REG_WINDOW = 0x2000;  // 0x0000..0x0FFF regs + 0x1000..0x1FFF doorbells
constexpr std::uint64_t POLL_SLEEP_NS = (1_ms).to_ns();
constexpr std::uint64_t SHUTDOWN_TIMEOUT_NS = (2_s).to_ns();

template <typename Pred>
[[nodiscard]] bool poll_until(std::uint64_t timeout_ns, Pred&& pred) noexcept {
  if (pred()) {
    return true;
  }

  std::uint64_t deadline = sys::time::now() + timeout_ns;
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
}  // namespace

NvmeController::NvmeController(NvmeController&& other) noexcept
    : m_dev(std::move(other.m_dev)),
      m_dma(std::move(other.m_dma)),
      m_regs(std::move(other.m_regs)),
      m_admin(std::move(other.m_admin)),
      m_io(std::move(other.m_io)),
      m_prp_buf(std::move(other.m_prp_buf)),
      m_zc_prp_buf(std::move(other.m_zc_prp_buf)),
      m_bounce_buf(std::move(other.m_bounce_buf)),
      m_bounce_prp1(std::exchange(other.m_bounce_prp1, 0)),
      m_bounce_prp2_direct(std::exchange(other.m_bounce_prp2_direct, 0)),
      m_max_transfer_bytes(std::exchange(other.m_max_transfer_bytes, BOUNCE_BYTES)),
      m_zc_max_transfer_bytes(std::exchange(other.m_zc_max_transfer_bytes, ZC_MAX_BYTES)),
      m_irq(std::exchange(other.m_irq, sys::NULL_CAP)),
      m_irq_notif(std::exchange(other.m_irq_notif, sys::NULL_CAP)),
      m_io_iv(std::exchange(other.m_io_iv, 0)),
      m_irq_is_level(std::exchange(other.m_irq_is_level, false)),
      m_irq_is_msix(std::exchange(other.m_irq_is_msix, false)),
      m_doorbell_stride(std::exchange(other.m_doorbell_stride, 0)),
      m_timeout_ns(std::exchange(other.m_timeout_ns, 5'000'000'000)),
      m_supports_flush(std::exchange(other.m_supports_flush, false)),
      m_supports_dsm(std::exchange(other.m_supports_dsm, false)),
      m_supports_fdp(std::exchange(other.m_supports_fdp, false)),
      m_version(std::exchange(other.m_version, VsReg{})),
      m_model(other.m_model),
      m_namespaces(std::move(other.m_namespaces)) {
  other.m_model.fill('\0');
}

NvmeController& NvmeController::operator=(NvmeController&& other) noexcept {
  if (this != &other) {
    release();
    m_dev = std::move(other.m_dev);
    m_dma = std::move(other.m_dma);
    m_regs = std::move(other.m_regs);
    m_admin = std::move(other.m_admin);
    m_io = std::move(other.m_io);
    m_prp_buf = std::move(other.m_prp_buf);
    m_bounce_buf = std::move(other.m_bounce_buf);
    m_bounce_prp1 = std::exchange(other.m_bounce_prp1, 0);
    m_bounce_prp2_direct = std::exchange(other.m_bounce_prp2_direct, 0);
    m_max_transfer_bytes = std::exchange(other.m_max_transfer_bytes, BOUNCE_BYTES);
    m_irq = std::exchange(other.m_irq, sys::NULL_CAP);
    m_irq_notif = std::exchange(other.m_irq_notif, sys::NULL_CAP);
    m_io_iv = std::exchange(other.m_io_iv, 0);
    m_irq_is_level = std::exchange(other.m_irq_is_level, false);
    m_irq_is_msix = std::exchange(other.m_irq_is_msix, false);
    m_doorbell_stride = std::exchange(other.m_doorbell_stride, 0);
    m_timeout_ns = std::exchange(other.m_timeout_ns, 5'000'000'000);
    m_supports_flush = std::exchange(other.m_supports_flush, false);
    m_supports_dsm = std::exchange(other.m_supports_dsm, false);
    m_supports_fdp = std::exchange(other.m_supports_fdp, false);
    m_version = std::exchange(other.m_version, VsReg{});
    m_model = other.m_model;
    other.m_model.fill('\0');
    m_namespaces = std::move(other.m_namespaces);
    m_zc_prp_buf = std::move(other.m_zc_prp_buf);
    m_zc_max_transfer_bytes = std::exchange(other.m_zc_max_transfer_bytes, ZC_MAX_BYTES);
  }

  return *this;
}

NvmeController::~NvmeController() noexcept { release(); }

void NvmeController::release() noexcept {
  if (m_regs.valid()) {
    CstsReg csts{read32(reg::CSTS)};
    if (csts.get_rdy() && !csts.get_cfs()) {
      CcReg cc{read32(reg::CC)};
      write32(reg::CC, cc.with_shn(CC_SHN_NORMAL).raw());
      (void)poll_until(SHUTDOWN_TIMEOUT_NS, [this]() noexcept {
        return CstsReg{read32(reg::CSTS)}.get_shst() == CSTS_SHST_COMPLETE;
      });
    }

    write32(reg::CC, 0);
    (void)wait_ready(false);

    if (!m_irq_is_msix) {
      write32(reg::INTMS, 0xFFFF'FFFFu);
    }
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

  m_io_iv = 0;
  m_irq_is_level = false;
  m_irq_is_msix = false;
  m_bounce_prp1 = 0;
  m_bounce_prp2_direct = 0;
  m_zc_max_transfer_bytes = ZC_MAX_BYTES;
  m_max_transfer_bytes = BOUNCE_BYTES;
  m_supports_flush = false;
  m_supports_dsm = false;
  m_supports_fdp = false;
  m_version = VsReg{};
  m_model.fill('\0');
  m_namespaces.clear();

  m_bounce_buf.release();
  m_prp_buf.release();
  m_zc_prp_buf.release();
  m_io.sq_buf.release();
  m_io.cq_buf.release();
  m_admin.sq_buf.release();
  m_admin.cq_buf.release();
  m_regs.release();
  m_dma.release();
  (void)m_dev.release_irqs();
  (void)m_dev.enable_bus_master(false, false);
  m_dev.release();
}

const NamespaceInfo* NvmeController::find_namespace(std::uint32_t nsid) const noexcept {
  for (const NamespaceInfo& ns : m_namespaces) {
    if (ns.nsid == nsid) {
      return &ns;
    }
  }

  return nullptr;
}

sys::Result<void> NvmeController::wait_ready(bool expected_ready) const noexcept {
  bool fatal = false;
  bool ok = poll_until(m_timeout_ns, [this, expected_ready, &fatal]() noexcept {
    CstsReg csts{read32(reg::CSTS)};
    if (expected_ready && csts.get_cfs()) {
      fatal = true;
      return true;
    }

    return csts.get_rdy() == expected_ready;
  });

  if (fatal) [[unlikely]] {
    return std::unexpected(sys::Error::HardwareError);
  }

  if (!ok) [[unlikely]] {
    return std::unexpected(sys::Error::Timeout);
  }

  return {};
}

sys::Result<std::uint32_t> NvmeController::submit_sync(QueuePair& qp, SqEntry& cmd,
                                                       bool use_irq) noexcept {
  std::uint16_t cid = qp.next_cid++;
  if (qp.next_cid == 0) {
    qp.next_cid = 1;
  }

  cmd.cid = cid;

  auto* sq = reinterpret_cast<SqEntry*>(qp.sq_buf.virt());
  sq[qp.sq_tail] = cmd;
  qp.sq_tail = static_cast<std::uint16_t>((qp.sq_tail + 1u) % qp.depth);

  std::atomic_thread_fence(std::memory_order_release);
  write32(sq_doorbell_off(qp.qid), qp.sq_tail);

  auto* cq = reinterpret_cast<volatile CqEntry*>(qp.cq_buf.virt());
  std::uint64_t deadline = sys::time::now() + m_timeout_ns;
  std::uint64_t sleep_ns = (50_us).to_ns();
  std::uint32_t spin_iters = 0;
  constexpr std::uint32_t FAST_SPIN_ITERS = 64;

  while (true) {
    std::uint16_t raw_status = cq[qp.cq_head].status;
    if ((raw_status & 1u) == qp.phase) {
      std::atomic_thread_fence(std::memory_order_acquire);

      std::uint32_t result = cq[qp.cq_head].result;
      std::uint16_t cqe_cid = cq[qp.cq_head].cid;
      std::uint16_t status_field = static_cast<std::uint16_t>(raw_status >> 1);

      qp.cq_head = static_cast<std::uint16_t>(qp.cq_head + 1u);
      if (qp.cq_head == qp.depth) {
        qp.cq_head = 0;
        qp.phase ^= 1u;
      }

      write32(cq_doorbell_off(qp.qid), qp.cq_head);
      if (use_irq && m_irq_is_level) {
        (void)sys::dev::irq_ack(m_irq);
      }

      if (cqe_cid != cid) [[unlikely]] {
        return std::unexpected(sys::Error::InvalidState);
      }

      if (status_field != 0) [[unlikely]] {
        return std::unexpected(sys::Error::HardwareError);
      }

      return result;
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
      auto waited = sys::ipc::wait(m_irq_notif, deadline - now);
      if (!waited) [[unlikely]] {
        if (waited.error() == sys::Error::Timeout) {
          break;
        }

        return std::unexpected(waited.error());
      }

      // If spurious/shared wakeup happened while still waiting, ack level-triggered INTx.
      if ((cq[qp.cq_head].status & 1u) != qp.phase && m_irq_is_level) {
        (void)sys::dev::irq_ack(m_irq);
      }
    } else {
      (void)sys::time::sleep_for(sleep_ns);
      sleep_ns = std::min(sleep_ns * 2u, POLL_SLEEP_NS);
    }
  }

  if (use_irq && m_irq_is_level) {
    (void)sys::dev::irq_ack(m_irq);
  }

  if (CstsReg{read32(reg::CSTS)}.get_cfs()) {
    return std::unexpected(sys::Error::HardwareError);
  }

  return std::unexpected(sys::Error::Timeout);
}

void NvmeController::set_bounce_prps(SqEntry& cmd, std::size_t byte_len) const noexcept {
  cmd.prp1 = m_bounce_prp1;
  if (byte_len <= sys::PAGE_SIZE) {
    cmd.prp2 = 0;
  } else if (byte_len <= 2u * sys::PAGE_SIZE) {
    cmd.prp2 = m_bounce_prp2_direct;
  } else {
    cmd.prp2 = m_prp_buf.device_addr();
  }
}

sys::Result<void> NvmeController::probe_namespaces(std::uint32_t ctrl_index,
                                                   std::uint8_t mpsmin) noexcept {
  // Identify Controller (CNS = 0x01) into first 4 KiB of m_bounce_buf.
  std::memset(m_bounce_buf.virt(), 0, sys::PAGE_SIZE);
  SqEntry id_ctrl = SqEntry::identify_controller(m_bounce_prp1);
  if (auto res = submit_sync(m_admin, id_ctrl, false); !res) [[unlikely]] {
    return std::unexpected(res.error());
  }

  std::span<const std::byte, 4096> ctrl_raw{m_bounce_buf.virt(), sys::PAGE_SIZE};
  IdentifyControllerInfo ctrl_info = parse_identify_controller(ctrl_raw, mpsmin);
  m_supports_flush = ctrl_info.supports_flush;
  m_supports_dsm = ctrl_info.supports_dsm;
  m_supports_fdp = ctrl_info.supports_fdp;
  m_model = ctrl_info.model;
  m_max_transfer_bytes = ctrl_info.max_transfer_bytes != 0
                             ? std::min(BOUNCE_BYTES, ctrl_info.max_transfer_bytes)
                             : BOUNCE_BYTES;
  m_zc_max_transfer_bytes = ctrl_info.max_transfer_bytes != 0
                                ? std::min(ZC_MAX_BYTES, ctrl_info.max_transfer_bytes)
                                : ZC_MAX_BYTES;

  auto probe_one_namespace = [&](std::uint32_t nsid) noexcept -> sys::Result<void> {
    std::memset(m_bounce_buf.virt(), 0, sys::PAGE_SIZE);
    SqEntry id_ns = SqEntry::identify_namespace(nsid, m_bounce_prp1);
    if (!submit_sync(m_admin, id_ns, false)) {
      return {};
    }

    std::span<const std::byte, 4096> ns_raw{m_bounce_buf.virt(), sys::PAGE_SIZE};
    auto ns_info = parse_identify_namespace(ns_raw);
    if (!ns_info || ns_info->block_size > m_max_transfer_bytes) {
      return {};
    }

    rt::blk::DeviceFlags flags = rt::blk::DeviceFlags::None;
    if (m_supports_flush) flags = flags | rt::blk::DeviceFlags::SupportsFlush;
    if (m_supports_dsm) flags = flags | rt::blk::DeviceFlags::SupportsDiscard;
    if (m_supports_fdp) flags = flags | rt::blk::DeviceFlags::SupportsFdp;
    flags = flags | rt::blk::DeviceFlags::SupportsFua;

    rt::blk::DeviceInfo info{
        .block_size = ns_info->block_size,
        .block_count = ns_info->nsze,
        .flags = flags,
    };

    char name_buf[rt::blk::MAX_NAME_LEN]{};
    std::size_t len = ulib::kprint(name_buf, sizeof(name_buf) - 1, "nvme{}n{}", ctrl_index, nsid);
    name_buf[len] = '\0';
    info.set_name({name_buf, len});

    NamespaceInfo namespace_info{
        .nsid = nsid,
        .dev_info = info,
        .model = m_model,
        .version = m_version,
        .max_transfer_bytes = m_max_transfer_bytes,
    };
    if (!m_namespaces.push_back(namespace_info)) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfMemory);
    }

    return {};
  };

  // Active Namespace ID List (CNS = 0x02), paginated via starting NSID cursor.
  ulib::Vector<std::uint32_t> nsids{};
  std::uint32_t cursor = 0;
  bool used_list = false;
  while (true) {
    std::memset(m_bounce_buf.virt(), 0, sys::PAGE_SIZE);
    SqEntry ns_list = SqEntry::identify_active_ns_list(m_bounce_prp1, cursor);
    if (!submit_sync(m_admin, ns_list, false)) {
      break;
    }

    used_list = true;
    const auto* ids = reinterpret_cast<const std::uint32_t*>(m_bounce_buf.virt());
    std::size_t page_count = 0;
    std::uint32_t last_nsid = cursor;
    bool monotonic = true;
    for (std::size_t i = 0; i < 1024; ++i) {
      if (ids[i] == 0) {
        break;
      }

      if (ids[i] <= last_nsid) {
        monotonic = false;
        break;
      }

      last_nsid = ids[i];
      if (!nsids.push_back(ids[i])) [[unlikely]] {
        return std::unexpected(sys::Error::OutOfMemory);
      }

      ++page_count;
    }

    if (!monotonic || page_count < 1024 || last_nsid >= 0xFFFF'FFFEu) {
      break;
    }

    cursor = last_nsid;
  }

  if (used_list) {
    for (std::uint32_t nsid : nsids) {
      if (auto r = probe_one_namespace(nsid); !r) [[unlikely]] {
        return r;
      }
    }
  } else {
    for (std::uint32_t nsid = 1; nsid <= ctrl_info.nn; ++nsid) {
      if (auto r = probe_one_namespace(nsid); !r) [[unlikely]] {
        return r;
      }
    }
  }

  if (m_namespaces.empty()) {
    return std::unexpected(sys::Error::NotFound);
  }

  return {};
}

sys::Result<void> NvmeController::execute_zero_copy(std::uint32_t nsid, std::uint64_t start_lba,
                                                    std::uint32_t block_count,
                                                    std::uint32_t block_size, bool is_write,
                                                    bool fua, bool use_irq,
                                                    const blk_server::IoRequest& req) noexcept {
  std::uint32_t max_blocks_per_cmd =
      std::min(static_cast<std::uint32_t>(m_zc_max_transfer_bytes / block_size), MAX_NLB_PER_CMD);
  if (max_blocks_per_cmd == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  // Up to 1 page in PRP1 + MAX_PRP_PAGES (512) entries in the PRP2 list = 513 pages max.
  std::array<std::uint64_t, MAX_PRP_PAGES + 1> page_addrs{};
  auto* prp_list = reinterpret_cast<std::uint64_t*>(m_zc_prp_buf.virt());

  std::uint32_t done_blocks = 0;
  while (done_blocks < block_count) {
    std::uint32_t chunk_blocks = std::min(max_blocks_per_cmd, block_count - done_blocks);
    std::size_t chunk_bytes = static_cast<std::size_t>(chunk_blocks) * block_size;
    std::size_t byte_off = static_cast<std::size_t>(done_blocks) * block_size;
    std::size_t cur_vmo_off = req.vmo_offset + byte_off;
    std::size_t first_page = cur_vmo_off / sys::PAGE_SIZE;
    std::size_t page_off = cur_vmo_off % sys::PAGE_SIZE;
    std::size_t num_pages = ulib::maths::div_round_up(page_off + chunk_bytes, sys::PAGE_SIZE);

    if (num_pages == 0 || num_pages > page_addrs.size()) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfBounds);
    }

    auto mapping = m_dma.map_external(req.vmo, first_page, num_pages, /*device_writable=*/!is_write,
                                      std::span{page_addrs.data(), num_pages},
                                      req.data.subspan(byte_off, chunk_bytes), page_off);
    if (!mapping) {
      // Only safe to fall back to bounce if no chunks have been committed yet.
      if (done_blocks == 0) {
        return std::unexpected(mapping.error());
      }

      // Avoid returning AccessDenied after partial commit or execute_io would replay from block 0.
      sys::Error err =
          mapping.error() == sys::Error::AccessDenied ? sys::Error::HardwareError : mapping.error();
      return std::unexpected(err);
    }

    std::uint64_t prp1 = page_addrs[0] + page_off;
    std::uint64_t prp2 = 0;
    if (num_pages == 2) {
      prp2 = page_addrs[1];
    } else if (num_pages > 2) {
      for (std::size_t i = 1; i < num_pages; ++i) {
        prp_list[i - 1] = page_addrs[i];
      }

      std::atomic_thread_fence(std::memory_order_release);
      prp2 = m_zc_prp_buf.device_addr();
    }

    bool use_fdp =
        is_write && m_supports_fdp && rt::blk::has_flag(req.flags, rt::blk::IoFlags::PlacementHint);
    SqEntry cmd = SqEntry::rw(is_write, nsid, start_lba + done_blocks, chunk_blocks, prp1, prp2,
                              fua, use_fdp, req.placement_handle);
    auto res = submit_sync(m_io, cmd, use_irq);
    if (!res) [[unlikely]] {
      return std::unexpected(res.error());
    }

    done_blocks += chunk_blocks;
  }

  return {};
}

sys::Result<NvmeController> NvmeController::create(rt::pci::DeviceHandle dev,
                                                   const rt::pci::DeviceInfo& pci_info,
                                                   std::uint32_t ctrl_index) noexcept {
  if (pci_info.bars[0].present == 0 || pci_info.bars[0].is_io != 0 ||
      pci_info.bars[0].size < 0x1010) [[unlikely]] {
    return std::unexpected(sys::Error::NotFound);
  }

  // Enable Memory Space first; defer Bus Master until IOMMU domain attachment completes.
  if (auto mm = dev.enable_bus_master(false, true); !mm) [[unlikely]] {
    return std::unexpected(mm.error());
  }

  NvmeController out{};
  out.m_dev = std::move(dev);

  // Map only [0, min(0x2000, bar0.size)) so we never overlap BAR0 MSI-X Table/PBA.
  std::uint64_t map_len = std::min(pci_info.bars[0].size, BAR0_REG_WINDOW);
  auto regs = dma::MmioWindow::map_bar(out.m_dev, 0, 0, map_len);
  if (!regs) [[unlikely]] {
    return std::unexpected(regs.error());
  }

  out.m_regs = std::move(*regs);
  if (!out.m_regs.in_bounds(reg::ACQ, sizeof(std::uint64_t))) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  CapReg cap{out.read64(reg::CAP)};
  out.m_version = VsReg{out.read32(reg::VS)};

  if (!cap.get_css_nvm() || cap.get_mpsmin() != 0 || cap.max_queue_entries() < 2) [[unlikely]] {
    return std::unexpected(sys::Error::NotImplemented);
  }

  out.m_doorbell_stride = cap.doorbell_stride();
  out.m_timeout_ns = cap.timeout_ns();

  if (!out.m_regs.in_bounds(out.cq_doorbell_off(1), sizeof(std::uint32_t))) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  // Disable controller and wait for CSTS.RDY == 0.
  out.write32(reg::CC, 0);
  if (auto rdy0 = out.wait_ready(false); !rdy0) [[unlikely]] {
    return std::unexpected(rdy0.error());
  }

  // Allocate DMA pool and attach IOMMU domain before enabling PCI Bus Mastering.
  auto dma_ctx = dma::DmaContext::create(out.m_dev);
  if (!dma_ctx) [[unlikely]] {
    return std::unexpected(dma_ctx.error());
  }

  out.m_dma = std::move(*dma_ctx);

  if (auto bm = out.m_dev.enable_bus_master(true, true); !bm) [[unlikely]] {
    return std::unexpected(bm.error());
  }

  std::uint32_t max_entries = cap.max_queue_entries();
  out.m_admin.qid = 0;
  out.m_admin.depth =
      static_cast<std::uint16_t>(std::min<std::uint32_t>(ADMIN_Q_DEPTH, max_entries));
  out.m_io.qid = 1;
  out.m_io.depth = static_cast<std::uint16_t>(std::min<std::uint32_t>(IO_Q_DEPTH, max_entries));

  auto asq = out.m_dma.alloc(sys::PAGE_SIZE);
  auto acq = out.m_dma.alloc(sys::PAGE_SIZE);
  auto iosq = out.m_dma.alloc(sys::PAGE_SIZE);
  auto iocq = out.m_dma.alloc(sys::PAGE_SIZE);
  auto prp = out.m_dma.alloc(sys::PAGE_SIZE);
  auto zc_prp = out.m_dma.alloc(sys::PAGE_SIZE);
  auto bounce = out.m_dma.alloc(BOUNCE_BYTES);
  if (!asq || !acq || !iosq || !iocq || !prp || !zc_prp || !bounce) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfMemory);
  }

  out.m_admin.sq_buf = std::move(*asq);
  out.m_admin.cq_buf = std::move(*acq);
  out.m_io.sq_buf = std::move(*iosq);
  out.m_io.cq_buf = std::move(*iocq);
  out.m_prp_buf = std::move(*prp);
  out.m_zc_prp_buf = std::move(*zc_prp);
  out.m_bounce_buf = std::move(*bounce);

  // Precompute PRP1, direct PRP2, and the static PRP2 list for the fixed bounce buffer once.
  std::array<std::uint64_t, BOUNCE_PAGES> bounce_pages{};
  auto populated =
      populate_prp_pages(bounce_pages, out.m_bounce_buf.segments(), BOUNCE_PAGES, sys::PAGE_SIZE);
  if (!populated) [[unlikely]] {
    return std::unexpected(populated.error());
  }

  out.m_bounce_prp1 = bounce_pages[0];
  out.m_bounce_prp2_direct = bounce_pages[1];
  auto* prp_list = reinterpret_cast<std::uint64_t*>(out.m_prp_buf.virt());
  for (std::size_t i = 1; i < BOUNCE_PAGES; ++i) {
    prp_list[i - 1] = bounce_pages[i];
  }

  // Configure Admin Queue and enable controller.
  AqaReg aqa{0};
  aqa.set_asqs(static_cast<std::uint16_t>(out.m_admin.depth - 1u));
  aqa.set_acqs(static_cast<std::uint16_t>(out.m_admin.depth - 1u));
  out.write32(reg::AQA, aqa.raw());
  out.write64(reg::ASQ, out.m_admin.sq_buf.device_addr());
  out.write64(reg::ACQ, out.m_admin.cq_buf.device_addr());

  CcReg cc{0};
  cc.set_en(true);
  cc.set_css(0);
  cc.set_mps(0);     // 4 KiB
  cc.set_ams(0);     // Round Robin
  cc.set_iosqes(6);  // 2^6 = 64 B
  cc.set_iocqes(4);  // 2^4 = 16 B
  out.write32(reg::CC, cc.raw());

  auto rdy1 = out.wait_ready(true);
  if (!rdy1) [[unlikely]] {
    return std::unexpected(rdy1.error());
  }

  // Configure IRQ for I/O queue (MSI-X -> MSI -> INTx fallback).
  if (pci_info.msix_vectors >= 2) {
    if (auto irq = out.m_dev.alloc_msix(1, 0)) {
      out.m_irq = *irq;
      out.m_io_iv = 1;
      out.m_irq_is_msix = true;
    }
  }

  if (out.m_irq.is_null() && pci_info.msix_vectors >= 1) {
    if (auto irq = out.m_dev.alloc_msix(0, 0)) {
      out.m_irq = *irq;
      out.m_io_iv = 0;
      out.m_irq_is_msix = true;
    }
  }

  if (out.m_irq.is_null() && pci_info.msi_vectors > 0) {
    if (auto irq = out.m_dev.alloc_msi(0, 1)) {
      out.m_irq = *irq;
      out.m_io_iv = 0;
    }
  }

  if (out.m_irq.is_null()) {
    if (auto intx = out.m_dev.enable_intx(0)) {
      out.m_irq = intx->irq_handler;
      out.m_io_iv = 0;
      out.m_irq_is_level = (intx->info.level_triggered != 0);
    }
  }

  if (!out.m_irq.is_null()) {
    auto notif = sys::cap::create_notification();
    if (!notif) [[unlikely]] {
      return std::unexpected(notif.error());
    }

    out.m_irq_notif = *notif;
    auto bound = sys::dev::irq_bind(out.m_irq, out.m_irq_notif, 1);
    if (!bound) [[unlikely]] {
      return std::unexpected(bound.error());
    }
  }

  if (!out.m_irq_is_msix) {
    if (!out.m_irq.is_null()) {
      out.write32(reg::INTMC, 0xFFFF'FFFFu);
    } else {
      out.write32(reg::INTMS, 0xFFFF'FFFFu);
    }
  }

  // Request 1 I/O SQ + 1 I/O CQ and create QID 1.
  SqEntry set_q = SqEntry::set_num_queues(1, 1);
  auto res = out.submit_sync(out.m_admin, set_q, false);
  if (!res) [[unlikely]] {
    return std::unexpected(res.error());
  }

  bool ien = !out.m_irq.is_null();
  SqEntry create_cq = SqEntry::create_io_cq(out.m_io.qid, out.m_io.depth,
                                            out.m_io.cq_buf.device_addr(), out.m_io_iv, ien);
  res = out.submit_sync(out.m_admin, create_cq, false);
  if (!res) [[unlikely]] {
    return std::unexpected(res.error());
  }

  SqEntry create_sq = SqEntry::create_io_sq(out.m_io.qid, out.m_io.depth,
                                            out.m_io.sq_buf.device_addr(), out.m_io.qid);
  res = out.submit_sync(out.m_admin, create_sq, false);
  if (!res) [[unlikely]] {
    return std::unexpected(res.error());
  }

  auto probed = out.probe_namespaces(ctrl_index, cap.get_mpsmin());
  if (!probed) [[unlikely]] {
    return std::unexpected(probed.error());
  }

  // Drain any pending notification from Admin CQ vector 0 before I/O begins.
  if (!out.m_irq_notif.is_null()) {
    (void)sys::ipc::poll(out.m_irq_notif);
    if (out.m_irq_is_level) {
      (void)sys::dev::irq_ack(out.m_irq);
    }
  }

  return out;
}

sys::Result<std::uint32_t> NvmeController::execute_io(std::uint32_t nsid,
                                                      const blk_server::IoRequest& req) noexcept {
  const NamespaceInfo* ns = find_namespace(nsid);
  if (ns == nullptr) [[unlikely]] {
    return std::unexpected(sys::Error::NotFound);
  }

  bool use_irq = !m_irq.is_null();

  if (req.op == rt::blk::IoOp::Flush) {
    if (!m_supports_flush) {
      return 0;
    }

    SqEntry cmd = SqEntry::flush(nsid);
    return submit_sync(m_io, cmd, use_irq).transform([](std::uint32_t) { return 0; });
  }

  std::uint64_t total_blocks = ns->dev_info.block_count;
  if (req.op == rt::blk::IoOp::Discard) {
    if (!m_supports_dsm) {
      return std::unexpected(sys::Error::NotImplemented);
    }

    if (req.block_count == 0) {
      return 0;
    }

    if (req.lba > total_blocks || req.block_count > total_blocks - req.lba) [[unlikely]] {
      return std::unexpected(sys::Error::OutOfBounds);
    }

    DsmRange range{
        .context_attrs = 0,
        .nlb = req.block_count,
        .slba = req.lba,
    };
    std::memcpy(m_bounce_buf.virt(), &range, sizeof(range));

    SqEntry cmd = SqEntry::dsm_deallocate(nsid, m_bounce_prp1, 1);
    return submit_sync(m_io, cmd, use_irq).transform([count = req.block_count](std::uint32_t) {
      return count;
    });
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

  std::uint32_t block_size = ns->dev_info.block_size;
  auto total_bytes = ulib::maths::checked_mul<std::size_t>(req.block_count, block_size);
  if (!total_bytes || *total_bytes > req.data.size()) [[unlikely]] {
    return std::unexpected(sys::Error::OutOfBounds);
  }

  auto max_blocks_per_cmd =
      std::min(static_cast<std::uint32_t>(m_max_transfer_bytes / block_size), MAX_NLB_PER_CMD);
  if (max_blocks_per_cmd == 0) [[unlikely]] {
    return std::unexpected(sys::Error::InvalidArgument);
  }

  bool is_write = (req.op == rt::blk::IoOp::Write);
  bool fua = is_write && rt::blk::has_flag(req.flags, rt::blk::IoFlags::Fua);
  std::uint32_t done_blocks = 0;
  if (!req.vmo.is_null() && (req.vmo_offset & 3u) == 0) {
    auto zc =
        execute_zero_copy(nsid, req.lba, req.block_count, block_size, is_write, fua, use_irq, req);
    if (zc) {
      return req.block_count;
    }

    // Fall back to bounce buffer only when VMO lacks DMA/Manage rights; propagate real I/O errors.
    if (zc.error() != sys::Error::AccessDenied) [[unlikely]] {
      return std::unexpected(zc.error());
    }
  }

  while (done_blocks < req.block_count) {
    std::uint32_t chunk_blocks = std::min(max_blocks_per_cmd, req.block_count - done_blocks);
    auto chunk_bytes = static_cast<std::size_t>(chunk_blocks) * block_size;
    auto byte_off = static_cast<std::size_t>(done_blocks) * block_size;
    std::uint64_t lba = req.lba + done_blocks;

    if (is_write) {
      std::memcpy(m_bounce_buf.virt(), req.data.data() + byte_off, chunk_bytes);
    }

    bool use_fdp =
        is_write && m_supports_fdp && rt::blk::has_flag(req.flags, rt::blk::IoFlags::PlacementHint);
    SqEntry cmd =
        SqEntry::rw(is_write, nsid, lba, chunk_blocks, 0, 0, fua, use_fdp, req.placement_handle);
    set_bounce_prps(cmd, chunk_bytes);

    auto res = submit_sync(m_io, cmd, use_irq);
    if (!res) [[unlikely]] {
      return std::unexpected(res.error());
    }

    if (!is_write) {
      std::memcpy(req.data.data() + byte_off, m_bounce_buf.virt(), chunk_bytes);
    }

    done_blocks += chunk_blocks;
  }

  return req.block_count;
}
}  // namespace user::nvme
