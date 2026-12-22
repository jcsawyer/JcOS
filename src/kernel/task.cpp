#include "task.hpp"
#include <arch/aarch64/barrier.hpp>
#include <arch/aarch64/cpu/dtb.hpp>
#include <arch/cpu.hpp>
#include <print.hpp>

TaskManager taskManager;

extern "C" void switch_context(unsigned long *oldStackPtr,
                               unsigned long *newStackPtr);
extern "C" void enter_task(void (*entry)(void), unsigned long *stackTop);

void TaskManager::init() {
  __atomic_store_n(&taskCount, 0, __ATOMIC_RELEASE);
  for (size_t i = 0; i < CPU::Boot::MAX_CORES; ++i) {
    __atomic_store_n(&currentTasks[i], -1, __ATOMIC_RELEASE);
    __atomic_store_n(&reservedCores[i], 0, __ATOMIC_RELEASE);
    reservedOwners[i] = nullptr;
  }
  idCounter = 1000;
}

size_t TaskManager::availableCoreCount() const {
  size_t count = CPU::Boot::DTB::cpuCoreCount();
  if (count == 0) {
    // Fallback for QEMU ELF boot where no DTB/ATAGs are supplied (RPi3/4 have 4
    // cores).
    count = 4;
  }
  if (count > CPU::Boot::MAX_CORES) {
    count = CPU::Boot::MAX_CORES;
  }
  return count;
}

bool TaskManager::reserveCore(size_t coreId, const char *owner) {
  if (coreId == 0 || coreId >= availableCoreCount()) {
    warn("Cannot reserve core %lu for %s", static_cast<unsigned long>(coreId),
         owner != nullptr ? owner : "unknown");
    return false;
  }

  const int count = __atomic_load_n(&taskCount, __ATOMIC_ACQUIRE);
  for (int i = 0; i < count; ++i) {
    if (tasks[i].cpuAffinity == static_cast<int>(coreId)) {
      warn("Cannot reserve core %lu for %s: task %s already assigned",
           static_cast<unsigned long>(coreId),
           owner != nullptr ? owner : "unknown", tasks[i].name);
      return false;
    }
  }

  reservedOwners[coreId] = owner;
  __atomic_store_n(&reservedCores[coreId], 1, __ATOMIC_RELEASE);
  Barrier::dsb_sy();
  info("Reserved core %lu exclusively for %s",
       static_cast<unsigned long>(coreId),
       owner != nullptr ? owner : "reserved-subsystem");
  return true;
}

bool TaskManager::isCoreReserved(size_t coreId) const {
  if (coreId >= CPU::Boot::MAX_CORES) {
    return false;
  }
  return __atomic_load_n(&reservedCores[coreId], __ATOMIC_ACQUIRE) != 0;
}

const char *TaskManager::reservedCoreOwner(size_t coreId) const {
  if (coreId >= CPU::Boot::MAX_CORES || !isCoreReserved(coreId)) {
    return nullptr;
  }
  return reservedOwners[coreId];
}

size_t TaskManager::pickLeastLoadedGeneralCore() const {
  const size_t totalCores = availableCoreCount();
  const int count = __atomic_load_n(&taskCount, __ATOMIC_ACQUIRE);

  size_t bestCore = 0;
  size_t bestWeight = static_cast<size_t>(-1);

  for (size_t core = 0; core < totalCores; ++core) {
    if (isCoreReserved(core)) {
      continue;
    }

    // Account for Core 0's boot/IRQ/idle responsibilities by adding a small
    // base weight so general tasks naturally spread onto worker cores first.
    size_t weight = (core == 0) ? 1 : 0;
    for (int i = 0; i < count; ++i) {
      if (tasks[i].cpuAffinity == static_cast<int>(core) &&
          tasks[i].state != TaskState::Idle) {
        ++weight;
      }
    }

    if (weight < bestWeight) {
      bestWeight = weight;
      bestCore = core;
    }
  }

  return bestCore;
}

bool TaskManager::isRunnableState(TaskState state) {
  return state == TaskState::Runnable || state == TaskState::Running;
}

