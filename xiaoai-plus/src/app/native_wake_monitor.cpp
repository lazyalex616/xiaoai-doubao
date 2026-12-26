#include "app/native_wake_monitor.hpp"

#include <fstream>
#include <sys/stat.h>

namespace xiaoai_plus::app {

NativeWakeMonitor::NativeWakeMonitor(std::function<void()> on_wake, std::string path,
                                     std::chrono::milliseconds stale_after)
    : on_wake_(std::move(on_wake)), path_(std::move(path)), stale_after_(stale_after) {}

NativeWakeMonitor::~NativeWakeMonitor() { Stop(); }

void NativeWakeMonitor::Start() {
  stop_.store(false);
  thread_ = std::thread([this] { Loop(); });
}

void NativeWakeMonitor::Stop() {
  stop_.store(true);
  if (thread_.joinable()) thread_.join();
}

bool NativeWakeMonitor::Blocked() const {
  std::lock_guard<std::mutex> lock(mu_);
  return Clock::now() < hold_until_;
}

void NativeWakeMonitor::ObserveLine(const std::string& line) {
  // Only the real wake event from the native PNS process opens the interlock.
  const bool pns_wake = line.find("mipns-xiaomi[") != std::string::npos &&
                        line.find("send real_wakeup event") != std::string::npos;
  const bool native_asr_start = line.find("wakeup.sh: asrstart") != std::string::npos;
  if (pns_wake || native_asr_start) {
    bool first = false;
    {
      std::lock_guard<std::mutex> lock(mu_);
      first = !native_active_ || Clock::now() >= hold_until_;
      native_active_ = true;
      // Log rotation or a dropped asrend must not disable local wake forever.
      hold_until_ = Clock::now() + stale_after_;
    }
    if (first && on_wake_) on_wake_();
  } else if (line.find("wakeup.sh: asrend") != std::string::npos) {
    std::lock_guard<std::mutex> lock(mu_);
    if (native_active_) {
      native_active_ = false;
      if (Clock::now() < hold_until_) hold_until_ = Clock::now() + std::chrono::seconds(5);
    }
  }
}

void NativeWakeMonitor::Loop() {
  ino_t inode = 0;
  std::streamoff offset = 0;
  std::string partial;
  while (!stop_.load()) {
    struct stat st {};
    if (stat(path_.c_str(), &st) == 0) {
      if (inode == 0) {
        inode = st.st_ino;
        offset = st.st_size;  // Ignore old or rotated history.
        partial.clear();
      } else if (inode != st.st_ino || st.st_size < offset) {
        inode = st.st_ino;
        offset = 0;  // Inspect new lines written during rotation.
        partial.clear();
      } else if (st.st_size > offset) {
        std::ifstream file(path_, std::ios::binary);
        if (file) {
          file.seekg(offset);
          char buf[4096];
          while (file && !stop_.load()) {
            file.read(buf, sizeof(buf));
            const auto n = file.gcount();
            if (n <= 0) break;
            offset += n;
            partial.append(buf, static_cast<size_t>(n));
            size_t end;
            while ((end = partial.find('\n')) != std::string::npos) {
              ObserveLine(partial.substr(0, end));
              partial.erase(0, end + 1);
            }
            if (partial.size() > 16384) partial.clear();
          }
        }
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
}

}  // namespace xiaoai_plus::app
