#pragma once

#include <cstdint>

#include "common.hpp"

namespace kernel::core::syscall::handlers {
// ipc.cpp
std::int64_t ipc_call(const Frame& frame) noexcept;
std::int64_t ipc_reply_recv(const Frame& frame) noexcept;
std::int64_t ipc_send(const Frame& frame) noexcept;
std::int64_t ipc_try_send(const Frame& frame) noexcept;
std::int64_t ipc_recv(const Frame& frame) noexcept;
std::int64_t ipc_try_recv(const Frame& frame) noexcept;
std::int64_t ipc_reply(const Frame& frame) noexcept;
std::int64_t ipc_save_reply(Frame& frame) noexcept;
std::int64_t ipc_signal(const Frame& frame) noexcept;
std::int64_t ipc_wait(const Frame& frame) noexcept;
std::int64_t ipc_poll(const Frame& frame) noexcept;
std::int64_t ipc_set_buffer(const Frame& frame) noexcept;

// cap.cpp
std::int64_t cap_create(const Frame& frame) noexcept;
std::int64_t cap_mint(const Frame& frame) noexcept;
std::int64_t cap_copy(const Frame& frame) noexcept;
std::int64_t cap_move(const Frame& frame) noexcept;
std::int64_t cap_delete(const Frame& frame) noexcept;
std::int64_t cap_revoke(const Frame& frame) noexcept;

// memory.cpp
std::int64_t mem_allocate(const Frame& frame) noexcept;
std::int64_t mem_protect(Frame& frame) noexcept;
std::int64_t mem_unmap(const Frame& frame) noexcept;
std::int64_t mem_map_object(const Frame& frame) noexcept;
std::int64_t mem_derive_object(const Frame& frame) noexcept;
std::int64_t mem_resize_object(Frame& frame) noexcept;
std::int64_t mem_translate_object(Frame& frame) noexcept;
std::int64_t mem_info(Frame& frame) noexcept;

// device.cpp
std::int64_t dev_irq_bind(const Frame& frame) noexcept;
std::int64_t dev_irq_ack(const Frame& frame) noexcept;
std::int64_t dev_mmio_map(const Frame& frame) noexcept;
std::int64_t dev_mmio_derive(const Frame& frame) noexcept;
std::int64_t dev_dma_alloc(const Frame& frame) noexcept;
std::int64_t dev_dma_free(const Frame& frame) noexcept;
std::int64_t dev_domain_create(const Frame& frame) noexcept;
std::int64_t dev_domain_attach(const Frame& frame) noexcept;
std::int64_t dev_domain_detach(const Frame& frame) noexcept;
std::int64_t dev_domain_map(const Frame& frame) noexcept;
std::int64_t dev_domain_unmap(const Frame& frame) noexcept;
std::int64_t dev_irq_create_msi(const Frame& frame) noexcept;
std::int64_t dev_memory_create(const Frame& frame) noexcept;
std::int64_t dev_irq_move(const Frame& frame) noexcept;
std::int64_t dev_irq_move_done(const Frame& frame) noexcept;
std::int64_t dev_irq_create_gsi(const Frame& frame) noexcept;
std::int64_t dev_domain_flush(const Frame& frame) noexcept;
std::int64_t dev_ioport_derive(const Frame& frame) noexcept;
std::int64_t dev_ioport_read(const Frame& frame) noexcept;
std::int64_t dev_ioport_write(const Frame& frame) noexcept;

// process.cpp
std::int64_t proc_create(const Frame& frame) noexcept;
std::int64_t proc_fork(const Frame& frame) noexcept;
std::int64_t proc_exit(Frame& frame) noexcept;
std::int64_t proc_wait(const Frame& frame) noexcept;
std::int64_t proc_id(const Frame& frame) noexcept;
std::int64_t proc_grant(const Frame& frame) noexcept;
std::int64_t proc_fork_here(const Frame& frame) noexcept;

// thread.cpp
std::int64_t thread_spawn(const Frame& frame) noexcept;
std::int64_t thread_exit(Frame& frame) noexcept;
std::int64_t thread_configure(Frame& frame) noexcept;
std::int64_t thread_yield(Frame& frame) noexcept;
std::int64_t thread_id(Frame& frame) noexcept;
std::int64_t thread_stats(const Frame& frame) noexcept;
std::int64_t thread_cpus(Frame& frame) noexcept;
std::int64_t thread_set_priority(Frame& frame) noexcept;

// system.cpp: the Time, Arch and Debug families.
std::int64_t time_now(Frame& frame) noexcept;
std::int64_t time_sleep(const Frame& frame) noexcept;
std::int64_t arch_set_fs_base(const Frame& frame) noexcept;
std::int64_t arch_get_fs_base(const Frame& frame) noexcept;
std::int64_t arch_set_gs_base(const Frame& frame) noexcept;
std::int64_t arch_get_gs_base(const Frame& frame) noexcept;
std::int64_t arch_enable_amx(Frame& frame) noexcept;
std::int64_t debug_log(const Frame& frame) noexcept;

// dispatch.cpp: what a number nothing answers to gets.
std::int64_t not_implemented(Frame& frame) noexcept;
}  // namespace kernel::core::syscall::handlers
