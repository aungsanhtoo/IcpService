// log.cpp - see log.hpp.

#include "log.hpp"

#include <atomic>
#include <mutex>

namespace icp::transport {

namespace {

std::mutex g_mutex;
icp_log_cb g_cb = nullptr;
void* g_user = nullptr;
std::atomic<int> g_min_level{ICP_LOG_ERROR + 1};   // above every level: off

}  // namespace

void set_logger(icp_log_cb cb, int min_level, void* user_data) {
  std::lock_guard lock(g_mutex);
  g_cb = cb;
  g_user = user_data;
  g_min_level = cb ? min_level : ICP_LOG_ERROR + 1;
}

bool log_enabled(int level) { return level >= g_min_level.load(std::memory_order_relaxed); }

void log(int level, const std::string& message) {
  if (!log_enabled(level)) return;
  icp_log_cb cb;
  void* user;
  {
    std::lock_guard lock(g_mutex);
    cb = g_cb;
    user = g_user;
  }
  if (!cb || level < g_min_level.load()) return;
  try {
    cb(level, message.c_str(), user);
  } catch (...) {
    // A C callback should not throw; if a C++ one does, logging must not break the caller.
  }
}

}  // namespace icp::transport
