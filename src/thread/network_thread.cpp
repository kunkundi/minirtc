#include "network_thread.h"

#if defined(_WIN32)
#include "rtc_base/win32.h"
#elif defined(__APPLE__)
#include <pthread/qos.h>
#elif defined(__OHOS__)
#if __has_include(<qos/qos.h>)
#include <dlfcn.h>
#include <qos/qos.h>
#endif
#elif defined(__linux__)
#include <sys/resource.h>

#include <cerrno>
#endif

#include <algorithm>
#include <cstdlib>
#include <string_view>

#include "log.h"
#include "spdlog/details/os.h"

namespace minirtc {

void SetCurrentNetworkThreadPriority(const char* name) {
  // Keep the same instrumentation for A/B runs on the same binary.
  const char* setting = std::getenv("MINIRTC_NETWORK_PRIORITY");
  const bool enabled = !setting || std::string_view(setting) != "0";
  const auto logger = get_logger();
  const auto tid = spdlog::details::os::thread_id();
  [[maybe_unused]] const auto report = [&](int before, int after,
                                           int64_t error) {
    logger->debug(
        "Network priority: thread={} tid={} enabled={} before={} "
        "after={} error={}",
        name, tid, enabled, before, after, error);
  };

#if defined(_WIN32)
  const HANDLE thread = GetCurrentThread();
  const int current = GetThreadPriority(thread);
  if (current == THREAD_PRIORITY_ERROR_RETURN) {
    const DWORD error = GetLastError();
    logger->debug(
        "Network priority: thread={} tid={} GetThreadPriority failed error={}",
        name, tid, error);
    return;
  }
  constexpr int target = THREAD_PRIORITY_ABOVE_NORMAL;
  if (!enabled || current >= target) return report(current, current, 0);
  if (!SetThreadPriority(thread, target)) {
    const DWORD error = GetLastError();
    return report(current, current, error);
  }
  report(current, target, 0);
#elif defined(__APPLE__)
  const auto current = qos_class_self();
  constexpr auto target = QOS_CLASS_USER_INITIATED;
  // Respect an explicitly backgrounded worker, including on mobile.
  if (!enabled || current == QOS_CLASS_BACKGROUND || current >= target) {
    return report(current, current, 0);
  }
  const int error = pthread_set_qos_class_self_np(target, 0);
  report(current, error ? current : target, error);
#elif defined(__OHOS__)
#if __has_include(<qos/qos.h>)
  // API 12+. MiniRTC is also linked statically into apps without libqos.
  void* library = dlopen("libqos.so", RTLD_LAZY | RTLD_LOCAL);
  if (library) {
    auto get = reinterpret_cast<decltype(&OH_QoS_GetThreadQoS)>(
        dlsym(library, "OH_QoS_GetThreadQoS"));
    auto set = reinterpret_cast<decltype(&OH_QoS_SetThreadQoS)>(
        dlsym(library, "OH_QoS_SetThreadQoS"));
    QoS_Level current;
    if (get && set && get(&current) == 0) {
      const auto target =
          enabled ? std::max(current, QOS_USER_INITIATED) : current;
      const int error = target == current ? 0 : set(target);
      dlclose(library);
      return report(current, error ? current : target, error);
    }
    dlclose(library);
  }
#endif
  logger->debug("Network priority: thread={} tid={} no thread QoS available",
                name, tid);
#elif defined(__linux__)
  // On Linux (including Android), PRIO_PROCESS with who=0 selects the
  // calling kernel thread. A successful getpriority can also return -1.
  errno = 0;
  const int current = getpriority(PRIO_PROCESS, 0);
  if (current == -1 && errno != 0) {
    const int error = errno;
    logger->debug(
        "Network priority: thread={} tid={} getpriority failed errno={}", name,
        tid, error);
    return;
  }
#if defined(__ANDROID__)
  constexpr int target = -4;
#else
  constexpr int target = -5;
#endif
  if (!enabled || current <= target) return report(current, current, 0);
  // EPERM/EACCES are expected in unprivileged processes. Never retry or
  // switch to a real-time scheduler.
  const int error = setpriority(PRIO_PROCESS, 0, target) == 0 ? 0 : errno;
  report(current, error ? current : target, error);
#else
  logger->debug("Network priority: thread={} tid={} unsupported platform", name,
                tid);
#endif
}

NetworkWakeupStats::NetworkWakeupStats(const char* name)
    : name_(name), enabled_(get_logger()->should_log(spdlog::level::debug)) {}

NetworkWakeupStats::~NetworkWakeupStats() {
  if (count_) Report();
}

void NetworkWakeupStats::Record(int64_t deadline_us, int64_t now_us) {
  const int64_t late_us = std::max<int64_t>(0, now_us - deadline_us);
  constexpr int64_t kReportIntervalUs = 10'000'000;
  if (!count_) report_at_us_ = deadline_us + kReportIntervalUs;
  samples_[count_++] = late_us;
  sum_us_ += late_us;
  if (late_us >= max_us_) {
    max_us_ = late_us;
    max_deadline_us_ = deadline_us;
  }
  if (now_us >= report_at_us_ || count_ == samples_.size()) Report();
}

void NetworkWakeupStats::Report() {
  const auto p95 = samples_.begin() + (count_ * 95 - 1) / 100;
  std::nth_element(samples_.begin(), p95, samples_.begin() + count_);
  get_logger()->debug(
      "Network wake lateness: thread={} tid={} samples={} avg_us={} p95_us={} "
      "max_us={} worst_deadline_us={} worst_wake_us={}",
      name_, spdlog::details::os::thread_id(), count_, sum_us_ / count_, *p95,
      max_us_, max_deadline_us_, max_deadline_us_ + max_us_);
  count_ = 0;
  sum_us_ = max_us_ = 0;
}

}  // namespace minirtc