const char *TaskManager::stateName(TaskState state) {
  switch (state) {
  case TaskState::New:
    return "new";
  case TaskState::Running:
    return "running";
  case TaskState::Runnable:
    return "runnable";
  case TaskState::Blocked:
    return "blocked";
  case TaskState::Dying:
    return "dying";
  case TaskState::Idle:
    return "idle";
  default:
    return "unknown";
  }
}

const char *TaskManager::shortStateName(TaskState state) {
  switch (state) {
  case TaskState::New:
    return "NEW";
  case TaskState::Running:
    return "RUN";
  case TaskState::Runnable:
    return "RDY";
  case TaskState::Blocked:
    return "BLK";
  case TaskState::Dying:
    return "DYN";
  case TaskState::Idle:
    return "IDL";
  default:
    return "UNK";
  }
}

const char *TaskManager::waitReasonName(WaitReason waitReason) {
  switch (waitReason) {
  case WaitReason::None:
    return "none";
  case WaitReason::Interrupt:
    return "interrupt";
  case WaitReason::Timer:
    return "timer";
  case WaitReason::EventQueue:
    return "event-queue";
  case WaitReason::Sleep:
    return "sleep";
  case WaitReason::Join:
    return "join";
  case WaitReason::IO:
    return "io";
  default:
    return "unknown";
  }
}

bool TaskManager::addTaskInternal(const char *name, void (*entry)(),
                                  int priority, TaskState initialState,
                                  TaskKind kind, int cpuAffinity,
                                  bool allowReserved, bool autoStartSecondary) {
  size_t targetCore = 0;
  if (cpuAffinity == kAutoCoreAffinity) {
    targetCore = (initialState == TaskState::Idle)
                     ? 0
                     : pickLeastLoadedGeneralCore();
  } else {
    if (cpuAffinity < 0 ||
        static_cast<size_t>(cpuAffinity) >= availableCoreCount()) {
      warn("Task creation failed for %s: invalid core affinity %d", name,
           cpuAffinity);
      return false;
    }
    targetCore = static_cast<size_t>(cpuAffinity);
  }

  if (isCoreReserved(targetCore) && !allowReserved) {
    warn("Task creation rejected for %s: core %lu is reserved for %s", name,
         static_cast<unsigned long>(targetCore),
         reservedOwners[targetCore] != nullptr ? reservedOwners[targetCore]
                                               : "reserved-subsystem");
    return false;
  }

  const int slot = __atomic_load_n(&taskCount, __ATOMIC_ACQUIRE);
  if (slot >= MAX_TASKS) {
    warn("Task creation failed for %s: task table full", name);
    return false;
  }

  Task &t = tasks[slot];
  t.stackPtr = nullptr;
  t.entry = nullptr;
  t.hasStarted = false;
  t.name = name;
  t.id = ++idCounter;
  t.state = initialState;
  t.kind = kind;
  t.priority = priority > 0 ? priority : 1;
  t.counter = t.priority;
  t.cpuAffinity = static_cast<int>(targetCore);
  t.waitReason = WaitReason::None;

  // Initialize context
  for (int i = 0; i < 12; ++i)
    (&t.context.x19)[i] = 0;

  t.context.x30 = reinterpret_cast<unsigned long>(entry); // LR = entry point

  // Stack pointer: top of stack, aligned 16 bytes
  size_t stackTopAddress = reinterpret_cast<size_t>(&t.stack[STACK_SIZE]);
  stackTopAddress &= ~static_cast<size_t>(0xFul);
  t.context.sp = static_cast<unsigned long>(stackTopAddress);

  // Point stackPtr to context for switch_context
  t.stackPtr = reinterpret_cast<unsigned long *>(&t.context);
  t.entry = entry;

  __atomic_store_n(&taskCount, slot + 1, __ATOMIC_RELEASE);
  Barrier::dsb_sy();
  CPU::sendEvent();

  info("Task %p (TID %d) created: %s core=%d%s state=%s priority=%d wait=%s",
       entry, t.id, name, t.cpuAffinity,
       isCoreReserved(targetCore) ? " (reserved)" : "", stateName(t.state),
       t.priority, waitReasonName(t.waitReason));

  if (autoStartSecondary && targetCore > 0) {
    if (!startCore(targetCore)) {
      warn("Failed to start core %lu for task %s",
           static_cast<unsigned long>(targetCore), name);
      return false;
    }
  }

  return true;
}

