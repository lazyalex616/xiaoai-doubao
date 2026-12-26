#pragma once

#include "app/prompt_policy.hpp"
#include "audio/prompt_mix.hpp"
#include <atomic>
#include <chrono>
#include <functional>
#include <mutex>
#include <string>
#include <thread>

namespace xiaoai_plus::app {

// Follows the existing OH2P syslog. Never reads historic lines on startup.
class NativeWakeMonitor {
 public:
  using Clock = std::chrono::steady_clock;
  explicit NativeWakeMonitor(std::function<void()> on_wake,
                             std::string path = "/tmp/log/messages",
                             std::chrono::milliseconds stale_after = std::chrono::seconds(45));
  ~NativeWakeMonitor();
  void Start();
  void Stop();
  void ObserveLine(const std::string& line);
  // Before the first authenticated settings reply all native speech passes through.
  void SetPrompts(unsigned speak) { speak_.store(speak & All); enabled_.store(true); }
  unsigned Capabilities() const { return capable_.load() ? All : 0u; }
  unsigned Suppressed() const { return suppressed_.load(); }
  bool Blocked() const;

 private:
  void Loop();
  void Release();
  void HandlePrompt(const std::string& line);
  std::atomic<bool> enabled_{false}, capable_{false};
  std::atomic<unsigned> speak_{All}, suppressed_{0};
  PromptPolicy policy_;
  audio::PromptMix mix_;  // Only the log follower accesses the mixer.
  unsigned holding_ = Unknown;
  Clock::time_point confirm_by_{};
  std::function<void()> on_wake_;
  std::string path_;
  std::atomic<bool> stop_{false};
  std::thread thread_;
  mutable std::mutex mu_;
  const std::chrono::milliseconds stale_after_;
  bool native_active_{false};
  Clock::time_point hold_until_{};
};

}  // namespace xiaoai_plus::app
