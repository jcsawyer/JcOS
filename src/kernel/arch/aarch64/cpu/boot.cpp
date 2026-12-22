#include "boot.hpp"
#include "dtb.hpp"

#include "../barrier.hpp"
#include <arch/cpu.hpp>
#include <bsp/raspberrypi/memory.hpp>
#include <exception.hpp>
#include <main.hpp>
#include <memory/mmu.hpp>
#include <stdint.h>
#include <time.hpp>
#include <time/duration.hpp>

namespace {

constexpr size_t kReleasedCoreBootStackSize = 64 * 1024;
CPU::Boot::ReleasedCoreWork gReleasedCoreWork = nullptr;
volatile uint8_t gCoreStates[CPU::Boot::MAX_CORES] = {};

void cleanDataCacheLine(const volatile void *addr) {
  asm volatile("dc cvac, %0" : : "r"(addr) : "memory");
  Barrier::dsb_sy();
}

void wakeFirmwareSpinTable(size_t coreId) {
  const uintptr_t spinTablePhys = CPU::Boot::DTB::spinTableAddress(coreId);
  if (spinTablePhys == 0 ||
      spinTablePhys + sizeof(uint64_t) > Memory::physCodeStart()) {
    return;
  }

  auto *spinSlot = reinterpret_cast<volatile uint64_t *>(
      Memory::bootCoreStackStart() + spinTablePhys);
  if (__atomic_load_n(spinSlot, __ATOMIC_ACQUIRE) == 0) {
    __atomic_store_n(spinSlot, static_cast<uint64_t>(Memory::physCodeStart()),
                     __ATOMIC_RELEASE);
    cleanDataCacheLine(spinSlot);
  }
}

} // namespace

namespace CPU {
namespace Boot {

extern "C" {
volatile uint8_t BOOT_CORE_RELEASE_FLAGS[MAX_CORES]
    __attribute__((aligned(16), section(".data"))) = {};
uint8_t RELEASED_CORE_BOOT_STACKS[MAX_CORES][kReleasedCoreBootStackSize]
    __attribute__((aligned(16))) = {};
}

bool processDeviceTree(uintptr_t deviceTreePhysAddr) {
  return DTB::processDeviceTree(deviceTreePhysAddr);
}

bool releaseCore(size_t coreId) {
  if (coreId >= MAX_CORES || coreId == CPU::currentCoreId()) {
    return false;
  }

  __atomic_store_n(&gCoreStates[coreId],
                   static_cast<uint8_t>(CoreState::Releasing),
                   __ATOMIC_RELEASE);
  __atomic_store_n(&BOOT_CORE_RELEASE_FLAGS[coreId], 1, __ATOMIC_RELEASE);
  cleanDataCacheLine(&BOOT_CORE_RELEASE_FLAGS[coreId]);
  wakeFirmwareSpinTable(coreId);
  Barrier::dsb_sy();
  CPU::sendEvent();
  return true;
}

bool bootSecondaryCore(size_t coreId, ReleasedCoreWork work) {
  if (coreId >= MAX_CORES || coreId == CPU::currentCoreId()) {
    return false;
  }

  setReleasedCoreWork(work);
  return releaseCore(coreId);
}

bool isCoreReleased(size_t coreId) {
  if (coreId >= MAX_CORES) {
    return false;
  }

  return __atomic_load_n(&BOOT_CORE_RELEASE_FLAGS[coreId], __ATOMIC_ACQUIRE) !=
         0;
}

CoreState coreState(size_t coreId) {
  if (coreId >= MAX_CORES) {
    return CoreState::Parked;
  }
  if (coreId == 0) {
    return CoreState::Online;
  }

  return static_cast<CoreState>(
      __atomic_load_n(&gCoreStates[coreId], __ATOMIC_ACQUIRE));
}

bool isCoreOnline(size_t coreId) {
  return coreState(coreId) == CoreState::Online;
}

bool waitForCoreOnline(size_t coreId, uint64_t timeoutMillis) {
  if (coreId >= MAX_CORES) {
    return false;
  }

  if (isCoreOnline(coreId)) {
    return true;
  }

  Time::TimeManager *timeManager = Time::TimeManager::GetInstance();
  const Time::Duration deadline =
      timeManager->uptime() + Time::Duration::from_millis(timeoutMillis);

  while (timeManager->uptime() < deadline) {
    if (isCoreOnline(coreId)) {
      return true;
    }
    CPU::sendEvent();
    CPU::nop();
  }

  return isCoreOnline(coreId);
}

void setReleasedCoreWork(ReleasedCoreWork work) {
  __atomic_store_n(&gReleasedCoreWork, work, __ATOMIC_RELEASE);
}

ReleasedCoreWork releasedCoreWork() {
  return __atomic_load_n(&gReleasedCoreWork, __ATOMIC_ACQUIRE);
}

bool isValidReleasedCoreStackAddress(size_t address) {
  const size_t start =
      reinterpret_cast<size_t>(&RELEASED_CORE_BOOT_STACKS[0][0]);
  const size_t end = start + sizeof(RELEASED_CORE_BOOT_STACKS);
  return address >= start && address < end;
}

} // namespace Boot
} // namespace CPU

