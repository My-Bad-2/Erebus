#include "service.hpp"

#include <string.h>
#include <uacpi/acpi.h>
#include <uacpi/event.h>
#include <uacpi/namespace.h>
#include <uacpi/notify.h>
#include <uacpi/resources.h>
#include <uacpi/sleep.h>
#include <uacpi/status.h>
#include <uacpi/tables.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <maths.hpp>
#include <string_view>

#include "rt/pci.hpp"
#include "sys/syscalls.hpp"

namespace user::acpi {
namespace {
void copy_cstr(char* dest, std::size_t dest_cap, std::string_view src) noexcept {
  if (dest_cap == 0) {
    return;
  }

  const std::size_t n = std::min(src.size(), dest_cap - 1);
  if (n > 0) {
    ulib::memcpy(dest, src.data(), n);
  }

  dest[n] = '\0';
}

void populate_device_info(uacpi_namespace_node* node, rt::acpi::DeviceInfo& out) noexcept {
  out = rt::acpi::DeviceInfo{};

  const uacpi_char* path = uacpi_namespace_node_generate_absolute_path(node);
  if (path) {
    copy_cstr(out.path, sizeof(out.path), path);
    uacpi_free_absolute_path(path);
  }

  uacpi_namespace_node_info* info = nullptr;
  if (uacpi_get_namespace_node_info(node, &info) == UACPI_STATUS_OK && info != nullptr) {
    if ((info->flags & UACPI_NS_NODE_INFO_HAS_HID) != 0 && info->hid.value != nullptr) {
      out.has_hid = 1;
      copy_cstr(out.hid, sizeof(out.hid), info->hid.value);
    }

    if ((info->flags & UACPI_NS_NODE_INFO_HAS_UID) != 0 && info->uid.value != nullptr) {
      out.has_uid = 1;
      copy_cstr(out.uid, sizeof(out.uid), info->uid.value);
    }

    if ((info->flags & UACPI_NS_NODE_INFO_HAS_ADR) != 0) {
      out.has_adr = 1;
      out.adr = info->adr;
    }

    uacpi_free_namespace_node_info(info);
  }

  // https://uefi.org/specs/ACPI/6.6/06_Device_Configuration.html#sta-device-status
  uacpi_u32 sta = 0x0F;
  if (uacpi_eval_sta(node, &sta) == UACPI_STATUS_OK) {
    out.sta = sta;
  } else {
    out.sta = 0x0F;
  }
}

// Finds the PCI root bridge node (PNP0A08 / PNP0A03) matching (segment, bus).
struct RootBridgeQuery {
  std::uint16_t segment{0};
  std::uint8_t bus{0};
  uacpi_namespace_node* match{nullptr};
};

uacpi_iteration_decision find_root_bridge_cb(void* user, uacpi_namespace_node* node,
                                             uacpi_u32) noexcept {
  auto* q = static_cast<RootBridgeQuery*>(user);
  uacpi_u64 seg = 0;
  uacpi_u64 bbn = 0;
  (void)uacpi_eval_simple_integer(node, "_SEG", &seg);
  (void)uacpi_eval_simple_integer(node, "_BBN", &bbn);

  if (seg == q->segment && bbn == q->bus) {
    q->match = node;
    return UACPI_ITERATION_DECISION_BREAK;
  }

  return UACPI_ITERATION_DECISION_CONTINUE;
}

// Extracts the IRQ entry matching `target_index` (or fallback index 0) from a Link Device's _CRS.
struct LinkIrqResult {
  uacpi_u32 target_index{0};
  rt::acpi::RouteIrqReply reply{};
  bool found{false};
};

uacpi_iteration_decision link_crs_cb(void* user, uacpi_resource* res) noexcept {
  auto* out = static_cast<LinkIrqResult*>(user);
  if (res->type == UACPI_RESOURCE_TYPE_IRQ && res->irq.num_irqs > 0) {
    const uacpi_u8 idx =
        out->target_index < res->irq.num_irqs ? static_cast<uacpi_u8>(out->target_index) : 0;
    const uacpi_u32 gsi = res->irq.irqs[idx];
    if (gsi != 0) {
      out->reply.gsi = gsi;
      out->reply.level_triggered = (res->irq.triggering == UACPI_TRIGGERING_LEVEL) ? 1 : 0;
      out->reply.active_low = (res->irq.polarity == UACPI_POLARITY_ACTIVE_LOW) ? 1 : 0;
      out->reply.shared = (res->irq.sharing == UACPI_SHARED) ? 1 : 0;
      out->found = true;
      return UACPI_ITERATION_DECISION_BREAK;
    }
  }

  if (res->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ && res->extended_irq.num_irqs > 0) {
    const uacpi_u8 idx = out->target_index < res->extended_irq.num_irqs
                             ? static_cast<uacpi_u8>(out->target_index)
                             : 0;
    const uacpi_u32 gsi = res->extended_irq.irqs[idx];
    if (gsi != 0) {
      out->reply.gsi = gsi;
      out->reply.level_triggered = (res->extended_irq.triggering == UACPI_TRIGGERING_LEVEL) ? 1 : 0;
      out->reply.active_low = (res->extended_irq.polarity == UACPI_POLARITY_ACTIVE_LOW) ? 1 : 0;
      out->reply.shared = (res->extended_irq.sharing == UACPI_SHARED) ? 1 : 0;
      out->found = true;
      return UACPI_ITERATION_DECISION_BREAK;
    }
  }

  return UACPI_ITERATION_DECISION_CONTINUE;
}

[[nodiscard]] bool activate_link_from_prs(uacpi_namespace_node* link_node,
                                          uacpi_u32 target_index) noexcept {
  uacpi_resources* prs = nullptr;
  if (uacpi_get_possible_resources(link_node, &prs) != UACPI_STATUS_OK || prs == nullptr) {
    return false;
  }

  struct PrsPick {
    uacpi_u32 target_index{0};
    alignas(uacpi_resource) std::byte buf[sizeof(uacpi_resource) * 2 + 16]{};
    uacpi_size first_bytes{0};
    bool picked{false};
  } pick{.target_index = target_index};

  (void)uacpi_for_each_resource(
      prs,
      [](void* user, uacpi_resource* res) noexcept -> uacpi_iteration_decision {
        auto* p = static_cast<PrsPick*>(user);
        auto* dst = reinterpret_cast<uacpi_resource*>(p->buf);

        if (res->type == UACPI_RESOURCE_TYPE_IRQ && res->irq.num_irqs > 0) {
          const uacpi_u8 idx =
              p->target_index < res->irq.num_irqs ? static_cast<uacpi_u8>(p->target_index) : 0;
          uacpi_u8 irq_num = res->irq.irqs[idx];
          if (irq_num == 0) {
            for (uacpi_u8 i = 0; i < res->irq.num_irqs; ++i) {
              if (res->irq.irqs[i] != 0) {
                irq_num = res->irq.irqs[i];
                break;
              }
            }
          }

          if (irq_num == 0) {
            return UACPI_ITERATION_DECISION_CONTINUE;
          }

          dst->type = UACPI_RESOURCE_TYPE_IRQ;
          dst->irq = res->irq;
          dst->irq.num_irqs = 1;
          dst->irq.irqs[0] = irq_num;
          constexpr std::size_t raw = offsetof(uacpi_resource, irq.irqs) + sizeof(uacpi_u8);
          dst->length = static_cast<uacpi_u32>(ulib::maths::align_up(raw, alignof(uacpi_resource)));
          p->first_bytes = dst->length;
          p->picked = true;
          return UACPI_ITERATION_DECISION_BREAK;
        }

        if (res->type == UACPI_RESOURCE_TYPE_EXTENDED_IRQ && res->extended_irq.num_irqs > 0) {
          const uacpi_u8 idx = p->target_index < res->extended_irq.num_irqs
                                   ? static_cast<uacpi_u8>(p->target_index)
                                   : 0;
          uacpi_u32 gsi = res->extended_irq.irqs[idx];
          if (gsi == 0) {
            for (uacpi_u8 i = 0; i < res->extended_irq.num_irqs; ++i) {
              if (res->extended_irq.irqs[i] != 0) {
                gsi = res->extended_irq.irqs[i];
                break;
              }
            }
          }

          if (gsi == 0) {
            return UACPI_ITERATION_DECISION_CONTINUE;
          }

          dst->type = UACPI_RESOURCE_TYPE_EXTENDED_IRQ;
          dst->extended_irq = res->extended_irq;
          dst->extended_irq.source = {};
          dst->extended_irq.num_irqs = 1;
          dst->extended_irq.irqs[0] = gsi;
          constexpr std::size_t raw =
              offsetof(uacpi_resource, extended_irq.irqs) + sizeof(uacpi_u32);
          dst->length = static_cast<uacpi_u32>(ulib::maths::align_up(raw, alignof(uacpi_resource)));
          p->first_bytes = dst->length;
          p->picked = true;
          return UACPI_ITERATION_DECISION_BREAK;
        }

        return UACPI_ITERATION_DECISION_CONTINUE;
      },
      &pick);

  uacpi_free_resources(prs);
  if (!pick.picked) {
    return false;
  }

  auto* first = reinterpret_cast<uacpi_resource*>(pick.buf);
  auto* end = reinterpret_cast<uacpi_resource*>(pick.buf + pick.first_bytes);
  end->type = UACPI_RESOURCE_TYPE_END_TAG;
  end->length = static_cast<uacpi_u32>(
      ulib::maths::align_up(offsetof(uacpi_resource, irq), alignof(uacpi_resource)));

  uacpi_resources srs{
      .length = pick.first_bytes + end->length,
      .entries = first,
  };
  return uacpi_set_resources(link_node, &srs) == UACPI_STATUS_OK;
}

// Decodes _CRS resources into paginated ResourceReply entries.
struct ResourceCollector {
  std::uint32_t start_index{0};
  rt::acpi::ResourceReply reply{};

