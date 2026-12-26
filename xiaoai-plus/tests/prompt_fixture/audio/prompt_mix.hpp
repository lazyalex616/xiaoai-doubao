#pragma once
// Only the host-side monitor integration test sees this include directory.
#include <atomic>
#include <cassert>

namespace xiaoai_plus::audio {
class PromptMix final {
 public:
  static inline std::atomic<unsigned> begins{0}, ends{0};
  bool Available() const { return true; }
  bool Begin(int timeout_ms) {
    assert(!active_ && timeout_ms>0 && timeout_ms<=10000);
    ++begins;
    return active_=true;
  }
  bool Active() const { return active_; }
  static inline std::atomic<bool> restored{true};
  bool End() {
    if (active_) ++ends;
    active_=false;
    return restored;
  }
 private:
  bool active_=false;
};
}
