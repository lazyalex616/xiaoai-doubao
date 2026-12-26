#pragma once

#ifdef OH2P_HOST_SIM
// The four-case probe runs the real player against a private ALSA null sink.
#include "../../../src/audio/prompt_ack.hpp"
#else
#include <atomic>
namespace xiaoai_plus::audio {
class PromptAck final {
 public:
  static inline std::atomic<bool> available{true}, success{true};
  static inline std::atomic<int> plays{0};
  bool Available() const { return available; }
  bool Begin() {
    ++plays;
    active_ = true;
    return true;
  }
  bool Completed() {
    const bool result = active_ && success;
    active_ = false;
    return result;
  }
  void Cancel() { active_ = false; }
 private:
  bool active_ = false;
};
}  // namespace xiaoai_plus::audio
#endif
