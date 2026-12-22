#pragma once

#include <stddef.h>
#include <stdint.h>

namespace CPU {
namespace Boot {
namespace DTB {

struct CoreDescriptor {
  uint64_t coreId;
  uintptr_t releaseAddr;
  bool hasReleaseAddr;
};

uintptr_t deviceTreeAddress();
size_t cpuCoreCount();
bool coreDescriptor(size_t index, CoreDescriptor &out);
uintptr_t spinTableAddress(size_t coreId);
bool processDeviceTree(uintptr_t deviceTreePhysAddr);

} // namespace DTB
} // namespace Boot
} // namespace CPU
