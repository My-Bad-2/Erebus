// Unit tests for NVMe register wrappers, SQE factories, Identify parsing, and PRP builders.
#include <cstring>
#include <macros/ktest.hpp>
#include <macros/support.hpp>

import std;
import erebus.base;
import erebus.sys;
import erebus.svc.nvme;
import erebus.utest.support;

namespace user::testing {
namespace {
void write_u16_le(std::span<std::byte, 4096> buf, std::size_t off, std::uint16_t v) noexcept {
  ulib::endian::store_le16(buf, off, v);
}

void write_u32_le(std::span<std::byte, 4096> buf, std::size_t off, std::uint32_t v) noexcept {
  ulib::endian::store_le32(buf, off, v);
}

void write_u64_le(std::span<std::byte, 4096> buf, std::size_t off, std::uint64_t v) noexcept {
  ulib::endian::store_le64(buf, off, v);
}
}  // namespace

KTEST(Nvme, registers_sqe_and_cqe_helpers) {
  nvme::CapReg cap{(std::uint64_t{1} << 37) | (std::uint64_t{2} << 32) | (std::uint64_t{10} << 24) |
                   63u};
  KEXPECT(cap.get_css_nvm());
  KEXPECT_EQ(cap.get_dstrd(), 2u);
  KEXPECT_EQ(cap.doorbell_stride(), 16u);
  KEXPECT_EQ(cap.max_queue_entries(), 64u);
  KEXPECT_EQ(cap.timeout_ns(), 5'000'000'000ull);
  KEXPECT_EQ(cap.min_page_size(), 4096u);

  nvme::VsReg vs{(1u << 16) | (4u << 8) | 0u};
  KEXPECT_EQ(vs.get_mjr(), 1u);
  KEXPECT_EQ(vs.get_mnr(), 4u);

  nvme::CcReg cc{0};
  cc.set_en(true);
  cc.set_shn(nvme::CC_SHN_NORMAL);
  cc.set_iosqes(6);
  cc.set_iocqes(4);
  KEXPECT(cc.get_en());
  KEXPECT_EQ(cc.get_shn(), nvme::CC_SHN_NORMAL);
  KEXPECT_EQ(cc.get_iosqes(), 6u);
  KEXPECT_EQ(cc.get_iocqes(), 4u);

  nvme::CstsReg csts{(nvme::CSTS_SHST_COMPLETE << 2) | 1u};
  KEXPECT(csts.get_rdy());
  KEXPECT(!csts.get_cfs());
  KEXPECT_EQ(csts.get_shst(), nvme::CSTS_SHST_COMPLETE);

  nvme::CqEntry ok_cqe{.status = 1u};
  KEXPECT_EQ(ok_cqe.phase(), 1u);
  KEXPECT(ok_cqe.succeeded());

  nvme::CqEntry err_cqe{.status = static_cast<std::uint16_t>((0x02u << 1) | (0x01u << 9))};
  KEXPECT(!err_cqe.succeeded());
  KEXPECT_EQ(err_cqe.status_code(), 0x02u);
  KEXPECT_EQ(err_cqe.status_code_type(), 0x01u);

  auto nq = nvme::SqEntry::set_num_queues(1, 2);
  KEXPECT_EQ(nq.opcode, nvme::ADMIN_SET_FEATURES);
  KEXPECT_EQ(nq.cdw10, nvme::FID_NUM_QUEUES);
  KEXPECT_EQ(nq.cdw11, (1u << 16) | 0u);

  auto rw = nvme::SqEntry::rw(true, 1, 0x1'0000'0010ull, 8, 0x2000, 0x3000);
  KEXPECT_EQ(rw.opcode, nvme::NVM_WRITE);
  KEXPECT_EQ(rw.nsid, 1u);
  KEXPECT_EQ(rw.cdw10, 0x10u);
  KEXPECT_EQ(rw.cdw11, 1u);
  KEXPECT_EQ(rw.cdw12, 7u);
  KEXPECT_EQ(rw.prp1, 0x2000u);
  KEXPECT_EQ(rw.prp2, 0x3000u);

  auto dsm = nvme::SqEntry::dsm_deallocate(1, 0x4000, 1);
  KEXPECT_EQ(dsm.opcode, nvme::NVM_DSM);
  KEXPECT_EQ(dsm.cdw10, 0u);
  KEXPECT_EQ(dsm.cdw11, nvme::DSM_ATTR_DEALLOCATE);

  auto fdp_wr = nvme::SqEntry::rw(true, 1, 0x20ull, 4, 0x5000, 0, true, true, 0x1234u);
  KEXPECT_EQ(fdp_wr.cdw12,
             3u | nvme::SqEntry::NVM_RW_FUA | nvme::SqEntry::NVM_WRITE_DTYPE_DATA_PLACEMENT);
  KEXPECT_EQ(fdp_wr.cdw13, 0x1234u << 16);

  auto fdp_rd = nvme::SqEntry::rw(false, 1, 0x20ull, 4, 0x5000, 0, false, true, 0x1234u);
  KEXPECT_EQ(fdp_rd.cdw12, 3u);
  KEXPECT_EQ(fdp_rd.cdw13, 0u);
}

KTEST(Nvme, parse_identify_controller_fields_and_mdts) {
  std::array<std::byte, 4096> buf{};
  const char* model = "  QEMU NVMe Ctrl\x01 ";
  for (std::size_t i = 0; i < 40; ++i) {
    buf[24 + i] = std::byte{' '};
  }
  for (std::size_t i = 0; model[i] != '\0'; ++i) {
    buf[24 + i] = static_cast<std::byte>(model[i]);
  }

  write_u32_le(buf, 96, nvme::CTRATT_FDP);
  write_u16_le(buf, 256, nvme::OACS_DIRECTIVES);
  buf[77] = std::byte{5};  // MDTS = 5 => 4096 << 5 = 128 KiB
  write_u32_le(buf, 516, 4);
  write_u16_le(buf, 520, nvme::ONCS_DSM | nvme::ONCS_WRITE_ZEROES);
  buf[525] = std::byte{1};  // VWC Flush

  auto info = nvme::parse_identify_controller(buf, 0);
  KEXPECT_EQ(info.nn, 4u);
  KEXPECT_EQ(info.mdts, 5u);
  KEXPECT_EQ(info.max_transfer_bytes, 128u * 1024u);
  KEXPECT(info.supports_flush);
  KEXPECT(info.supports_dsm);
  KEXPECT(info.supports_write_zeroes);
  KEXPECT(info.supports_fdp);
  KEXPECT_EQ(info.model_view(), "QEMU NVMe Ctrl");

  // FDP requires both CTRATT.FDP and OACS.Directives.
  write_u16_le(buf, 256, 0);
  KEXPECT(!nvme::parse_identify_controller(buf, 0).supports_fdp);
  write_u16_le(buf, 256, nvme::OACS_DIRECTIVES);
  write_u32_le(buf, 96, 0);
  KEXPECT(!nvme::parse_identify_controller(buf, 0).supports_fdp);

  // MDTS = 0 means unlimited (0), and huge MDTS must not shift past UB.
  buf[77] = std::byte{0};
  auto unlim = nvme::parse_identify_controller(buf, 0);
  KEXPECT_EQ(unlim.max_transfer_bytes, 0u);

  buf[77] = std::byte{255};
  auto clamped = nvme::parse_identify_controller(buf, 4);
  KEXPECT(clamped.max_transfer_bytes > 0u);
}

KTEST(Nvme, parse_identify_namespace_formats_and_validation) {
  std::array<std::byte, 4096> buf{};
  write_u64_le(buf, 0, 2048);
  write_u64_le(buf, 8, 2048);
  buf[25] = std::byte{1};  // NLBAF = 1 (2 formats: 0 and 1)
  buf[26] = std::byte{1};  // FLBAS = 1
  write_u32_le(buf, 128, 9u << 16);
  write_u32_le(buf, 132, 12u << 16);  // Format 1 = 4096 B

  auto ns4k = nvme::parse_identify_namespace(buf);
  KREQUIRE_OK(ns4k);
  KEXPECT_EQ(ns4k->nsze, 2048u);
  KEXPECT_EQ(ns4k->block_size, 4096u);
  KEXPECT_EQ(ns4k->metadata_size, 0u);

  // NVMe 2.0 extended FLBAS: NLBAF = 20, index 18 encoded as low 4 bits = 2, bits [6:5] = 1.
  buf[25] = std::byte{20};
  buf[26] = std::byte{(1u << 5) | 2u};
  write_u32_le(buf, 128 + 18 * 4, 9u << 16);
  auto ns20 = nvme::parse_identify_namespace(buf);
  KREQUIRE_OK(ns20);
  KEXPECT_EQ(ns20->block_size, 512u);

  // Non-zero metadata size is rejected with NotImplemented.
  write_u32_le(buf, 128 + 18 * 4, (9u << 16) | 8u);
  KEXPECT_ERROR(nvme::parse_identify_namespace(buf), sys::Error::NotImplemented);

  // Zero NSZE is rejected with NotFound.
  write_u64_le(buf, 0, 0);
  KEXPECT_ERROR(nvme::parse_identify_namespace(buf), sys::Error::NotFound);
}

KTEST(Nvme, populate_prp_pages_validation) {
  std::array<std::uint64_t, 8> pages{};
  std::array<sys::DmaSegment, 3> segs{{
      {.phys_addr = 0x10000u, .size_bytes = 8192u},
      {.phys_addr = 0x20000u, .size_bytes = 0u},
      {.phys_addr = 0x30000u, .size_bytes = 4096u},
  }};

  auto res = nvme::populate_prp_pages(pages, segs, 3, 4096);
  KREQUIRE_OK(res);
  KEXPECT_EQ(*res, 3u);
  KEXPECT_EQ(pages[0], 0x10000u);
  KEXPECT_EQ(pages[1], 0x11000u);
  KEXPECT_EQ(pages[2], 0x30000u);

  // Reject unaligned address and insufficient segment coverage.
  sys::DmaSegment bad_align{.phys_addr = 0x10800u, .size_bytes = 4096u};
  KEXPECT_ERROR(nvme::populate_prp_pages(pages, std::span{&bad_align, 1}, 1, 4096),
                sys::Error::InvalidArgument);
  KEXPECT_ERROR(nvme::populate_prp_pages(pages, segs, 4, 4096), sys::Error::OutOfBounds);
}
}  // namespace user::testing