  void emit(const rt::acpi::Resource& r) noexcept {
    const std::uint32_t idx = reply.total++;
    if (idx >= start_index && reply.count < rt::acpi::MAX_RESOURCES_PER_REPLY) {
      reply.items[reply.count++] = r;
    }
  }
};

uacpi_iteration_decision collect_resource_cb(void* user, uacpi_resource* res) noexcept {
  auto* c = static_cast<ResourceCollector*>(user);
  using rt::acpi::Resource;
  using rt::acpi::ResourceKind;

  switch (res->type) {
    case UACPI_RESOURCE_TYPE_IO: {
      const Resource resource{
          .kind = ResourceKind::IoPort,
          .base = res->io.minimum,
          .length = res->io.length,
      };

      c->emit(resource);
      break;
    }

    case UACPI_RESOURCE_TYPE_FIXED_IO: {
      const Resource resource{
          .kind = ResourceKind::IoPort,
          .base = res->fixed_io.address,
          .length = res->fixed_io.length,
      };

      c->emit(resource);
      break;
    }

    case UACPI_RESOURCE_TYPE_MEMORY24: {
      const Resource resource{
          .kind = ResourceKind::Mmio,
          .flags = res->memory24.write_status != 0 ? std::uint8_t{1} : std::uint8_t{0},
          .base = static_cast<std::uint64_t>(res->memory24.minimum) << 8,
          .length = static_cast<std::uint64_t>(res->memory24.length) << 8,
      };

      c->emit(resource);
      break;
    }

    case UACPI_RESOURCE_TYPE_MEMORY32: {
      const Resource resource{
          .kind = ResourceKind::Mmio,
          .flags = res->memory32.write_status != 0 ? std::uint8_t{1} : std::uint8_t{0},
          .base = res->memory32.minimum,
          .length = res->memory32.length,
      };

      c->emit(resource);
      break;
    }

    case UACPI_RESOURCE_TYPE_FIXED_MEMORY32: {
      const Resource resource{
          .kind = ResourceKind::Mmio,
          .flags = res->fixed_memory32.write_status != 0 ? std::uint8_t{1} : std::uint8_t{0},
          .base = res->fixed_memory32.address,
          .length = res->fixed_memory32.length,
      };

      c->emit(resource);
      break;
    }

    case UACPI_RESOURCE_TYPE_ADDRESS16: {
      if (res->address16.common.type == UACPI_RANGE_MEMORY ||
          res->address16.common.type == UACPI_RANGE_IO) {
        auto base = ulib::maths::checked_add<std::uint64_t>(res->address16.minimum,
                                                            res->address16.translation_offset);
        if (base) {
          const bool writable = res->address16.common.type == UACPI_RANGE_MEMORY &&
                                res->address16.common.attribute.memory.write_status != 0;
          const Resource resource{
              .kind = res->address16.common.type == UACPI_RANGE_MEMORY ? ResourceKind::Mmio
                                                                       : ResourceKind::IoPort,
              .flags = writable ? std::uint8_t{1} : std::uint8_t{0},
              .base = *base,
              .length = res->address16.address_length,
          };

          c->emit(resource);
        }
      }
      break;
    }

    case UACPI_RESOURCE_TYPE_ADDRESS32: {
      if (res->address32.common.type == UACPI_RANGE_MEMORY ||
          res->address32.common.type == UACPI_RANGE_IO) {
        auto base = ulib::maths::checked_add<std::uint64_t>(res->address32.minimum,
                                                            res->address32.translation_offset);

        if (base) {
          const bool writable = res->address32.common.type == UACPI_RANGE_MEMORY &&
                                res->address32.common.attribute.memory.write_status != 0;
          const Resource resource{
              .kind = res->address32.common.type == UACPI_RANGE_MEMORY ? ResourceKind::Mmio
                                                                       : ResourceKind::IoPort,
              .flags = writable ? std::uint8_t{1} : std::uint8_t{0},
              .base = *base,
              .length = res->address32.address_length,
          };

          c->emit(resource);
        }
      }

      break;
    }

    case UACPI_RESOURCE_TYPE_ADDRESS64: {
      if (res->address64.common.type == UACPI_RANGE_MEMORY ||
          res->address64.common.type == UACPI_RANGE_IO) {
        auto base = ulib::maths::checked_add<std::uint64_t>(res->address64.minimum,
                                                            res->address64.translation_offset);
        if (base) {
          const bool writable = res->address64.common.type == UACPI_RANGE_MEMORY &&
                                res->address64.common.attribute.memory.write_status != 0;
          const Resource resource{
              .kind = res->address64.common.type == UACPI_RANGE_MEMORY ? ResourceKind::Mmio
                                                                       : ResourceKind::IoPort,
              .flags = writable ? std::uint8_t{1} : std::uint8_t{0},
              .base = *base,
              .length = res->address64.address_length,
          };

          c->emit(resource);
        }
      }

      break;
    }

    case UACPI_RESOURCE_TYPE_ADDRESS64_EXTENDED: {
      if (res->address64_extended.common.type == UACPI_RANGE_MEMORY ||
          res->address64_extended.common.type == UACPI_RANGE_IO) {
        auto base = ulib::maths::checked_add<std::uint64_t>(
            res->address64_extended.minimum, res->address64_extended.translation_offset);
        if (base) {
          const bool writable = res->address64_extended.common.type == UACPI_RANGE_MEMORY &&
                                res->address64_extended.common.attribute.memory.write_status != 0;

          const Resource resource{
              .kind = res->address64_extended.common.type == UACPI_RANGE_MEMORY
                          ? ResourceKind::Mmio
                          : ResourceKind::IoPort,
              .flags = writable ? std::uint8_t{1} : std::uint8_t{0},
              .base = *base,
              .length = res->address64_extended.address_length,
          };

          c->emit(resource);
        }
      }

      break;
    }

    case UACPI_RESOURCE_TYPE_IRQ: {
      for (uacpi_u8 i = 0; i < res->irq.num_irqs; ++i) {
        std::uint8_t f = 0;
        if (res->irq.triggering == UACPI_TRIGGERING_LEVEL) {
          f |= 1u << 0;
        }

        if (res->irq.polarity == UACPI_POLARITY_ACTIVE_LOW) {
          f |= 1u << 1;
        }

        if (res->irq.sharing == UACPI_SHARED) {
          f |= 1u << 2;
        }

        const Resource resource{
            .kind = ResourceKind::Irq,
            .flags = f,
            .base = res->irq.irqs[i],
            .length = 1,
        };

        c->emit(resource);
      }

      break;
    }

    case UACPI_RESOURCE_TYPE_EXTENDED_IRQ: {
      for (uacpi_u8 i = 0; i < res->extended_irq.num_irqs; ++i) {
        std::uint8_t f = 0;
        if (res->extended_irq.triggering == UACPI_TRIGGERING_LEVEL) {
          f |= 1u << 0;
        }

        if (res->extended_irq.polarity == UACPI_POLARITY_ACTIVE_LOW) {
          f |= 1u << 1;
        }

        if (res->extended_irq.sharing == UACPI_SHARED) {
          f |= 1u << 2;
        }

        const Resource resource{
            .kind = ResourceKind::Irq,
            .flags = f,
            .base = res->extended_irq.irqs[i],
            .length = 1,
        };

        c->emit(resource);
      }

      break;
    }

    default:
      break;
  }

  return UACPI_ITERATION_DECISION_CONTINUE;
}
}  // namespace

void AcpiService::destroy_subscriber(Subscriber& s) noexcept {
  if (!s.power_cap.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, s.power_cap);
    s.power_cap = sys::NULL_CAP;
  }
  if (!s.sleep_cap.is_null()) {
    (void)sys::cap::remove(sys::NULL_CAP, s.sleep_cap);
    s.sleep_cap = sys::NULL_CAP;
  }
}