bool TaskManager::addTask(const char *name, void (*entry)(), int priority,
                          TaskState initialState, TaskKind kind,
                          int cpuAffinity) {
  return addTaskInternal(name, entry, priority, initialState, kind, cpuAffinity,
                         false, true);
}

bool TaskManager::addTaskOnCore(const char *name, void (*entry)(),
                                size_t coreId, int priority,
                                TaskState initialState, TaskKind kind) {
  if (coreId >= availableCoreCount()) {
    warn("Task creation failed for %s: core %lu out of range", name,
         static_cast<unsigned long>(coreId));
    return false;
  }

  return addTaskInternal(name, entry, priority, initialState, kind,
                         static_cast<int>(coreId), false, false);
}

bool TaskManager::addReservedTaskOnCore(const char *name, void (*entry)(),
                                        size_t coreId, int priority,
                                        TaskState initialState, TaskKind kind) {
  if (!isCoreReserved(coreId)) {
    warn("Reserved task creation failed for %s: core %lu is not reserved", name,
         static_cast<unsigned long>(coreId));
    return false;
  }

  return addTaskInternal(name, entry, priority, initialState, kind,
                         static_cast<int>(coreId), true, false);
}

bool TaskManager::startCore(size_t coreId, uint64_t timeoutMillis) {
  if (coreId == 0) {
    return true;
  }
  if (coreId >= availableCoreCount()) {
    return false;
  }
  if (CPU::Boot::isCoreOnline(coreId)) {
    CPU::sendEvent();
    return true;
  }

  if (!CPU::Boot::bootSecondaryCore(coreId, &TaskManager::secondaryCoreEntry)) {
    return false;
  }

  return CPU::Boot::waitForCoreOnline(coreId, timeoutMillis);
}

bool TaskManager::runTaskOnCore(const char *name, void (*entry)(),
                                size_t coreId, int priority, TaskKind kind) {
  return addTaskInternal(name, entry, priority, TaskState::Runnable, kind,
                         static_cast<int>(coreId), false, true);
}

bool TaskManager::runReservedTaskOnCore(const char *name, void (*entry)(),
                                        size_t coreId, int priority,
                                        TaskKind kind) {
  if (!isCoreReserved(coreId)) {
    warn("Reserved task launch failed for %s: core %lu is not reserved", name,
         static_cast<unsigned long>(coreId));
    return false;
  }

  return addTaskInternal(name, entry, priority, TaskState::Runnable, kind,
                         static_cast<int>(coreId), true, true);
}

void TaskManager::secondaryCoreEntry(size_t coreId) {
  (void)coreId;
  taskManager.runSecondaryCoreLoop();
}

[[noreturn]] void TaskManager::runSecondaryCoreLoop() {
  while (true) {
    schedule();
    CPU::waitForEvent();
  }
}

Task *TaskManager::currentForCore(size_t coreId) {
  if (coreId >= CPU::Boot::MAX_CORES) {
    return nullptr;
  }
  const int index = __atomic_load_n(&currentTasks[coreId], __ATOMIC_ACQUIRE);
  if (index >= 0) {
    return &tasks[index];
  }
  return nullptr;
}

const Task *TaskManager::currentForCore(size_t coreId) const {
  if (coreId >= CPU::Boot::MAX_CORES) {
    return nullptr;
  }
  const int index = __atomic_load_n(&currentTasks[coreId], __ATOMIC_ACQUIRE);
  if (index >= 0) {
    return &tasks[index];
  }
  return nullptr;
}

Task *TaskManager::current() { return currentForCore(CPU::currentCoreId()); }

const Task *TaskManager::current() const {
  return currentForCore(CPU::currentCoreId());
}

