#include "task.hpp"
#include <arch/aarch64/barrier.hpp>
#include <arch/cpu.hpp>
#include <print.hpp>

TaskManager taskManager;

extern "C" void switch_context(unsigned long *oldStackPtr,
                               unsigned long *newStackPtr);
extern "C" void enter_task(void (*entry)(void), unsigned long *stackTop);

void TaskManager::init() {
  __atomic_store_n(&taskCount, 0, __ATOMIC_RELEASE);
  for (size_t i = 0; i < CPU::Boot::MAX_CORES; ++i) {
    currentTasks[i] = -1;
  }
  idCounter = 1000;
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

bool TaskManager::addTask(const char *name, void (*entry)(), int priority,
                          TaskState initialState, TaskKind kind,
                          int cpuAffinity) {
  if (cpuAffinity < 0 ||
      cpuAffinity >= static_cast<int>(CPU::Boot::MAX_CORES)) {
    warn("Task creation failed for %s: invalid core affinity %d", name,
         cpuAffinity);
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
  t.cpuAffinity = cpuAffinity;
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

  info("Task %p (TID %d) created: %s core=%d state=%s priority=%d wait=%s",
       entry, t.id, name, t.cpuAffinity, stateName(t.state), t.priority,
       waitReasonName(t.waitReason));
  return true;
}

bool TaskManager::addTaskOnCore(const char *name, void (*entry)(),
                                size_t coreId, int priority,
                                TaskState initialState, TaskKind kind) {
  if (coreId >= CPU::Boot::MAX_CORES) {
    warn("Task creation failed for %s: core %lu out of range", name,
         static_cast<unsigned long>(coreId));
    return false;
  }

  return addTask(name, entry, priority, initialState, kind,
                 static_cast<int>(coreId));
}

bool TaskManager::startCore(size_t coreId, uint64_t timeoutMillis) {
  if (coreId == 0) {
    return true;
  }
  if (coreId >= CPU::Boot::MAX_CORES) {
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
  if (!addTaskOnCore(name, entry, coreId, priority, TaskState::Runnable,
                     kind)) {
    return false;
  }

  if (coreId > 0) {
    if (!startCore(coreId)) {
      warn("Failed to start core %lu for task %s",
           static_cast<unsigned long>(coreId), name);
      return false;
    }
  }

  return true;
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
  const int index = currentTasks[coreId];
  if (index >= 0) {
    return &tasks[index];
  }
  return nullptr;
}

const Task *TaskManager::currentForCore(size_t coreId) const {
  if (coreId >= CPU::Boot::MAX_CORES) {
    return nullptr;
  }
  const int index = currentTasks[coreId];
  if (index >= 0) {
    return &tasks[index];
  }
  return nullptr;
}

Task *TaskManager::current() { return currentForCore(CPU::currentCoreId()); }

const Task *TaskManager::current() const {
  return currentForCore(CPU::currentCoreId());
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
  if (old != nullptr && old->state == TaskState::Running) {
    old->state = TaskState::Runnable;
  }

  Task *nextTask = pickNextTask(coreId);
  if (nextTask == nullptr) {
    return;
  }

  currentTasks[coreId] = static_cast<int>(nextTask - tasks);
  nextTask->state =
      nextTask->state == TaskState::Idle ? TaskState::Idle : TaskState::Running;
  if (nextTask->state == TaskState::Running && nextTask->counter > 0) {
    --nextTask->counter;
  }

  if (old == nextTask) {
    return;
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

  task->state = TaskState::Blocked;
  task->waitReason = waitReason;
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

  task->state = TaskState::Runnable;
  task->waitReason = WaitReason::None;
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

} // namespace Tasks
