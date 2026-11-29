#ifndef _THREAD_BASE_H_
#define _THREAD_BASE_H_

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string>
#include <thread>

namespace minirtc {

class ThreadBase {
 public:
  ThreadBase();
  virtual ~ThreadBase();

 public:
  void Start();
  void Stop();

  void Pause();
  void Resume();

  void SetPeriod(std::chrono::milliseconds period);
  void SetThreadName(const std::string& name);
  std::string GetThreadName();

  virtual bool Process() = 0;

 protected:
  void RequestProcess(
      std::chrono::milliseconds delay = std::chrono::milliseconds::zero());

 private:
  void Run();

 private:
  std::thread thread_;
  std::chrono::milliseconds period_;
  std::string thread_name_;

  std::condition_variable cv_;
  std::mutex cv_mtx_;
  using Clock = std::chrono::steady_clock;
  Clock::time_point requested_at_ = Clock::time_point::max();

  std::atomic<bool> running_;
  std::atomic<bool> pause_;
};
}  // namespace minirtc

#endif