namespace {

[[noreturn]] void runReleasedCore(size_t coreId) {
  Exception::handlingInit();

  if (coreId < CPU::Boot::MAX_CORES) {
    __atomic_store_n(&gCoreStates[coreId],
                     static_cast<uint8_t>(CPU::Boot::CoreState::Online),
                     __ATOMIC_RELEASE);
    Barrier::dsb_sy();
    CPU::sendEvent();
  }

  if (CPU::Boot::ReleasedCoreWork work = CPU::Boot::releasedCoreWork();
      work != nullptr) {
    work(coreId);
  }

  if (coreId < CPU::Boot::MAX_CORES) {
    __atomic_store_n(&gCoreStates[coreId],
                     static_cast<uint8_t>(CPU::Boot::CoreState::Halted),
                     __ATOMIC_RELEASE);
  }

  CPU::waitForever();
}

void prepare_el2_to_el1_transition(
    uint64_t virt_boot_core_stack_end_exclusive_addr,
    uint64_t virt_kernel_init_addr) {
  // Enable timer counter registers for EL1
  asm volatile("msr CNTHCTL_EL2, %[value]"
               :
               : [value] "r"(0b11)); // EL1PCEN::SET + EL1PCTEN::SET

  // No offset for reading the counters
  asm volatile("msr CNTVOFF_EL2, %[value]" : : [value] "r"(0));

  // Set EL1 execution state to AArch64
  asm volatile("msr HCR_EL2, %[value]"
               :
               : [value] "r"(0b1 << 31)); // RW::EL1IsAarch64

  // Simulate exception return
  // Fake a saved program status where all interrupts are masked and SP_EL1 is
  // used as the stack pointer
  uint64_t spsr_value = 0b1 << 9 | // Mask D (Debug)
                        0b1 << 8 | // Mask A (SError)
                        0b1 << 7 | // Mask I (IRQ)
                        0b1 << 6 | // Mask F (FIQ)
                        0b0101;    // M::EL1h
  asm volatile("msr SPSR_EL2, %[value]" : : [value] "r"(spsr_value));

  // Set the link register to point to kernel_init
  asm volatile("msr ELR_EL2, %[value]" : : [value] "r"(virt_kernel_init_addr));

  // Set up SP_EL1 (stack pointer)
  asm volatile("msr SP_EL1, %[value]"
               :
               : [value] "r"(virt_boot_core_stack_end_exclusive_addr));
}

} // namespace

extern "C" void _start_cpp(uint64_t phys_kernel_tables_base_addr,
                           uint64_t virt_boot_core_stack_end_exclusive_addr,
                           uint64_t virt_kernel_init_addr,
                           uintptr_t device_tree_phys_addr) {
  uint64_t current_el = 0;
  asm volatile("mrs %0, CurrentEL" : "=r"(current_el));
  current_el &= 0b1100;

  if (current_el == 0b1000) {
    // Preserve the firmware handoff data before switching exception levels.
    CPU::Boot::processDeviceTree(device_tree_phys_addr);

    prepare_el2_to_el1_transition(virt_boot_core_stack_end_exclusive_addr,
                                  virt_kernel_init_addr);

    Memory::MMU()->enableMMUAndCaching(phys_kernel_tables_base_addr);

    // Clear the frame pointer chain before entering the higher-half kernel.
    asm volatile("mov x29, xzr");
    asm volatile("mov x30, xzr");

    // Return from the simulated EL2 exception into EL1h at kernel_init().
    asm volatile("eret");
  }

  while (true) {
    asm volatile("wfe");
  }
}

extern "C" [[noreturn]] void _released_core_main(size_t coreId) {
  runReleasedCore(coreId);
}

extern "C" [[noreturn]] void
_start_released_core(uint64_t phys_kernel_tables_base_addr,
                     uint64_t virt_released_core_stack_end_exclusive_addr,
                     uint64_t virt_released_core_main_addr, size_t coreId) {
  uint64_t current_el = 0;
  asm volatile("mrs %0, CurrentEL" : "=r"(current_el));
  current_el &= 0b1100;

  if (current_el == 0b1000) {
    prepare_el2_to_el1_transition(virt_released_core_stack_end_exclusive_addr,
                                  virt_released_core_main_addr);

    Memory::MMU()->enableMMUAndCaching(phys_kernel_tables_base_addr);

    asm volatile("mov x0, %0\n"
                 "mov x29, xzr\n"
                 "mov x30, xzr\n"
                 "eret\n"
                 :
                 : "r"(coreId)
                 : "x0", "memory");
  }

  if (current_el == 0b0100) {
    _released_core_main(coreId);
  }

  CPU::waitForever();
}
