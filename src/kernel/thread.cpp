#include "kernel/thread.h"

#include <format>

#include "kernel/mach/port.h"
#include "kernel/sched/scheduler.h"
#include "kernel/task.h"

namespace champagne::kernel {

Thread::Thread(Task& task, uint64_t tid, Scheduler& sched) : task_(task), tid_(tid), sched_(sched) {}

Thread::~Thread() {
    sched_.detach(*this);
    if (port) port->kobj = std::monostate{};
}

std::string Thread::label() const { return std::format("{}/{}", task_.name(), tid_); }

}  // namespace champagne::kernel