size_t TaskManager::snapshotTasks(TaskSnapshot *out, size_t maxCount) const {
  if (out == nullptr || maxCount == 0) {
    return 0;
  }

  const int count = __atomic_load_n(&taskCount, __ATOMIC_ACQUIRE);
  const size_t limit =
      static_cast<size_t>(count) < maxCount ? static_cast<size_t>(count)
                                            : maxCount;

  for (size_t i = 0; i < limit; ++i) {
    const Task &t = tasks[i];
    const int affinity = t.cpuAffinity;
    int activeIndex = -1;
    if (affinity >= 0 && static_cast<size_t>(affinity) < CPU::Boot::MAX_CORES) {
      activeIndex = __atomic_load_n(&currentTasks[affinity], __ATOMIC_ACQUIRE);
    }

    const TaskState state = static_cast<TaskState>(__atomic_load_n(
        reinterpret_cast<const uint8_t *>(&t.state), __ATOMIC_ACQUIRE));
    const WaitReason waitReason = static_cast<WaitReason>(__atomic_load_n(
        reinterpret_cast<const uint8_t *>(&t.waitReason), __ATOMIC_ACQUIRE));

    out[i] = {t.id,       t.name,       state, t.priority, affinity,
              waitReason, activeIndex == static_cast<int>(i)};
  }

  return limit;
}

Task *TaskManager::findById(int taskId) {
  const int count = __atomic_load_n(&taskCount, __ATOMIC_ACQUIRE);
  for (int i = 0; i < count; ++i) {
    if (tasks[i].id == taskId) {
      return &tasks[i];
    }
  }
  return nullptr;
}

const Task *TaskManager::findById(int taskId) const {
  const int count = __atomic_load_n(&taskCount, __ATOMIC_ACQUIRE);
  for (int i = 0; i < count; ++i) {
    if (tasks[i].id == taskId) {
      return &tasks[i];
    }
  }
  return nullptr;
}

size_t TaskManager::taskCountActive() const {
  return static_cast<size_t>(__atomic_load_n(&taskCount, __ATOMIC_ACQUIRE));
}

size_t TaskManager::runnableCount() const {
  size_t count = 0;
  const int active = __atomic_load_n(&taskCount, __ATOMIC_ACQUIRE);
  for (int i = 0; i < active; ++i) {
    if (isRunnableState(tasks[i].state)) {
      ++count;
    }
  }
  return count;
}

size_t TaskManager::blockedCount() const {
  size_t count = 0;
  const int active = __atomic_load_n(&taskCount, __ATOMIC_ACQUIRE);
  for (int i = 0; i < active; ++i) {
    if (tasks[i].state == TaskState::Blocked) {
      ++count;
    }
  }
  return count;
}

Task *TaskManager::idleTask(size_t coreId) {
  const int count = __atomic_load_n(&taskCount, __ATOMIC_ACQUIRE);
  const int targetCore = static_cast<int>(coreId);
  for (int i = 0; i < count; ++i) {
    if (tasks[i].cpuAffinity == targetCore &&
        tasks[i].state == TaskState::Idle) {
      return &tasks[i];
    }
  }
  return nullptr;
}

Task *TaskManager::pickNextTask(size_t coreId) {
  const int count = __atomic_load_n(&taskCount, __ATOMIC_ACQUIRE);
  const int targetCore = static_cast<int>(coreId);
  Task *selected = nullptr;
  int bestCounter = -1;

  while (selected == nullptr) {
    for (int i = 0; i < count; ++i) {
      Task &task = tasks[i];
      if (task.cpuAffinity != targetCore || !isRunnableState(task.state) ||
          task.counter <= 0) {
        continue;
      }

      if (selected == nullptr || task.counter > bestCounter) {
        selected = &task;
        bestCounter = task.counter;
      }
    }

    if (selected != nullptr) {
      return selected;
    }

    bool recalculated = false;
    for (int i = 0; i < count; ++i) {
      Task &task = tasks[i];
      if (task.cpuAffinity != targetCore || !isRunnableState(task.state)) {
        continue;
      }
      task.counter = (task.counter >> 1) + task.priority;
      recalculated = true;
    }

    if (!recalculated) {
      return idleTask(coreId);
    }
  }

  return selected;
}

