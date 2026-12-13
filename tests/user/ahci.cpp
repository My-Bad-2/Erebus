// Unit tests for AHCI register wrappers, FIS factories, IDENTIFY parsing, PRDT building, and
// DSM TRIM range packing.
#include <string.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "ahci/controller.hpp"
#include "ahci/regs.hpp"
#include "ktest.hpp"
#include "support.hpp"
#include "sys/abi.hpp"
#include "sys/errors.hpp"

namespace user::testing {
namespace {
void set_ident_model(std::span<std::uint16_t, 256> words, const char* ascii) noexcept {
  for (std::size_t i = 0; i < 20; ++i) {
    words[27 + i] = 0x2020u;
  }

  for (std::size_t i = 0; i < 40 && ascii[i] != '\0'; ++i) {
    const std::size_t w = 27 + (i / 2);
    const auto ch = static_cast<std::uint16_t>(static_cast<unsigned char>(ascii[i]));
    if ((i & 1u) == 0) {
      words[w] = static_cast<std::uint16_t>((words[w] & 0x00FFu) | (ch << 8));
    } else {
      words[w] = static_cast<std::uint16_t>((words[w] & 0xFF00u) | ch);
    }
  }
}
}  // namespace

KTEST(Ahci, registers_and_fis_factories) {
  const ahci::HbaCapReg cap{(1u << 31) | (1u << 30) | (1u << 27) | (3u << 20) | (31u << 8) | 5u};
  KEXPECT(cap.get_s64a());
  KEXPECT(cap.get_sncq());
  KEXPECT(cap.get_sss());
  KEXPECT_EQ(cap.get_iss(), 3u);
  KEXPECT_EQ(cap.cmd_slots(), 32u);
  KEXPECT_EQ(cap.max_ports(), 6u);

  ahci::PortCmdReg cmd{0};
  cmd = cmd.with_fre().with_st().with_icc(ahci::PXCMD_ICC_ACTIVE);
  KEXPECT(cmd.get_fre());
  KEXPECT(cmd.get_st());
  KEXPECT_EQ(cmd.get_icc(), ahci::PXCMD_ICC_ACTIVE);

  const ahci::PortSstsReg gen3{0x133u};
  KEXPECT_EQ(gen3.get_det(), ahci::SSTS_DET_PRESENT_PHY);
  KEXPECT_EQ(gen3.get_spd(), 3u);
  KEXPECT_EQ(gen3.get_ipm(), ahci::SSTS_IPM_ACTIVE);
  KEXPECT_EQ(gen3.speed_str(), "6.0 Gbps");

  const ahci::PortIsReg non_fatal{1u << 0};
  KEXPECT(!non_fatal.has_fatal_error());
  const ahci::PortIsReg fatal{1u << 30};
  KEXPECT(fatal.has_fatal_error());

  const auto id = ahci::FisRegH2D::identify();
  KEXPECT_EQ(id.fis_type, ahci::FIS_TYPE_REG_H2D);
  KEXPECT_EQ(id.pmport_c, 0x80u);
  KEXPECT_EQ(id.command, ahci::ATA_CMD_IDENTIFY);

  const auto rd48 = ahci::FisRegH2D::dma_rw(false, 0x112233445566ull, 0x1234u, true);
  KEXPECT_EQ(rd48.command, ahci::ATA_CMD_READ_DMA_EXT);
  KEXPECT_EQ(rd48.device, 1u << 6);
  KEXPECT_EQ(rd48.lba0, 0x66u);
  KEXPECT_EQ(rd48.lba1, 0x55u);
  KEXPECT_EQ(rd48.lba2, 0x44u);
  KEXPECT_EQ(rd48.lba3, 0x33u);
  KEXPECT_EQ(rd48.lba4, 0x22u);
  KEXPECT_EQ(rd48.lba5, 0x11u);
  KEXPECT_EQ(rd48.countl, 0x34u);
  KEXPECT_EQ(rd48.counth, 0x12u);

  const auto wr28 = ahci::FisRegH2D::dma_rw(true, 0x0A123456ull, 128u, false);
  KEXPECT_EQ(wr28.command, ahci::ATA_CMD_WRITE_DMA);
  KEXPECT_EQ(wr28.device, 0xEAu);
  KEXPECT_EQ(wr28.lba0, 0x56u);
  KEXPECT_EQ(wr28.lba1, 0x34u);
  KEXPECT_EQ(wr28.lba2, 0x12u);
  KEXPECT_EQ(wr28.countl, 128u);
  KEXPECT_EQ(wr28.counth, 0u);

  const auto fl_ext = ahci::FisRegH2D::flush(true);
  KEXPECT_EQ(fl_ext.command, ahci::ATA_CMD_FLUSH_CACHE_EXT);
  const auto fl_std = ahci::FisRegH2D::flush(false);
  KEXPECT_EQ(fl_std.command, ahci::ATA_CMD_FLUSH_CACHE);

  const auto trim = ahci::FisRegH2D::dsm_trim(3u);
  KEXPECT_EQ(trim.command, ahci::ATA_CMD_DSM);
  KEXPECT_EQ(trim.featurel, ahci::ATA_DSM_FEATURE_TRIM);
  KEXPECT_EQ(trim.countl, 3u);
}

KTEST(Ahci, parse_identify_lba48_lba28_4kn_and_capabilities) {
  std::array<std::uint16_t, 256> words{};
  words[83] = 0x4000u | (1u << 10) | (1u << 12) | (1u << 13);
  words[100] = 0x1000u;
  words[101] = 0x0010u;
  words[102] = 0x0002u;
  words[103] = 0x0000u;
  words[106] = 0x4000u | (1u << 12);
  words[117] = 2048u;  // 2048 words = 4096 B logical sectors
  words[118] = 0u;
  words[169] = 1u;  // TRIM supported
  words[105] = 8u;  // max DSM 512B blocks
  words[76] = 1u << 8;
  words[75] = 31u;
  set_ident_model(words, "  QEMU HARDDISK  ");

  const auto parsed = ahci::parse_identify(words);
  KREQUIRE_OK(parsed);
  KEXPECT(parsed->lba48);
  KEXPECT_EQ(parsed->sector_count, 0x0000'0002'0010'1000ull);
  KEXPECT_EQ(parsed->block_size, 4096u);
  KEXPECT(parsed->supports_flush);
  KEXPECT(parsed->supports_flush_ext);
  KEXPECT(parsed->supports_trim);
  KEXPECT_EQ(parsed->max_dsm_blocks, 8u);
  KEXPECT(parsed->supports_ncq);
  KEXPECT_EQ(parsed->ncq_depth, 32u);
  KEXPECT_EQ(parsed->model_view(), "QEMU HARDDISK");

  // LBA28 fallback + bogus W83 + W117 overflow protection.
  std::array<std::uint16_t, 256> legacy{};
  legacy[83] = 0xFFFFu;  // Invalid signature bits [15:14] = 11b
  legacy[60] = 0x0800u;
  legacy[61] = 0x0001u;
  legacy[106] = 0x4000u | (1u << 12);
  legacy[117] = 0xFFFFu;
  legacy[118] = 0xFFFFu;
  legacy[169] = 1u;

  const auto parsed_legacy = ahci::parse_identify(legacy);
  KREQUIRE_OK(parsed_legacy);
  KEXPECT(!parsed_legacy->lba48);
  KEXPECT_EQ(parsed_legacy->sector_count, 0x00010800ull);
  KEXPECT_EQ(parsed_legacy->block_size, 512u);
  KEXPECT(!parsed_legacy->supports_flush);
  KEXPECT(!parsed_legacy->supports_flush_ext);
  KEXPECT(!parsed_legacy->supports_trim);

  // Zero-sector disk must fail with NotFound.
  std::array<std::uint16_t, 256> empty{};
  KEXPECT_ERROR(ahci::parse_identify(empty), sys::Error::NotFound);
}

KTEST(Ahci, build_prdt_splitting_and_validation) {
  std::array<ahci::PrdtEntry, 8> prdt{};

  // Zero-byte command produces 0 PRDT entries.
  const auto zero = ahci::build_prdt(prdt, {}, 0, true);
  KREQUIRE_OK(zero);
  KEXPECT_EQ(*zero, 0u);

  // Single 6 MiB segment splits into 4 MiB + 2 MiB with IOC only on the last entry.
  const sys::DmaSegment big_seg{.phys_addr = 0x1'0000'0000ull, .size_bytes = 6u * 1024u * 1024u};
  const auto split = ahci::build_prdt(prdt, std::span{&big_seg, 1}, 6u * 1024u * 1024u, true);
  KREQUIRE_OK(split);
  KEXPECT_EQ(*split, 2u);
  KEXPECT_EQ(prdt[0].dba, 0u);
  KEXPECT_EQ(prdt[0].dbau, 1u);
  KEXPECT_EQ(prdt[0].dbc, ahci::PRDT_MAX_BYTES - 1u);
  KEXPECT_EQ(prdt[1].dba, ahci::PRDT_MAX_BYTES);
  KEXPECT_EQ(prdt[1].dbau, 1u);
  KEXPECT_EQ(prdt[1].dbc, ((2u * 1024u * 1024u) - 1u) | ahci::PRDT_IOC);

  // 32-bit controller rejects segments above or crossing 4 GiB.
  const sys::DmaSegment cross_4g{.phys_addr = 0xFFFF'F000ull, .size_bytes = 8192u};
  KEXPECT_ERROR(ahci::build_prdt(prdt, std::span{&cross_4g, 1}, 8192u, false),
                sys::Error::OutOfBounds);

  // Odd byte count and unaligned physical address are rejected.
  const sys::DmaSegment aligned_seg{.phys_addr = 0x2000u, .size_bytes = 4096u};
  KEXPECT_ERROR(ahci::build_prdt(prdt, std::span{&aligned_seg, 1}, 513u, true),
                sys::Error::InvalidArgument);

  const sys::DmaSegment odd_addr{.phys_addr = 0x2001u, .size_bytes = 4096u};
  KEXPECT_ERROR(ahci::build_prdt(prdt, std::span{&odd_addr, 1}, 512u, true),
                sys::Error::InvalidArgument);

  // Exceeding PRDT capacity fails with OutOfBounds.
  std::array<ahci::PrdtEntry, 1> tiny_prdt{};
  const std::array<sys::DmaSegment, 2> two_segs{{
      {.phys_addr = 0x1000u, .size_bytes = 4096u},
      {.phys_addr = 0x5000u, .size_bytes = 4096u},
  }};
  KEXPECT_ERROR(ahci::build_prdt(tiny_prdt, two_segs, 8192u, true), sys::Error::OutOfBounds);
}

KTEST(Ahci, fill_dsm_trim_ranges_packs_and_pads) {
  std::array<std::byte, 1024> buf{};
  ulib::memset(buf.data(), 0xAA, buf.size());

  // 70000 blocks splits into 65535 + 4465 entries inside 1 sector (512 B).
  const auto res = ahci::fill_dsm_trim_ranges(1024ull, 70000u, buf, 2u);
  KEXPECT_EQ(res.blocks_packed, 70000u);
  KEXPECT_EQ(res.range_blocks_512b, 1u);

  std::uint64_t e0 = 0;
  std::uint64_t e1 = 0;
  std::uint64_t e2 = 0;
  ulib::memcpy(&e0, buf.data() + 0, sizeof(e0));
  ulib::memcpy(&e1, buf.data() + 8, sizeof(e1));
  ulib::memcpy(&e2, buf.data() + 16, sizeof(e2));

  KEXPECT_EQ(e0 & 0x0000'FFFF'FFFF'FFFFull, 1024ull);
  KEXPECT_EQ(e0 >> 48, 65535ull);
  KEXPECT_EQ(e1 & 0x0000'FFFF'FFFF'FFFFull, 1024ull + 65535ull);
  KEXPECT_EQ(e1 >> 48, 4465ull);
  KEXPECT_EQ(e2, 0ull);
  KEXPECT_EQ(buf[511], std::byte{0});
}
}  // namespace user::testing