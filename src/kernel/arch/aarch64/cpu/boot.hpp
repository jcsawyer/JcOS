#pragma once

#include <stddef.h>
#include <stdint.h>

namespace CPU {
namespace Boot {

constexpr size_t MAX_CORES = 16;

enum class CoreState : uint8_t {
  Parked = 0,
  Releasing = 1,
  Online = 2,
  Halted = 3,
};

using ReleasedCoreWork = void (*)(size_t coreId);

bool processDeviceTree(uintptr_t deviceTreePhysAddr);
bool releaseCore(size_t coreId);
bool bootSecondaryCore(size_t coreId, ReleasedCoreWork work);
bool isCoreReleased(size_t coreId);
CoreState coreState(size_t coreId);
bool isCoreOnline(size_t coreId);
bool waitForCoreOnline(size_t coreId, uint64_t timeoutMillis);
void setReleasedCoreWork(ReleasedCoreWork work);
ReleasedCoreWork releasedCoreWork();
bool isValidReleasedCoreStackAddress(size_t address);

} // namespace Boot
} // namespace CPU