void TaskManager::schedule() {
  const int count = __atomic_load_n(&taskCount, __ATOMIC_ACQUIRE);
  if (count == 0) {
    return;
  }

  const size_t coreId = CPU::currentCoreId();
  if (coreId >= CPU::Boot::MAX_CORES) {
    return;
  }

  Task *old = currentForCore(coreId);
  Task *nextTask = pickNextTask(coreId);
  if (nextTask == nullptr) {
    return;
  }

  if (old == nextTask) {
    if (nextTask->state == TaskState::Running && nextTask->counter > 0) {
      --nextTask->counter;
    }
    return;
  }

  if (old != nullptr && old->state == TaskState::Running) {
    __atomic_store_n(reinterpret_cast<uint8_t *>(&old->state),
                     static_cast<uint8_t>(TaskState::Runnable),
                     __ATOMIC_RELEASE);
  }

  __atomic_store_n(&currentTasks[coreId], static_cast<int>(nextTask - tasks),
                   __ATOMIC_RELEASE);
  const TaskState nextState =
      nextTask->state == TaskState::Idle ? TaskState::Idle : TaskState::Running;
  __atomic_store_n(reinterpret_cast<uint8_t *>(&nextTask->state),
                   static_cast<uint8_t>(nextState), __ATOMIC_RELEASE);
  if (nextState == TaskState::Running && nextTask->counter > 0) {
    --nextTask->counter;
  }

  if (!nextTask->hasStarted) {
    nextTask->hasStarted = true;

    enter_task(nextTask->entry,
               reinterpret_cast<unsigned long *>(nextTask->context.sp));
  } else {
    if (old != nullptr) {
      // switch_context never returns, switches context to next task
      switch_context(old->stackPtr, nextTask->stackPtr);
    }
  }
}

void TaskManager::yieldCurrent() {
  Task *task = current();
  if (task != nullptr && task->state != TaskState::Idle) {
    task->counter = 0;
  }
  schedule();
}

void TaskManager::blockCurrent(WaitReason waitReason) {
  Task *task = current();
  if (task == nullptr || task->state == TaskState::Idle) {
    return;
  }

  __atomic_store_n(reinterpret_cast<uint8_t *>(&task->state),
                   static_cast<uint8_t>(TaskState::Blocked), __ATOMIC_RELEASE);
  __atomic_store_n(reinterpret_cast<uint8_t *>(&task->waitReason),
                   static_cast<uint8_t>(waitReason), __ATOMIC_RELEASE);
  task->counter = 0;
  info("Task %s (TID %d) blocked: reason=%s", task->name, task->id,
       waitReasonName(waitReason));
  schedule();
}

bool TaskManager::wakeTask(int taskId) {
  Task *task = findById(taskId);
  if (task == nullptr || task->state != TaskState::Blocked) {
    return false;
  }

  __atomic_store_n(reinterpret_cast<uint8_t *>(&task->state),
                   static_cast<uint8_t>(TaskState::Runnable), __ATOMIC_RELEASE);
  __atomic_store_n(reinterpret_cast<uint8_t *>(&task->waitReason),
                   static_cast<uint8_t>(WaitReason::None), __ATOMIC_RELEASE);
  if (task->counter <= 0) {
    task->counter = task->priority;
  }

  info("Task %s (TID %d) woke: priority=%d counter=%d", task->name, task->id,
       task->priority, task->counter);
  return true;
}

namespace Tasks {

void yield() { taskManager.yieldCurrent(); }

void block(WaitReason waitReason) { taskManager.blockCurrent(waitReason); }

bool runOnCore(const char *name, void (*entryPoint)(), size_t coreId,
               int priority, TaskKind kind) {
  return taskManager.runTaskOnCore(name, entryPoint, coreId, priority, kind);
}

bool runReservedOnCore(const char *name, void (*entryPoint)(), size_t coreId,
                       int priority, TaskKind kind) {
  return taskManager.runReservedTaskOnCore(name, entryPoint, coreId, priority,
                                           kind);
}

} // namespace Tasks
