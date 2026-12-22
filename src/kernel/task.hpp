#pragma once
#include <arch/aarch64/cpu/boot.hpp>
#include <stddef.h>
#include <stdint.h>

#define MAX_TASKS 8
#define STACK_SIZE 1024

constexpr int kAutoCoreAffinity = -1;

enum class TaskState : uint8_t {
  New = 0,
  Running = 1,
  Runnable = 2,
  Blocked = 3,
  Dying = 4,
  Idle = 5,
};

enum class TaskKind : uint8_t {
  Kernel = 0,
  User = 1,
};

enum class WaitReason : uint8_t {
  None = 0,
  Interrupt = 1,
  Timer = 2,
  EventQueue = 3,
  Sleep = 4,
  Join = 5,
  IO = 6,
};

struct Context {
  unsigned long x19, x20, x21, x22, x23, x24, x25, x26, x27, x28, x29, x30;
  unsigned long sp;
};

struct Task {
  Context context;
  unsigned long *stackPtr = nullptr;
  alignas(16) unsigned long stack[STACK_SIZE];
  void (*entry)() = nullptr;
  bool hasStarted = false;
  const char *name = nullptr;
  int id = -1; // Unique identifier for the task
  TaskState state = TaskState::New;
  TaskKind kind = TaskKind::Kernel;
  int priority = 1;
  int counter = 0;
  int cpuAffinity = 0;
  WaitReason waitReason = WaitReason::None;

  size_t stackStart() const { return reinterpret_cast<size_t>(&stack[0]); }

  size_t stackEndExclusive() const {
    return reinterpret_cast<size_t>(&stack[STACK_SIZE]);
  }
};

struct TaskSnapshot {
  int id = -1;
  const char *name = nullptr;
  TaskState state = TaskState::New;
  int priority = 0;
  int cpuAffinity = 0;
  WaitReason waitReason = WaitReason::None;
  bool isCurrentOnCore = false;
};

class TaskManager {
public:
  void init();
  bool reserveCore(size_t coreId, const char *owner = nullptr);
  bool isCoreReserved(size_t coreId) const;
  const char *reservedCoreOwner(size_t coreId) const;
  size_t availableCoreCount() const;
  size_t pickLeastLoadedGeneralCore() const;

  bool addTask(const char *name, void (*entryPoint)(), int priority = 1,
               TaskState initialState = TaskState::Runnable,
               TaskKind kind = TaskKind::Kernel,
               int cpuAffinity = kAutoCoreAffinity);
  bool addTaskOnCore(const char *name, void (*entryPoint)(), size_t coreId,
                     int priority = 1,
                     TaskState initialState = TaskState::Runnable,
                     TaskKind kind = TaskKind::Kernel);
  bool runTaskOnCore(const char *name, void (*entryPoint)(), size_t coreId,
                     int priority = 1, TaskKind kind = TaskKind::Kernel);
  bool addReservedTaskOnCore(const char *name, void (*entryPoint)(),
                             size_t coreId, int priority = 1,
                             TaskState initialState = TaskState::Runnable,
                             TaskKind kind = TaskKind::Kernel);
  bool runReservedTaskOnCore(const char *name, void (*entryPoint)(),
                             size_t coreId, int priority = 1,
                             TaskKind kind = TaskKind::Kernel);
  bool startCore(size_t coreId, uint64_t timeoutMillis = 1000);
  [[noreturn]] void runSecondaryCoreLoop();
  void schedule();
  void yieldCurrent();
  void blockCurrent(WaitReason waitReason);
  bool wakeTask(int taskId);
  Task *current();
  const Task *current() const;
  Task *currentForCore(size_t coreId);
  const Task *currentForCore(size_t coreId) const;
  Task *findById(int taskId);
  const Task *findById(int taskId) const;
  size_t snapshotTasks(TaskSnapshot *out, size_t maxCount) const;
  size_t taskCountActive() const;
  size_t runnableCount() const;
  size_t blockedCount() const;
  static const char *shortStateName(TaskState state);

private:
  bool addTaskInternal(const char *name, void (*entryPoint)(), int priority,
                       TaskState initialState, TaskKind kind, int cpuAffinity,
                       bool allowReserved, bool autoStartSecondary);
  Task *pickNextTask(size_t coreId);
  Task *idleTask(size_t coreId);
  static void secondaryCoreEntry(size_t coreId);
  static bool isRunnableState(TaskState state);
  static const char *stateName(TaskState state);
  static const char *waitReasonName(WaitReason waitReason);

  Task tasks[MAX_TASKS];
  volatile int currentTasks[CPU::Boot::MAX_CORES] = {};
  volatile uint8_t reservedCores[CPU::Boot::MAX_CORES] = {};
  const char *reservedOwners[CPU::Boot::MAX_CORES] = {};
  volatile int taskCount = 0;
  int idCounter = 1000;
};

extern TaskManager taskManager;

namespace Tasks {
void yield();
void block(WaitReason waitReason);
bool runOnCore(const char *name, void (*entryPoint)(), size_t coreId,
               int priority = 1, TaskKind kind = TaskKind::Kernel);
bool runReservedOnCore(const char *name, void (*entryPoint)(), size_t coreId,
                       int priority = 1, TaskKind kind = TaskKind::Kernel);
} // namespace Tasks