AcpiService::~AcpiService() noexcept {
  if (m_fixed_events_installed) {
    (void)uacpi_uninstall_fixed_event_handler(UACPI_FIXED_EVENT_POWER_BUTTON);
    (void)uacpi_uninstall_fixed_event_handler(UACPI_FIXED_EVENT_SLEEP_BUTTON);
    m_fixed_events_installed = false;
  }

  for (uacpi_namespace_node* node : m_power_button_nodes.view()) {
    (void)uacpi_uninstall_notify_handler(node, &AcpiService::on_power_button_notify);
  }

  m_power_button_nodes.clear();

  for (uacpi_namespace_node* node : m_sleep_button_nodes.view()) {
    (void)uacpi_uninstall_notify_handler(node, &AcpiService::on_sleep_button_notify);
  }

  m_sleep_button_nodes.clear();

  rt::LockGuard guard{m_sub_lock};
  for (Subscriber& s : m_subscribers.view()) {
    destroy_subscriber(s);
  }

  m_subscribers.clear();
}

void AcpiService::install_event_handlers() noexcept {
  uacpi_bool reduced = UACPI_FALSE;
  (void)uacpi_is_platform_reduced_hardware(&reduced);

  if (!reduced && !m_fixed_events_installed) {
    (void)uacpi_install_fixed_event_handler(UACPI_FIXED_EVENT_POWER_BUTTON,
                                            &AcpiService::on_power_button, this);
    (void)uacpi_install_fixed_event_handler(UACPI_FIXED_EVENT_SLEEP_BUTTON,
                                            &AcpiService::on_sleep_button, this);
    m_fixed_events_installed = true;
  }

  // Register Control-Method Power Button (PNP0C0C) and Sleep Button (PNP0C0E) notify handlers.
  struct NotifyInstallCtx {
    AcpiService* svc;
    uacpi_notify_handler fn;
    ulib::Vector<uacpi_namespace_node*>* nodes;
  };

  const auto install_cb = [](void* user, uacpi_namespace_node* node,
                             uacpi_u32) noexcept -> uacpi_iteration_decision {
    auto* c = static_cast<NotifyInstallCtx*>(user);
    if (uacpi_install_notify_handler(node, c->fn, c->svc) == UACPI_STATUS_OK) {
      if (!c->nodes->push_back(node)) {
        (void)uacpi_uninstall_notify_handler(node, c->fn);
      }
    }

    return UACPI_ITERATION_DECISION_CONTINUE;
  };

  if (m_power_button_nodes.empty()) {
    NotifyInstallCtx ctx{
        .svc = this,
        .fn = &AcpiService::on_power_button_notify,
        .nodes = &m_power_button_nodes,
    };
    (void)uacpi_find_devices("PNP0C0C", install_cb, &ctx);
  }

  if (m_sleep_button_nodes.empty()) {
    NotifyInstallCtx ctx{
        .svc = this,
        .fn = &AcpiService::on_sleep_button_notify,
        .nodes = &m_sleep_button_nodes,
    };
    (void)uacpi_find_devices("PNP0C0E", install_cb, &ctx);
  }
}

