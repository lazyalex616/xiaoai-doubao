#include "app/native_wake_monitor.hpp"

#include <fstream>
#include <string_view>
#include <sys/time.h>
#include <ctime>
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

// The device emits local syslog timestamps with microsecond precision.
// Reject queued or rotated history even when all the identifiers match.
static bool Fresh(const std::string& line) {
  if (line.size() < 29 || line.compare(22,6," OH2P ") || line[15] != '.') return false;
  timeval wall{};
  if (gettimeofday(&wall,nullptr)) return false;
  std::tm calendar{};
  if (!localtime_r(&wall.tv_sec,&calendar)) return false;
  char stamp[32]{};
  for (int delay : {0,1}) {
    auto sec = wall.tv_sec - delay;
    if (!localtime_r(&sec,&calendar) ||
        !std::strftime(stamp,sizeof stamp,"%b %e %H:%M:%S",&calendar)) return false;
    if (line.compare(0,15,stamp)) continue;
    long micros = 0;
    for (int i=16;i<22;++i) {
      if (line[i]<'0' || line[i]>'9') return false;
      micros=micros*10+(line[i]-'0');
    }
    const long age=delay*1000000L + wall.tv_usec - micros;
    return age>=0 && age<105000;
  }
  return false;
}

void NativeWakeMonitor::CancelAck() {
  pending_ = Unknown;
  ack_.Cancel();
}

void NativeWakeMonitor::Release(bool finished) {
  const bool started = confirm_by_ == Clock::time_point{};
  if (holding_ && mix_.End() && finished && started && replace_) {
    // Allow a second response segment or interruption to cancel the cue.
    pending_ = holding_;
    due_ = Clock::now() + std::chrono::milliseconds(180);
  }
  holding_ = Unknown;
  replace_ = false;
  confirm_by_ = {};
}

void NativeWakeMonitor::TickAck() {
  if (ack_.Completed()) ++acknowledged_;
  if (!pending_) return;
  const auto now = Clock::now();
  if (now < due_) return;
  if (!holding_ && !stop_.load() && now - due_ < std::chrono::milliseconds(400) &&
      (pending_ & (modes_.load() >> 5)) && !ack_.Begin()) ack_ready_.store(false);
  pending_ = Unknown;
}

void NativeWakeMonitor::HandlePrompt(const std::string& line) {
  if (!capable_.load()) return;
  const auto now=Clock::now();
  const auto pns=PromptPolicy::Payload(line,"mipns-xiaomi");
  const auto modes = modes_.load();
  const auto decision = policy_.Observe(line, now, modes & All, modes >> 5);
  const auto media = PromptPolicy::Payload(line, "mediaplayer");
  const bool cleanup = media.substr(0, 19) == "clearTTSFile start,";
  const bool start = pns.find("enter notify do play tts start!") != std::string_view::npos;
  if ((decision.release && !cleanup) || decision.suppress || start ||
      media.find("mi_play_url,url:") == 0) CancelAck();
  if (decision.release) {
    const bool finished = pns.find("enter notify do play tts finish!") != std::string_view::npos;
    Release(finished && holding_ && Fresh(line));
  }
  const bool replace = (decision.suppress & (modes >> 5)) != 0;
  if (decision.suppress && !holding_ && Blocked() && Fresh(line) &&
      (!replace || (AckReady() && ack_.Available())) &&
      modes == modes_.load() && mix_.Begin(decision.duration_ms)) {
    replace_ = replace;
    holding_=decision.suppress;
    confirm_by_=now+std::chrono::milliseconds(440);
  }
  if (holding_ && start) {
    if (confirm_by_==Clock::time_point{} || now>confirm_by_ || !Fresh(line) || !mix_.Active()) {
      Release();
    } else {
      ++suppressed_;
      confirm_by_={};
    }
  }
}

void NativeWakeMonitor::Loop() {
  ino_t inode = 0;
  std::streamoff offset = 0;
  std::string partial;
  auto next_check=Clock::time_point{};
  while (!stop_.load()) {
    auto now=Clock::now();
    if (enabled_.load() && now>=next_check && !holding_) {
      ack_ready_.store(ack_.Available());
      capable_.store(mix_.Available());
      next_check=now+std::chrono::seconds(20);
    }
    if (holding_ && ((holding_ & modes_.load()) || !mix_.Active() ||
        replace_ != bool(holding_ & (modes_.load() >> 5)) ||
        (confirm_by_!=Clock::time_point{} && now>confirm_by_))) Release();
    struct stat st {};
    if (stat(path_.c_str(), &st) == 0) {
      if (inode == 0) {
        inode = st.st_ino;
        offset = st.st_size;  // Ignore old or rotated history.
        partial.clear();
      } else if (inode != st.st_ino || st.st_size < offset) {
        inode = st.st_ino;
        offset = 0;  // Inspect new lines written during rotation.
        Release();
        CancelAck();
        policy_.Reset();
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
              auto line=partial.substr(0,end);
              ObserveLine(line);
              if (enabled_.load()) HandlePrompt(line);
              partial.erase(0, end + 1);
            }
            if (partial.size() > 16384) partial.clear();
          }
        }
      }
      if (!stop_.load()) TickAck();
    } else {
      Release();
      CancelAck();
      policy_.Reset();
    }
    const bool quick=enabled_.load() && (holding_ || pending_ || Blocked());
    std::this_thread::sleep_for(std::chrono::milliseconds(quick ? 12 : 100));
  }
  Release();
  CancelAck();
  capable_.store(false);
}

}  // namespace xiaoai_plus::app
