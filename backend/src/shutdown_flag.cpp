#include "shutdown_flag.h"

#include <atomic>

namespace molink {
namespace {

std::atomic<bool> g_shutting_down{false};

}  // namespace

void begin_shutdown() { g_shutting_down.store(true, std::memory_order_release); }

bool shutting_down() { return g_shutting_down.load(std::memory_order_acquire); }

}  // namespace molink
