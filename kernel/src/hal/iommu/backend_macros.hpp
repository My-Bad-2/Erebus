#pragma once

#define EREBUS_IOMMU_BACKEND_DECLS                                                             \
  [[nodiscard]] bool initialize(Status& status) noexcept;                                      \
  [[nodiscard]] std::span<const ReservedRegion> reserved() noexcept;                           \
  [[nodiscard]] bool enable_dma() noexcept;                                                    \
  [[nodiscard]] bool is_covered(Source source) noexcept;                                       \
  [[nodiscard]] memory::vmm::IoPteFormat format(bool first_stage) noexcept;                    \
  [[nodiscard]] std::uint8_t levels(bool first_stage) noexcept;                                \
  [[nodiscard]] std::uint64_t iova_limit(bool first_stage) noexcept;                           \
  [[nodiscard]] bool coherent() noexcept;                                                      \
  [[nodiscard]] std::uint32_t max_domains() noexcept;                                          \
  [[nodiscard]] std::expected<void, Error> attach(Domain& domain, Source source,               \
                                                  const AttachOptions& options) noexcept;      \
  [[nodiscard]] std::expected<void, Error> detach(Domain& domain, Source source,               \
                                                  std::uint32_t pasid) noexcept;               \
  void flush_domain(Domain& domain) noexcept;                                                  \
  void flush_range(Domain& domain, std::uint64_t iova, std::size_t bytes) noexcept;            \
  void after_map(Domain& domain) noexcept;                                                     \
  [[nodiscard]] std::expected<IoApicRoute, Error> remap_ioapic(std::uint8_t ioapic_id,         \
                                                               const Interrupt& irq) noexcept; \
  [[nodiscard]] std::expected<MsiRoute, Error> remap_msi(Source source, const Interrupt& irq,  \
                                                         std::uint32_t count) noexcept;        \
  [[nodiscard]] std::expected<void, Error> retarget(Remapped handle,                           \
                                                    const Interrupt& irq) noexcept;            \
  void release(Remapped handle) noexcept;                                                      \
  void poll_faults() noexcept;                                                                 \
  [[nodiscard]] bool enable_fault_interrupts(std::uint32_t destination,                        \
                                             std::uint8_t vector) noexcept;