uacpi_interrupt_ret AcpiService::on_power_button(uacpi_handle ctx) noexcept {
  static_cast<AcpiService*>(ctx)->notify_event(rt::acpi::EVENT_POWER_BUTTON);
  return UACPI_INTERRUPT_HANDLED;
}

uacpi_interrupt_ret AcpiService::on_sleep_button(uacpi_handle ctx) noexcept {
  static_cast<AcpiService*>(ctx)->notify_event(rt::acpi::EVENT_SLEEP_BUTTON);
  return UACPI_INTERRUPT_HANDLED;
}

uacpi_status AcpiService::on_power_button_notify(uacpi_handle ctx, uacpi_namespace_node*,
                                                 uacpi_u64 value) noexcept {
  if (value == 0x80) {
    static_cast<AcpiService*>(ctx)->notify_event(rt::acpi::EVENT_POWER_BUTTON);
  }

  return UACPI_STATUS_OK;
}

uacpi_status AcpiService::on_sleep_button_notify(uacpi_handle ctx, uacpi_namespace_node*,
                                                 uacpi_u64 value) noexcept {
  if (value == 0x80) {
    static_cast<AcpiService*>(ctx)->notify_event(rt::acpi::EVENT_SLEEP_BUTTON);
  }

  return UACPI_STATUS_OK;
}

