module;

export module erebus.api:pci_regs;

import std;

export namespace erebus::pci {
inline constexpr std::size_t CONFIG_SPACE_BYTES = 4096;
inline constexpr std::uint16_t INVALID_VENDOR_ID = 0xFFFF;

inline constexpr std::uint16_t REG_VENDOR_ID = 0x00;
inline constexpr std::uint16_t REG_DEVICE_ID = 0x02;
inline constexpr std::uint16_t REG_COMMAND = 0x04;
inline constexpr std::uint16_t REG_STATUS = 0x06;
inline constexpr std::uint16_t REG_REVISION_ID = 0x08;
inline constexpr std::uint16_t REG_PROG_IF = 0x09;
inline constexpr std::uint16_t REG_SUBCLASS = 0x0A;
inline constexpr std::uint16_t REG_CLASS_CODE = 0x0B;
inline constexpr std::uint16_t REG_CACHE_LINE_SIZE = 0x0C;
inline constexpr std::uint16_t REG_HEADER_TYPE = 0x0E;
inline constexpr std::uint16_t REG_BAR0 = 0x10;
inline constexpr std::uint16_t REG_BAR1 = 0x14;
inline constexpr std::uint16_t REG_BAR2 = 0x18;
inline constexpr std::uint16_t REG_BAR3 = 0x1C;
inline constexpr std::uint16_t REG_BAR4 = 0x20;
inline constexpr std::uint16_t REG_BAR5 = 0x24;

inline constexpr std::uint16_t REG_SUBSYSTEM_VENDOR_ID = 0x2C;
inline constexpr std::uint16_t REG_SUBSYSTEM_ID = 0x2E;
inline constexpr std::uint16_t REG_CAP_PTR = 0x34;
inline constexpr std::uint16_t REG_INTERRUPT_LINE = 0x3C;
inline constexpr std::uint16_t REG_INTERRUPT_PIN = 0x3D;

inline constexpr std::uint16_t REG_PRIMARY_BUS = 0x18;
inline constexpr std::uint16_t REG_SECONDARY_BUS = 0x19;
inline constexpr std::uint16_t REG_SUBORDINATE_BUS = 0x1A;
inline constexpr std::uint16_t REG_CARDBUS_CAP_PTR = 0x14;

inline constexpr std::uint16_t EXT_CAP_START = 0x100;
inline constexpr std::uint16_t EXT_CAP_ARI = 0x000E;

inline constexpr std::uint16_t COMMAND_MEMORY = 1u << 1;
inline constexpr std::uint16_t COMMAND_BUS_MASTER = 1u << 2;
inline constexpr std::uint16_t COMMAND_INTX_DISABLE = 1u << 10;
inline constexpr std::uint16_t STATUS_CAPABILITIES = 1u << 4;

inline constexpr std::uint8_t CAP_MSI = 0x05;

inline constexpr std::uint8_t CLASS_STORAGE = 0x01;
inline constexpr std::uint8_t CLASS_DISPLAY = 0x03;
inline constexpr std::uint8_t CLASS_BRIDGE = 0x06;
inline constexpr std::uint8_t SUBCLASS_HOST_BRIDGE = 0x00;
inline constexpr std::uint8_t SUBCLASS_SATA = 0x06;
inline constexpr std::uint8_t PROGIF_AHCI = 0x01;
inline constexpr std::uint8_t SUBCLASS_NVME = 0x08;
inline constexpr std::uint8_t PROGIF_NVME = 0x02;
}  // namespace erebus::pci
