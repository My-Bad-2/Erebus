// The IOMMU from user code. The root task, which this image is, finds the IOMMU's capability in its
// boot information, makes DMA domains with it, and maps VM objects into them. A device doing DMA
// is pci.cpp's business; this is the calls, and the rights and rules around them. Without an
// IOMMU the capability is null, and these skip.
#include <cstdint>

#include "rt/runtime.hpp"
#include "support.hpp"

namespace user::testing {
namespace {
using sys::CapId;
using sys::CapRights;
using sys::Error;
using sys::NULL_CAP;

constexpr std::size_t PAGE = 4096;
constexpr std::uint64_t IOVA = 0x200000;

// The host bridge, which q35 has at 00:00.0, and a function on a segment no IOMMU covers. The
// kernel does not look on the bus whether a function is there: that is a PCI driver's business.
constexpr std::uint64_t HOST_BRIDGE = sys::dev::pci_function(0, 0, 0, 0);
constexpr std::uint64_t NOWHERE = sys::dev::pci_function(0x7FFF, 0, 0, 0);

[[nodiscard]] CapId iommu() noexcept {
  const sys::BootInfo* const info = rt::boot_info();
  return info != nullptr ? info->iommu : NULL_CAP;
}

#define REQUIRE_IOMMU()                     \
  if (iommu().is_null()) {                  \
    KTEST_SKIP("no IOMMU translating DMA"); \
  }
}  // namespace

// What is mapped stays mapped until unmapped, never twice, and only inside the object; once a
// mapping is gone its IOVAs are free again.
KTEST(Iommu, a_domain_maps_pages_of_an_object) {
  REQUIRE_IOMMU();

  const auto domain = sys::dev::domain_create(iommu());
  const auto object = sys::cap::create_vmo(4 * PAGE);
  KREQUIRE_OK(domain);
  KREQUIRE_OK(object);

  KEXPECT_OK(sys::dev::domain_map(*domain, *object, 0, 4, IOVA, true));
  KEXPECT_ERROR(sys::dev::domain_map(*domain, *object, 0, 1, IOVA + PAGE, false),
                Error::AlreadyMapped);
  KEXPECT_ERROR(sys::dev::domain_map(*domain, *object, 0, 1, IOVA + 16 * PAGE + 1, false),
                Error::InvalidAlignment);
  KEXPECT_ERROR(sys::dev::domain_map(*domain, *object, 3, 2, IOVA + 16 * PAGE, false),
                Error::OutOfBounds);
  KEXPECT_ERROR(sys::dev::domain_map(*domain, *object, 0, 0, IOVA + 16 * PAGE, false),
                Error::InvalidArgument);

  KEXPECT_OK(sys::dev::domain_unmap(*domain, IOVA));
  KEXPECT_ERROR(sys::dev::domain_unmap(*domain, IOVA), Error::NotFound);
  KEXPECT_OK(sys::dev::domain_map(*domain, *object, 1, 2, IOVA, false));

  // The object can go while it is mapped: the domain keeps its frames, and lets go of them when
  // the mapping or the domain goes.
  KEXPECT_OK(sys::cap::remove(NULL_CAP, *object));
  KEXPECT_OK(sys::dev::domain_unmap(*domain, IOVA));
  KEXPECT_OK(sys::cap::remove(NULL_CAP, *domain));
}

// Functions are attached by whoever holds the IOMMU, one domain at a time, and only those an
// IOMMU covers.
KTEST(Iommu, functions_are_attached_by_the_iommu_holder) {
  REQUIRE_IOMMU();

  const auto domain = sys::dev::domain_create(iommu());
  const auto other = sys::dev::domain_create(iommu());
  KREQUIRE_OK(domain);
  KREQUIRE_OK(other);

  KEXPECT_ERROR(sys::dev::domain_attach(*domain, iommu(), NOWHERE), Error::NotFound);
  KEXPECT_ERROR(sys::dev::domain_attach(*domain, iommu(), std::uint64_t{1} << 32),
                Error::InvalidArgument);
  KEXPECT_ERROR(sys::dev::domain_detach(*domain, iommu(), HOST_BRIDGE), Error::NotFound);

  KEXPECT_OK(sys::dev::domain_attach(*domain, iommu(), HOST_BRIDGE));
  KEXPECT_ERROR(sys::dev::domain_attach(*other, iommu(), HOST_BRIDGE), Error::InvalidState);
  KEXPECT_OK(sys::dev::domain_detach(*domain, iommu(), HOST_BRIDGE));

  // Gone with its domain, too: the next domain can have it.
  KEXPECT_OK(sys::dev::domain_attach(*domain, iommu(), HOST_BRIDGE));
  KEXPECT_OK(sys::cap::remove(NULL_CAP, *domain));
  KEXPECT_OK(sys::dev::domain_attach(*other, iommu(), HOST_BRIDGE));
  KEXPECT_OK(sys::cap::remove(NULL_CAP, *other));
}

// Every call takes the rights it says: Manage on the IOMMU to make domains and attach, Manage on
// the domain to be attached to, Write on it to map, and on the object Read and Manage (a device
// learns where its memory is), and Write for a mapping the device may write.
KTEST(Iommu, each_call_takes_its_rights) {
  REQUIRE_IOMMU();

  const auto weak_iommu = sys::cap::copy(NULL_CAP, iommu(), NULL_CAP, CapRights::Read);
  const auto domain = sys::dev::domain_create(iommu());
  const auto object = sys::cap::create_vmo(PAGE);
  KREQUIRE_OK(weak_iommu);
  KREQUIRE_OK(domain);
  KREQUIRE_OK(object);

  KEXPECT_ERROR(sys::dev::domain_create(*weak_iommu), Error::AccessDenied);
  KEXPECT_ERROR(sys::dev::domain_attach(*domain, *weak_iommu, HOST_BRIDGE), Error::AccessDenied);

  const auto read_only_domain = sys::cap::copy(NULL_CAP, *domain, NULL_CAP, CapRights::Read);
  const auto unmanaged_object =
      sys::cap::copy(NULL_CAP, *object, NULL_CAP, CapRights::Read | CapRights::Write);
  const auto read_only_object =
      sys::cap::copy(NULL_CAP, *object, NULL_CAP, CapRights::Read | CapRights::Manage);
  KREQUIRE_OK(read_only_domain);
  KREQUIRE_OK(unmanaged_object);
  KREQUIRE_OK(read_only_object);

  KEXPECT_ERROR(sys::dev::domain_map(*read_only_domain, *object, 0, 1, IOVA, false),
                Error::AccessDenied);
  KEXPECT_ERROR(sys::dev::domain_attach(*read_only_domain, iommu(), HOST_BRIDGE),
                Error::AccessDenied);
  KEXPECT_ERROR(sys::dev::domain_map(*domain, *unmanaged_object, 0, 1, IOVA, false),
                Error::AccessDenied);
  KEXPECT_ERROR(sys::dev::domain_map(*domain, *read_only_object, 0, 1, IOVA, true),
                Error::AccessDenied);
  KEXPECT_OK(sys::dev::domain_map(*domain, *read_only_object, 0, 1, IOVA, false));

  for (const CapId cap :
       {*weak_iommu, *read_only_domain, *unmanaged_object, *read_only_object, *object, *domain}) {
    KEXPECT_OK(sys::cap::remove(NULL_CAP, cap));
  }
}
}  // namespace user::testing
