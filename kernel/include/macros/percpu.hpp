#pragma once

#include <cstddef>

#define READ_PCP(member) \
  ::kernel::hw::gs::read<offsetof(PerCpu, member), decltype(PerCpu::member)>()
#define WRITE_PCP(member, val) \
  ::kernel::hw::gs::write<offsetof(PerCpu, member), decltype(PerCpu::member)>(val)
#define INC_PCP(member) \
  ::kernel::hw::gs::inc<offsetof(PerCpu, member), sizeof(decltype(PerCpu::member))>()
#define DEC_PCP(member) \
  ::kernel::hw::gs::dec<offsetof(PerCpu, member), sizeof(decltype(PerCpu::member))>()
