#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string_view>

#include "boot/elf.h"
#include "core/errors.hpp"
#include "memory/address.hpp"
#include "proc/process.hpp"
#include "sched/thread.hpp"

namespace kernel::proc::elf {
struct TlsTemplate {
  memory::VirtualAddress address{};  // Of the initialised part, in the loaded image.
  std::size_t file_size{0};          // Initialised bytes (.tdata).
  std::size_t memory_size{0};        // All of it, zeroed after the initialised part (.tbss).
  std::size_t alignment{0};

  [[nodiscard]] constexpr bool present() const noexcept { return memory_size != 0; }
};

struct LoadedImage {
  memory::VirtualAddress entry{};
  memory::VirtualAddress image_base{};  // Lowest page of the image.
  memory::VirtualAddress image_end{};   // Past its highest page.
  memory::VirtualAddress phdr_vaddr{};  // The program headers, if they are in the image.
  std::uint16_t phnum{0};
  std::uint16_t phent_size{0};
  std::uintptr_t load_bias{0};  // Added to every address in the file: 0 for ET_EXEC.
  TlsTemplate tls{};
  bool is_pie{false};
};

struct SpawnedProcess {
  Process* process{nullptr};
  sched::ThreadId tid{sched::INVALID_THREAD_ID};
  LoadedImage image{};
};

[[nodiscard]] auto validate(std::span<const std::byte> image) noexcept
    -> std::expected<const Elf64_Ehdr*, Error>;

[[nodiscard]] auto load(memory::vmm::AddressSpace& space, std::span<const std::byte> image,
                        memory::VirtualAddress pie_base = {}) noexcept
    -> std::expected<LoadedImage, Error>;

[[nodiscard]] auto spawn_from_elf(std::string_view name, std::span<const std::byte> image,
                                  std::uint64_t arg = 0,
                                  const sched::UserThreadCreateOptions& opts = {},
                                  Process* parent = nullptr, Process::ThreadSetup setup = nullptr,
                                  void* setup_context = nullptr) noexcept
    -> std::expected<SpawnedProcess, Error>;
}  // namespace kernel::proc::elf