void AcpiService::notify_event(std::uint64_t event_bit) noexcept {
  rt::LockGuard guard{m_sub_lock};
  std::size_t i = 0;
  while (i < m_subscribers.size()) {
    Subscriber& s = m_subscribers[i];
    if ((s.mask & event_bit) == 0) {
      ++i;
      continue;
    }

    sys::CapId target = (event_bit == rt::acpi::EVENT_POWER_BUTTON) ? s.power_cap : s.sleep_cap;
    if (target.is_null() || !sys::ipc::signal(target)) {
      destroy_subscriber(s);
      m_subscribers.swap_erase(m_subscribers.begin() + i);
      continue;
    }

    ++i;
  }
}

rt::rpc::Reply AcpiService::handle(const rt::rpc::Reader& req) noexcept {
  using rt::acpi::Op;

  const auto op = static_cast<Op>(req.label());
  if (op != Op::SubscribeEvents) {
    req.release_caps(0);
  }

  switch (op) {
    case Op::GetInfo:
      return handle_get_info();
    case Op::RoutePciIrq:
      return handle_route_pci_irq(req);
    case Op::ListDevices:
      return handle_list_devices(req);
    case Op::FindDeviceByHid:
      return handle_find_by_hid(req);
    case Op::GetDeviceResources:
      return handle_get_resources(req);
    case Op::EvalInteger:
      return handle_eval_integer(req);
    case Op::SetPowerState:
      return handle_set_power_state(req);
    case Op::SubscribeEvents:
      return handle_subscribe(req);
    case Op::UnsubscribeEvents:
      return handle_unsubscribe(req);
    case Op::GetTable:
      return handle_get_table(req);
    default:
      return rt::rpc::Reply::error(sys::Error::NotImplemented);
  }
}

rt::rpc::Reply AcpiService::handle_get_info() noexcept {
  acpi_fadt* fadt = nullptr;
  if (uacpi_table_fadt(&fadt) != UACPI_STATUS_OK || fadt == nullptr) {
    return rt::rpc::Reply::error(sys::Error::NotFound);
  }

  rt::acpi::AcpiInfo out{};
  out.fadt_revision = fadt->hdr.revision;
  out.hardware_reduced = (fadt->flags & ACPI_HW_REDUCED_ACPI) != 0 ? 1 : 0;
  out.has_pm_timer = fadt->pm_tmr_len >= 4 ? 1 : 0;
  out.sci_gsi = fadt->sci_int;

  copy_cstr(out.oem_id, sizeof(out.oem_id), std::string_view{fadt->hdr.oemid, 6});
  copy_cstr(out.oem_table_id, sizeof(out.oem_table_id),
            std::string_view{fadt->hdr.oem_table_id, 8});

  return rt::rpc::Reply::ok(out);
}

