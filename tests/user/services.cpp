// Runtime services hardening: TAR, ELF64 validation, large aligned heap cache isolation,
// RPC framing/error handling, ProcessBuilder errors, and ServiceRegistry lifecycle.
#include <elf.h>
#include <string.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "ktest.hpp"
#include "root/registry.hpp"
#include "rt/elf.hpp"
#include "rt/heap.hpp"
#include "rt/process_builder.hpp"
#include "rt/registry.hpp"
#include "rt/rpc.hpp"
#include "rt/tar.hpp"
#include "rt/thread.hpp"
#include "support.hpp"
#include "sys/syscalls.hpp"

namespace user::testing {
namespace {
constexpr std::size_t TAR_BLOCK = 512;

void write_octal(std::span<std::byte> field, std::uint64_t value) noexcept {
  for (std::size_t i = 0; i + 1 < field.size(); ++i) {
    field[field.size() - 2 - i] = static_cast<std::byte>('0' + (value & 7u));
    value >>= 3;
  }

  field.back() = std::byte{0};
}

void stamp_tar_header(std::span<std::byte> hdr, const std::string_view name,
                      const std::string_view prefix, const std::size_t payload_size,
                      const char type = '0', const std::uint32_t mode = 0644) noexcept {
  ulib::memset(hdr.data(), 0, TAR_BLOCK);
  ulib::memcpy(hdr.data(), name.data(), name.size());
  write_octal(hdr.subspan(100, 8), mode);
  write_octal(hdr.subspan(124, 12), payload_size);
  hdr[156] = static_cast<std::byte>(type);
  ulib::memcpy(hdr.data() + 257, "ustar\0", 6);
  hdr[263] = std::byte{'0'};
  hdr[264] = std::byte{'0'};
  if (!prefix.empty()) {
    ulib::memcpy(hdr.data() + 345, prefix.data(), prefix.size());
  }

  ulib::memset(hdr.data() + 148, ' ', 8);
  std::uint64_t sum = 0;
  for (const std::byte b : hdr) {
    sum += static_cast<std::uint64_t>(b);
  }

  write_octal(hdr.subspan(148, 7), sum);
  hdr[155] = std::byte{' '};
}
}  // namespace

KTEST(Tar, validates_headers_paths_and_rejects_truncation) {
  // Single entry header (512) + 1 data block (512) + 1 zero trailer block (512).
  std::array<std::byte, TAR_BLOCK * 3> archive{};
  const std::string_view payload = "erebus-driver-payload";
  stamp_tar_header(std::span{archive}.subspan(0, TAR_BLOCK), "./pci.elf", "./boot/drivers",
                   payload.size());
  ulib::memcpy(archive.data() + TAR_BLOCK, payload.data(), payload.size());

  const auto found = rt::tar::find_entry(archive, "boot/drivers/pci.elf");
  KREQUIRE_OK(found);
  KEXPECT_EQ(found->basename(), "pci.elf");
  KEXPECT(found->is_safe_path());
  KEXPECT_EQ(found->data.size(), payload.size());
  KEXPECT_EQ(ulib::memcmp(found->data.data(), payload.data(), payload.size()), 0);

  // Reject unsafe path traversal and absolute paths.
  rt::tar::Entry unsafe_parent{.name = "../etc/passwd", .type = '0'};
  KEXPECT(!unsafe_parent.is_safe_path());
  rt::tar::Entry unsafe_abs{.name = "/bin/init", .type = '0'};
  KEXPECT(!unsafe_abs.is_safe_path());
  rt::tar::Entry unsafe_prefix{.prefix = "ok/../escape", .name = "a.elf", .type = '0'};
  KEXPECT(!unsafe_prefix.is_safe_path());

  // Reject truncated trailing partial block.
  const std::span truncated{archive.data(), TAR_BLOCK + 17};
  KEXPECT(!rt::tar::for_each(truncated, [](const rt::tar::Entry&) noexcept {}));

  // Reject corrupted checksum.
  auto bad_csum = archive;
  bad_csum[5] = static_cast<std::byte>('X');
  KEXPECT(!rt::tar::find(bad_csum, "boot/drivers/pci.elf"));

  // Reject missing ustar magic tail.
  auto bad_magic = archive;
  bad_magic[262] = std::byte{'Z'};
  KEXPECT(!rt::tar::find(bad_magic, "boot/drivers/pci.elf"));
}

KTEST(Elf, rejects_malformed_wx_unaligned_overlapping_and_bad_entry_images) {
  const auto proc = sys::proc::create("elf-neg");
  KREQUIRE_OK(proc);

  struct Image {
    Elf64_Ehdr ehdr{};
    Elf64_Phdr phdrs[2]{};
  } img{};

  img.ehdr.e_ident[EI_MAG0] = ELFMAG0;
  img.ehdr.e_ident[EI_MAG1] = ELFMAG1;
  img.ehdr.e_ident[EI_MAG2] = ELFMAG2;
  img.ehdr.e_ident[EI_MAG3] = ELFMAG3;
  img.ehdr.e_ident[EI_CLASS] = ELFCLASS64;
  img.ehdr.e_ident[EI_DATA] = ELFDATA2LSB;
  img.ehdr.e_ident[EI_VERSION] = EV_CURRENT;
  img.ehdr.e_type = ET_EXEC;
  img.ehdr.e_machine = EM_X86_64;
  img.ehdr.e_version = EV_CURRENT;
  img.ehdr.e_ehsize = sizeof(Elf64_Ehdr);
  img.ehdr.e_phentsize = sizeof(Elf64_Phdr);
  img.ehdr.e_phoff = offsetof(Image, phdrs);
  img.ehdr.e_phnum = 1;
  img.ehdr.e_entry = 0x400000;

  img.phdrs[0].p_type = PT_LOAD;
  img.phdrs[0].p_flags = PF_R | PF_X;
  img.phdrs[0].p_vaddr = 0x400000;
  img.phdrs[0].p_offset = 0;
  img.phdrs[0].p_filesz = 0;
  img.phdrs[0].p_memsz = 0x1000;
  img.phdrs[0].p_align = 0x1000;

  const auto as_bytes = [&](const Image& raw) noexcept {
    return std::span{reinterpret_cast<const std::byte*>(&raw), sizeof(raw)};
  };

  // W^X violation.
  Image wx = img;
  wx.phdrs[0].p_flags = PF_R | PF_W | PF_X;
  KEXPECT_EQ(rt::elf::load_into(*proc, as_bytes(wx)).error_or(sys::Error::Success),
             sys::Error::SecurityViolation);

  // Entry outside any executable segment.
  Image non_exec_entry = img;
  non_exec_entry.phdrs[0].p_flags = PF_R | PF_W;
  KEXPECT_EQ(rt::elf::load_into(*proc, as_bytes(non_exec_entry)).error_or(sys::Error::Success),
             sys::Error::SecurityViolation);

  // Entry outside all PT_LOAD segments.
  Image bad_entry = img;
  bad_entry.ehdr.e_entry = 0x500000;
  KEXPECT_EQ(rt::elf::load_into(*proc, as_bytes(bad_entry)).error_or(sys::Error::Success),
             sys::Error::InvalidArgument);

  // Kernel-space e_entry rejected by header validation, and upper-half PT_LOAD rejected by bounds.
  Image upper_entry = img;
  upper_entry.phdrs[0].p_vaddr = 0xFFFF'8000'0000'0000ull;
  upper_entry.ehdr.e_entry = upper_entry.phdrs[0].p_vaddr;
  KEXPECT_EQ(rt::elf::load_into(*proc, as_bytes(upper_entry)).error_or(sys::Error::Success),
             sys::Error::InvalidArgument);

  Image upper_seg = img;
  upper_seg.phdrs[0].p_vaddr = 0xFFFF'8000'0000'0000ull;
  KEXPECT_EQ(rt::elf::load_into(*proc, as_bytes(upper_seg)).error_or(sys::Error::Success),
             sys::Error::OutOfBounds);

  // Overlapping page-aligned PT_LOAD segments rejected before mapping anything.
  Image overlap = img;
  overlap.ehdr.e_phnum = 2;
  overlap.phdrs[1] = img.phdrs[0];
  overlap.phdrs[1].p_flags = PF_R;
  KEXPECT_EQ(rt::elf::load_into(*proc, as_bytes(overlap)).error_or(sys::Error::Success),
             sys::Error::AlreadyMapped);

  // Misaligned p_vaddr vs p_offset rejected.
  Image bad_align = img;
  bad_align.phdrs[0].p_vaddr = 0x400100;
  KEXPECT_EQ(rt::elf::load_into(*proc, as_bytes(bad_align)).error_or(sys::Error::Success),
             sys::Error::InvalidAlignment);

  // Verify ProcessBuilder rejects invalid ELF cleanly.
  const std::array<std::byte, 4> junk{};
  KEXPECT_EQ(rt::ProcessBuilder::create("bad", junk).error_or(sys::Error::Success),
             sys::Error::InvalidArgument);

  (void)sys::proc::exit(0, *proc);
  (void)sys::cap::remove(sys::NULL_CAP, *proc);
  KEXPECT_OK(sys::proc::wait(sys::ANY_CHILD, nullptr));
  KEXPECT_OK(sys::proc::wait(sys::ANY_CHILD, nullptr));
}

KTEST(Heap, overaligned_large_allocations_do_not_collide_with_slab_magic) {
  constexpr std::uint64_t PAGE_MAGIC = 0x4552454255535047ULL;

  // Prime the large cache with a 4 KiB mapping holding PAGE_MAGIC in every 8-byte word.
  void* const seed = rt::heap::alloc_aligned(64, 3000);
  KREQUIRE(seed != nullptr);
  auto* words = static_cast<std::uint64_t*>(seed);
  const std::size_t count = rt::heap::usable_size(seed) / sizeof(std::uint64_t);
  for (std::size_t i = 0; i < count; ++i) {
    words[i] = PAGE_MAGIC;
  }
  rt::heap::free(seed);

  // Allocate with 256-byte alignment (places payload at +256, leaving offset 0 before LargeHeader).
  for (const std::size_t align : {128uz, 256uz, 512uz, 1024uz}) {
    void* const ptr = rt::heap::alloc_aligned(align, 3000);
    KREQUIRE(ptr != nullptr);
    KEXPECT_EQ(reinterpret_cast<std::uintptr_t>(ptr) % align, 0u);
    KEXPECT_GE(rt::heap::usable_size(ptr), 3000u);
    rt::heap::free(ptr);
  }
  rt::heap::purge();
}

KTEST(Rpc, reader_word_bounds_and_registry_ownership) {
  // Reader::word() must never leak overflow words past word_count(), and Reader::cap_count()
  // must ignore stale IpcBuffer::received_cap_count when MsgTag carries zero caps.
  sys::IpcBuffer buf{};
  buf.overflow_words[0] = 0xDEAD'BEEF'CAFE'BABEull;
  buf.received_cap_count = 1;
  buf.recv_caps[0] = sys::CapId{0x1234};
  sys::Message short_msg{0x123, 11, 22};
  short_msg.tag.set_length(2);
  const rt::rpc::Reader reader{short_msg, &buf};
  KEXPECT_EQ(reader.word(0), 11u);
  KEXPECT_EQ(reader.word(1), 22u);
  KEXPECT_EQ(reader.word(2), 0u);
  KEXPECT_EQ(reader.word(6), 0u);
  KEXPECT_EQ(reader.cap_count(), 0u);
  KEXPECT_EQ(reader.cap(0), sys::NULL_CAP);

  // Oversized cap list returns InvalidArgument rather than truncating silently.
  const std::array<sys::CapTransfer, sys::MsgTag::MAX_EXTRA_CAPS + 1> too_many{};
  const auto bad_reply = rt::rpc::Reply::ok(std::uint64_t{7}, too_many);
  KEXPECT_EQ(bad_reply.stage()->tag.error(), sys::Error::InvalidArgument);

  // End-to-end ServiceRegistry test: publish, WaitLookup, ownership enforcement, unregister.
  auto reg_ep = sys::cap::create_endpoint();
  const auto svc_ep = sys::cap::create_endpoint();
  KREQUIRE_OK(reg_ep);
  KREQUIRE_OK(svc_ep);

  const auto owner_a = sys::cap::mint(sys::NULL_CAP, *reg_ep, sys::NULL_CAP,
                                      sys::CapRights::ClientCall | sys::CapRights::Grant, 101);
  const auto owner_b = sys::cap::mint(sys::NULL_CAP, *reg_ep, sys::NULL_CAP,
                                      sys::CapRights::ClientCall | sys::CapRights::Grant, 202);
  KREQUIRE_OK(owner_a);
  KREQUIRE_OK(owner_b);

  // Revoke derived caps and remove the endpoint on any exit path so `reg_thread` cannot hang.
  struct RegGuard {
    sys::CapId& ep;
    ~RegGuard() noexcept {
      if (!ep.is_null()) {
        (void)sys::cap::revoke(sys::NULL_CAP, ep);
        (void)sys::cap::remove(sys::NULL_CAP, ep);
        ep = sys::NULL_CAP;
      }
    }
  } reg_guard{*reg_ep};

  root::ServiceRegistry reg{*reg_ep};
  auto reg_thread = rt::Thread::spawn(
      "reg-test", [](void* raw) noexcept { static_cast<root::ServiceRegistry*>(raw)->run(); },
      &reg);
  KREQUIRE_OK(reg_thread);

  struct WaitCtx {
    sys::CapId reg{};
    sys::Result<sys::CapId> res{std::unexpected(sys::Error::InvalidState)};
  } wait_ctx{.reg = *owner_b};

  auto waiter_thread = rt::Thread::spawn(
      "wait-test",
      [](void* raw) noexcept {
        auto& ctx = *static_cast<WaitCtx*>(raw);
        ctx.res = rt::registry::wait_for("svc.alpha", ctx.reg);
      },
      &wait_ctx);
  KREQUIRE_OK(waiter_thread);

  // Reject invalid names cleanly.
  KEXPECT_EQ(rt::registry::publish("", *svc_ep, sys::CapRights::ClientCall, *owner_a)
                 .error_or(sys::Error::Success),
             sys::Error::InvalidArgument);
  KEXPECT_EQ(rt::registry::publish(std::string_view{"bad\0name", 8}, *svc_ep,
                                   sys::CapRights::ClientCall, *owner_a)
                 .error_or(sys::Error::Success),
             sys::Error::InvalidArgument);

  // Publishing wakes the blocked WaitLookup thread and delivers a working endpoint cap.
  KEXPECT_OK(rt::registry::publish("svc.alpha", *svc_ep, sys::CapRights::ClientCall, *owner_a));
  KEXPECT_OK(waiter_thread->join());
  KREQUIRE_OK(wait_ctx.res);
  KEXPECT(!wait_ctx.res->is_null());
  (void)sys::cap::remove(sys::NULL_CAP, *wait_ctx.res);

  // Unbadged cap cannot bypass ownership on Unregister; badged client cannot call UnregisterOwner.
  KEXPECT_EQ(rt::registry::unpublish("svc.alpha", *reg_ep).error_or(sys::Error::Success),
             sys::Error::AccessDenied);
  KEXPECT_EQ(rt::registry::unpublish_owner(101, *owner_b).error_or(sys::Error::Success),
             sys::Error::AccessDenied);

  // Supervisor (unbadged) can clean up all services owned by an exited badge.
  KEXPECT_OK(rt::registry::publish("svc.beta", *svc_ep, sys::CapRights::ClientCall, *owner_a));
  KEXPECT_OK(rt::registry::unpublish_owner(101, *reg_ep));
  KEXPECT_EQ(rt::registry::lookup("svc.alpha", *owner_b).error_or(sys::Error::Success),
             sys::Error::NotFound);
  KEXPECT_EQ(rt::registry::lookup("svc.beta", *owner_b).error_or(sys::Error::Success),
             sys::Error::NotFound);

  (void)sys::cap::revoke(sys::NULL_CAP, *reg_ep);
  (void)sys::cap::remove(sys::NULL_CAP, *reg_ep);
  *reg_ep = sys::NULL_CAP;
  KEXPECT_OK(reg_thread->join());
  (void)sys::cap::remove(sys::NULL_CAP, *svc_ep);
}

KTEST(ServiceRegistry, dynamic_protocol_badging_listing_and_trackers) {
  constexpr rt::registry::ProtocolId TEST_PROTO =
      rt::registry::protocol_id("erebus.test.dynamic.v1");

  auto reg_ep = sys::cap::create_endpoint();
  const auto svc_ep_a = sys::cap::create_endpoint();
  const auto svc_ep_b = sys::cap::create_endpoint();
  KREQUIRE_OK(reg_ep);
  KREQUIRE_OK(svc_ep_a);
  KREQUIRE_OK(svc_ep_b);

  const auto owner_a = sys::cap::mint(sys::NULL_CAP, *reg_ep, sys::NULL_CAP,
                                      sys::CapRights::ClientCall | sys::CapRights::Grant, 101);
  const auto owner_b = sys::cap::mint(sys::NULL_CAP, *reg_ep, sys::NULL_CAP,
                                      sys::CapRights::ClientCall | sys::CapRights::Grant, 202);
  const auto client_c = sys::cap::mint(sys::NULL_CAP, *reg_ep, sys::NULL_CAP,
                                       sys::CapRights::ClientCall | sys::CapRights::Grant, 303);
  const auto already_badged_svc =
      sys::cap::mint(sys::NULL_CAP, *svc_ep_a, sys::NULL_CAP,
                     sys::CapRights::ClientCall | sys::CapRights::Mint, 77);
  KREQUIRE_OK(owner_a);
  KREQUIRE_OK(owner_b);
  KREQUIRE_OK(client_c);
  KREQUIRE_OK(already_badged_svc);

  struct CleanupGuard {
    sys::CapId& reg;
    sys::CapId c1;
    sys::CapId c2;
    sys::CapId c3;
    sys::CapId c4;
    sys::CapId s1;
    sys::CapId s2;
    ~CleanupGuard() noexcept {
      if (!reg.is_null()) {
        (void)sys::cap::revoke(sys::NULL_CAP, reg);
        (void)sys::cap::remove(sys::NULL_CAP, reg);
        reg = sys::NULL_CAP;
      }
      for (const sys::CapId cap : {c1, c2, c3, c4, s1, s2}) {
        if (!cap.is_null()) {
          (void)sys::cap::remove(sys::NULL_CAP, cap);
        }
      }
    }
  } guard{*reg_ep, *owner_a, *owner_b, *client_c, *already_badged_svc, *svc_ep_a, *svc_ep_b};

  root::ServiceRegistry reg{*reg_ep};
  auto reg_thread = rt::Thread::spawn(
      "dyn-reg-test", [](void* raw) noexcept { static_cast<root::ServiceRegistry*>(raw)->run(); },
      &reg);
  KREQUIRE_OK(reg_thread);

  // Reject disallowed rights, TrackOwner without ReleaseOwner opcode, and pre-badged endpoints.
  KEXPECT_ERROR(
      rt::registry::publish_service("bad.rights", TEST_PROTO, *svc_ep_a, sys::CapRights::All,
                                    rt::registry::ServiceFlags::PerClientBadge, 0, 1, *owner_a),
      sys::Error::InvalidArgument);
  KEXPECT_ERROR(
      rt::registry::publish_service(
          "bad.track", TEST_PROTO, *svc_ep_a, sys::CapRights::ClientCall,
          rt::registry::ServiceFlags::PerClientBadge | rt::registry::ServiceFlags::TrackOwner, 0, 1,
          *owner_a),
      sys::Error::InvalidArgument);
  KEXPECT_ERROR(rt::registry::publish_service(
                    "bad.badge", TEST_PROTO, *already_badged_svc, sys::CapRights::ClientCall,
                    rt::registry::ServiceFlags::PerClientBadge, 0, 1, *owner_a),
                sys::Error::SecurityViolation);

  struct WaitCtx {
    sys::CapId reg{};
    rt::registry::ProtocolId proto{0};
    sys::Result<rt::registry::ResolvedService> res{std::unexpected(sys::Error::InvalidState)};
  } wait_ctx{.reg = *client_c, .proto = TEST_PROTO};

  auto waiter = rt::Thread::spawn(
      "proto-wait",
      [](void* raw) noexcept {
        auto& ctx = *static_cast<WaitCtx*>(raw);
        ctx.res = rt::registry::wait_for_protocol(ctx.proto, 2, 0, ctx.reg);
      },
      &wait_ctx);
  KREQUIRE_OK(waiter);

  // Version 1 satisfies v1 lookups, not the v2 waiter.
  KEXPECT_OK(
      rt::registry::publish_service("svc.v1", TEST_PROTO, *svc_ep_a, sys::CapRights::ClientCall,
                                    rt::registry::ServiceFlags::PerClientBadge, 0, 1, *owner_a));
  const auto v1_res = rt::registry::lookup_protocol(TEST_PROTO, 1, 0, *client_c);
  KREQUIRE_OK(v1_res);
  KEXPECT_EQ(v1_res->desc.name.view(), "svc.v1");
  (void)sys::cap::remove(sys::NULL_CAP, v1_res->endpoint);

  // Version 2 wakes the deferred protocol waiter and enrolls a tracker.
  KEXPECT_OK(rt::registry::publish_service(
      "svc.v2", TEST_PROTO, *svc_ep_a, sys::CapRights::ClientCall | sys::CapRights::Grant,
      rt::registry::ServiceFlags::PerClientBadge | rt::registry::ServiceFlags::TrackOwner, 99, 2,
      *owner_a));
  KEXPECT_OK(waiter->join());
  KREQUIRE_OK(wait_ctx.res);
  KEXPECT_EQ(wait_ctx.res->desc.name.view(), "svc.v2");
  KEXPECT_EQ(wait_ctx.res->desc.version, 2u);
  KEXPECT(!wait_ctx.res->endpoint.is_null());
  (void)sys::cap::remove(sys::NULL_CAP, wait_ctx.res->endpoint);

  // Second provider under another owner; verify instance selection & filtered listing.
  KEXPECT_OK(
      rt::registry::publish_service("svc.v3", TEST_PROTO, *svc_ep_b, sys::CapRights::ClientCall,
                                    rt::registry::ServiceFlags::PerClientBadge, 0, 3, *owner_b));
  const auto inst1 = rt::registry::lookup_protocol(TEST_PROTO, 2, 1, *client_c);
  KREQUIRE_OK(inst1);
  KEXPECT_EQ(inst1->desc.name.view(), "svc.v3");
  (void)sys::cap::remove(sys::NULL_CAP, inst1->endpoint);

  const auto listed = rt::registry::list_services(0, TEST_PROTO, *client_c);
  KREQUIRE_OK(listed);
  KEXPECT_EQ(listed->total, 3u);
  KEXPECT_EQ(listed->count, 3u);

  // Non-supervisor cannot query trackers; supervisor retrieves active TrackOwner handles.
  KEXPECT_ERROR(rt::registry::query_trackers(0, *client_c), sys::Error::AccessDenied);
  auto trackers = rt::registry::query_trackers(0, *reg_ep);
  KREQUIRE_OK(trackers);
  KREQUIRE_EQ(trackers->count, 1u);
  KEXPECT_EQ(trackers->entries[0].owner_badge, 101u);
  KEXPECT_EQ(trackers->entries[0].release_owner_op, 99u);
  KEXPECT(!trackers->endpoints[0].is_null());
  trackers->close_all();

  // Unpublishing owner_a removes its services and trackers while preserving owner_b's service.
  KEXPECT_OK(rt::registry::unpublish_owner(101, *reg_ep));
  KEXPECT_ERROR(rt::registry::lookup("svc.v1", *client_c), sys::Error::NotFound);
  KEXPECT_ERROR(rt::registry::lookup("svc.v2", *client_c), sys::Error::NotFound);
  const auto rem_trackers = rt::registry::query_trackers(0, *reg_ep);
  KREQUIRE_OK(rem_trackers);
  KEXPECT_EQ(rem_trackers->total, 0u);

  const auto surviving = rt::registry::lookup_protocol(TEST_PROTO, 3, 0, *client_c);
  KREQUIRE_OK(surviving);
  KEXPECT_EQ(surviving->desc.name.view(), "svc.v3");
  (void)sys::cap::remove(sys::NULL_CAP, surviving->endpoint);

  (void)sys::cap::revoke(sys::NULL_CAP, *reg_ep);
  (void)sys::cap::remove(sys::NULL_CAP, *reg_ep);
  *reg_ep = sys::NULL_CAP;
  KEXPECT_OK(reg_thread->join());
}
}  // namespace user::testing