rt::rpc::Reply AcpiService::handle_route_pci_irq(const rt::rpc::Reader& req) noexcept {
  const auto args = req.read<rt::acpi::RouteIrqReq>();
  if (!args || args->device >= 32 || args->pin >= 4) {
    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  // Locate matching PCIe (PNP0A08) or PCI (PNP0A03) root bridge in a single pass.
  static constexpr const uacpi_char* BRIDGE_HIDS[] = {"PNP0A08", "PNP0A03", nullptr};
  RootBridgeQuery query{.segment = args->segment, .bus = args->bus};
  (void)uacpi_find_devices_at(uacpi_namespace_root(), BRIDGE_HIDS, &find_root_bridge_cb, &query);

  uacpi_pci_routing_table* prt = nullptr;
  if (query.match != nullptr) {
    if (uacpi_get_pci_routing_table(query.match, &prt) != UACPI_STATUS_OK) {
      prt = nullptr;
    }
  }

  // Fallback for non-root buses whose AML PCI-to-PCI bridge carries its own _PRT + _BBN.
  if (prt == nullptr) {
    struct LocalPrtCtx {
      std::uint8_t bus;
      uacpi_pci_routing_table* prt{nullptr};
    } local{.bus = args->bus};

    (void)uacpi_namespace_for_each_child(
        uacpi_namespace_root(),
        [](void* user, uacpi_namespace_node* node, uacpi_u32) noexcept -> uacpi_iteration_decision {
          auto* c = static_cast<LocalPrtCtx*>(user);
          uacpi_namespace_node* prt_node = nullptr;
          if (uacpi_namespace_node_find(node, "_PRT", &prt_node) != UACPI_STATUS_OK) {
            return UACPI_ITERATION_DECISION_CONTINUE;
          }

          uacpi_u64 bbn = ~0ul;
          if (uacpi_eval_simple_integer(node, "_BBN", &bbn) == UACPI_STATUS_OK && bbn == c->bus &&
              uacpi_get_pci_routing_table(node, &c->prt) == UACPI_STATUS_OK && c->prt != nullptr) {
            return UACPI_ITERATION_DECISION_BREAK;
          }

          return UACPI_ITERATION_DECISION_CONTINUE;
        },
        nullptr, UACPI_OBJECT_DEVICE_BIT, UACPI_MAX_DEPTH_ANY, &local);
    prt = local.prt;
  }

  if (prt == nullptr) {
    return rt::rpc::Reply::error(sys::Error::NotFound);
  }

  rt::acpi::RouteIrqReply reply{};
  bool found = false;

  for (uacpi_size i = 0; i < prt->num_entries; ++i) {
    const uacpi_pci_routing_table_entry& e = prt->entries[i];
    const auto entry_dev = static_cast<std::uint16_t>((e.address >> 16) & 0xFFFFu);
    if (entry_dev != args->device || e.pin != args->pin) {
      continue;
    }

    if (e.source == nullptr) {
      // Hardwired GSI: PCI INTx is level-triggered, active-low, shared per ACPI spec.
      reply.gsi = e.index;
      reply.level_triggered = 1;
      reply.active_low = 1;
      reply.shared = 1;
      found = true;
    } else {
      uacpi_u32 sta = 0x0F;
      (void)uacpi_eval_sta(e.source, &sta);

      auto eval_crs = [&](LinkIrqResult& out) noexcept {
        uacpi_resources* res = nullptr;
        if (uacpi_get_current_resources(e.source, &res) == UACPI_STATUS_OK && res != nullptr) {
          (void)uacpi_for_each_resource(res, &link_crs_cb, &out);
          uacpi_free_resources(res);
        }
      };

      LinkIrqResult link{.target_index = e.index};
      if ((sta & ACPI_STA_RESULT_DEVICE_ENABLED) != 0) {
        eval_crs(link);
      }

      if (!link.found && activate_link_from_prs(e.source, e.index)) {
        eval_crs(link);
      }

      if (link.found) {
        reply = link.reply;
        found = true;
      }
    }

    break;
  }

  uacpi_free_pci_routing_table(prt);
  return found ? rt::rpc::Reply::ok(reply) : rt::rpc::Reply::error(sys::Error::NotFound);
}

rt::rpc::Reply AcpiService::handle_list_devices(const rt::rpc::Reader& req) noexcept {
  const auto args = req.read<rt::acpi::ListDevicesReq>();
  if (!args) {
    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  struct EnumCtx {
    std::uint32_t target{0};
    std::uint32_t current{0};
    rt::acpi::DeviceInfo info{};
    bool found{false};
  } ctx{.target = args->index};

  const auto cb = [](void* user, uacpi_namespace_node* node, uacpi_u32) noexcept {
    auto* c = static_cast<EnumCtx*>(user);
    if (c->current++ == c->target) {
      populate_device_info(node, c->info);
      c->found = true;
      return UACPI_ITERATION_DECISION_BREAK;
    }

    return UACPI_ITERATION_DECISION_CONTINUE;
  };

  (void)uacpi_namespace_for_each_child(uacpi_namespace_root(), cb, nullptr, UACPI_OBJECT_DEVICE_BIT,
                                       UACPI_MAX_DEPTH_ANY, &ctx);
  return ctx.found ? rt::rpc::Reply::ok(ctx.info) : rt::rpc::Reply::error(sys::Error::NotFound);
}

rt::rpc::Reply AcpiService::handle_find_by_hid(const rt::rpc::Reader& req) noexcept {
  const auto args = req.read<rt::acpi::FindByHidReq>();
  if (!args || args->hid[0] == '\0' || args->hid[rt::acpi::MAX_ID_LEN - 1] != '\0') {
    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  struct FindCtx {
    std::uint32_t target{0};
    std::uint32_t current{0};
    rt::acpi::DeviceInfo info{};
    bool found{false};
  } ctx{.target = args->index};

  const auto cb = [](void* user, uacpi_namespace_node* node, uacpi_u32) noexcept {
    auto* c = static_cast<FindCtx*>(user);
    if (c->current++ == c->target) {
      populate_device_info(node, c->info);
      c->found = true;
      return UACPI_ITERATION_DECISION_BREAK;
    }

    return UACPI_ITERATION_DECISION_CONTINUE;
  };

  (void)uacpi_find_devices(args->hid, cb, &ctx);
  return ctx.found ? rt::rpc::Reply::ok(ctx.info) : rt::rpc::Reply::error(sys::Error::NotFound);
}

rt::rpc::Reply AcpiService::handle_get_resources(const rt::rpc::Reader& req) noexcept {
  const auto args = req.read<rt::acpi::ResourceReq>();
  if (!args || args->path[0] == '\0' || args->path[rt::acpi::MAX_PATH_LEN - 1] != '\0') {
    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  uacpi_namespace_node* node = nullptr;
  const uacpi_status status = uacpi_namespace_node_find(uacpi_namespace_root(), args->path, &node);
  if (status != UACPI_STATUS_OK || node == nullptr) {
    return rt::rpc::Reply::error(sys::Error::NotFound);
  }

  uacpi_resources* res = nullptr;
  if (uacpi_get_current_resources(node, &res) != UACPI_STATUS_OK || res == nullptr) {
    return rt::rpc::Reply::error(sys::Error::NotFound);
  }

  ResourceCollector collector{.start_index = args->start_index};
  (void)uacpi_for_each_resource(res, &collect_resource_cb, &collector);
  uacpi_free_resources(res);

  return rt::rpc::Reply::ok(collector.reply);
}

rt::rpc::Reply AcpiService::handle_eval_integer(const rt::rpc::Reader& req) noexcept {
  if (req.badge() != 0) {
    return rt::rpc::Reply::error(sys::Error::AccessDenied);
  }

  const auto args = req.read<rt::acpi::PathReq>();
  if (!args || args->path[0] == '\0' ||
      ulib::strnlen(args->path, rt::acpi::MAX_PATH_LEN) >= rt::acpi::MAX_PATH_LEN) {
    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  uacpi_u64 val = 0;
  const uacpi_status st = uacpi_eval_simple_integer(uacpi_namespace_root(), args->path, &val);
  if (uacpi_unlikely_error(st)) {
    return rt::rpc::Reply::error(st == UACPI_STATUS_NOT_FOUND ? sys::Error::NotFound
                                                              : sys::Error::InvalidArgument);
  }

  return rt::rpc::Reply::ok(rt::acpi::IntegerReply{.value = val});
}

rt::rpc::Reply AcpiService::handle_set_power_state(const rt::rpc::Reader& req) noexcept {
  if (req.badge() != 0) {
    return rt::rpc::Reply::error(sys::Error::AccessDenied);
  }

  using rt::acpi::PowerAction;
  const auto args = req.read<rt::acpi::PowerReq>();
  if (!args) {
    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  switch (args->action) {
    case PowerAction::Shutdown: {
      if (uacpi_unlikely_error(uacpi_prepare_for_sleep_state(UACPI_SLEEP_STATE_S5))) {
        return rt::rpc::Reply::error(sys::Error::HardwareError);
      }

      if (uacpi_unlikely_error(uacpi_enter_sleep_state(UACPI_SLEEP_STATE_S5))) {
        return rt::rpc::Reply::error(sys::Error::HardwareError);
      }

      return rt::rpc::Reply::ok();
    }

    case PowerAction::Reboot: {
      if (uacpi_unlikely_error(uacpi_reboot())) {
        return rt::rpc::Reply::error(sys::Error::HardwareError);
      }

      return rt::rpc::Reply::ok();
    }

    case PowerAction::SleepS3:
      return rt::rpc::Reply::error(sys::Error::NotImplemented);

    default:
      return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }
}

rt::rpc::Reply AcpiService::handle_get_table(const rt::rpc::Reader& req) noexcept {
  const auto args = req.read<rt::acpi::GetTableReq>();
  if (!args || args->signature[0] == '\0') {
    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  char sig[5]{};
  ulib::memcpy(sig, args->signature, 4);

  uacpi_table tbl{};
  const uacpi_status st = uacpi_table_find_nth_by_signature(sig, args->instance, &tbl);
  if (uacpi_unlikely_error(st) || tbl.hdr == nullptr) {
    return rt::rpc::Reply::error(sys::Error::NotFound);
  }

  const std::uint32_t total = tbl.hdr->length;
  if (args->offset > total) {
    (void)uacpi_table_unref(&tbl);
    return rt::rpc::Reply::error(sys::Error::OutOfBounds);
  }

  rt::acpi::GetTableReply reply{.total_length = total};
  const std::size_t avail = total - args->offset;
  const std::size_t chunk = std::min<std::size_t>(avail, rt::acpi::MAX_TABLE_CHUNK_BYTES);
  if (chunk > 0) {
    ulib::memcpy(reply.data.data(), static_cast<const std::byte*>(tbl.ptr) + args->offset, chunk);
  }

  reply.chunk_length = static_cast<std::uint32_t>(chunk);

  (void)uacpi_table_unref(&tbl);
  return rt::rpc::Reply::ok(reply);
}

rt::rpc::Reply AcpiService::handle_subscribe(const rt::rpc::Reader& req) noexcept {
  const auto args = req.read<rt::acpi::SubscribeReq>();
  const sys::CapId notif = req.cap(0);
  req.release_caps(1);

  if (!args || notif.is_null() ||
      (args->event_mask & (rt::acpi::EVENT_POWER_BUTTON | rt::acpi::EVENT_SLEEP_BUTTON)) == 0) {
    if (!notif.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, notif);
    }

    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  Subscriber sub{
      .owner_badge = req.badge(),
      .mask = args->event_mask & (rt::acpi::EVENT_POWER_BUTTON | rt::acpi::EVENT_SLEEP_BUTTON),
  };

  if ((sub.mask & rt::acpi::EVENT_POWER_BUTTON) != 0) {
    const auto p = sys::cap::mint(sys::NULL_CAP, notif, sys::NULL_CAP, sys::CapRights::Write,
                                  rt::acpi::EVENT_POWER_BUTTON);
    if (!p) {
      (void)sys::cap::remove(sys::NULL_CAP, notif);
      return rt::rpc::Reply::error(p.error());
    }

    sub.power_cap = *p;
  }

  if ((sub.mask & rt::acpi::EVENT_SLEEP_BUTTON) != 0) {
    const auto s = sys::cap::mint(sys::NULL_CAP, notif, sys::NULL_CAP, sys::CapRights::Write,
                                  rt::acpi::EVENT_SLEEP_BUTTON);
    if (!s) {
      destroy_subscriber(sub);
      (void)sys::cap::remove(sys::NULL_CAP, notif);
      return rt::rpc::Reply::error(s.error());
    }

    sub.sleep_cap = *s;
  }

  // Only minted per-event caps need to remain; drop the parent notification cap.
  (void)sys::cap::remove(sys::NULL_CAP, notif);

  rt::LockGuard guard{m_sub_lock};
  if (m_subscribers.size() >= MAX_SUBSCRIBERS || !m_subscribers.push_back(sub)) {
    destroy_subscriber(sub);
    return rt::rpc::Reply::error(sys::Error::OutOfMemory);
  }

  return rt::rpc::Reply::ok();
}

rt::rpc::Reply AcpiService::handle_unsubscribe(const rt::rpc::Reader& req) noexcept {
  const auto args = req.read<rt::acpi::SubscribeReq>();
  if (!args) {
    return rt::rpc::Reply::error(sys::Error::InvalidArgument);
  }

  const std::uint64_t clear_mask = args->event_mask;
  rt::LockGuard guard{m_sub_lock};
  std::size_t i = 0;
  bool removed = false;
  while (i < m_subscribers.size()) {
    Subscriber& s = m_subscribers[i];
    if (s.owner_badge != req.badge()) {
      ++i;
      continue;
    }

    s.mask &= ~clear_mask;
    if ((s.mask & rt::acpi::EVENT_POWER_BUTTON) == 0 && !s.power_cap.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, s.power_cap);
      s.power_cap = sys::NULL_CAP;
    }

    if ((s.mask & rt::acpi::EVENT_SLEEP_BUTTON) == 0 && !s.sleep_cap.is_null()) {
      (void)sys::cap::remove(sys::NULL_CAP, s.sleep_cap);
      s.sleep_cap = sys::NULL_CAP;
    }

    removed = true;
    if (s.mask == 0) {
      m_subscribers.swap_erase(m_subscribers.begin() + i);
    } else {
      ++i;
    }
  }

  return removed ? rt::rpc::Reply::ok() : rt::rpc::Reply::error(sys::Error::NotFound);
}
}  // namespace user::acpi