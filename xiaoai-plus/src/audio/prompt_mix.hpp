#pragma once

#include <cerrno>
#include <cstdint>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sound/asound.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace xiaoai_plus::audio {
namespace prompt_mix {

struct Stereo {
  long left = 0;
  long right = 0;
  bool Silent() const noexcept { return left == 0 && right == 0; }
};

// The child performs only bounded, allocation-free operations and Linux
// syscalls. Keep ALSA userspace, loggers and C++ runtime locks out of it.
class Softvol {
 public:
  bool Open() noexcept {
    fd_ = open("/dev/snd/controlC0", O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd_ < 0) return false;
    snd_ctl_elem_info info{};
    info.id.iface = SNDRV_CTL_ELEM_IFACE_MIXER;
    constexpr char name[] = "mysoftvol";
    for (unsigned i = 0; i < sizeof(name); ++i) info.id.name[i] = name[i];
    if (!Control(SNDRV_CTL_IOCTL_ELEM_INFO, &info) || !info.id.numid ||
        info.type != SNDRV_CTL_ELEM_TYPE_INTEGER || info.count != 2 ||
        info.value.integer.min != 0 || info.value.integer.max != 255 ||
        (info.access & SNDRV_CTL_ELEM_ACCESS_READWRITE) != SNDRV_CTL_ELEM_ACCESS_READWRITE ||
        (info.access & SNDRV_CTL_ELEM_ACCESS_INACTIVE)) {
      Close();
      return false;
    }
    id_ = info.id;
    return true;
  }

  bool Close() noexcept {
    const int fd = fd_;
    fd_ = -1;
    return fd >= 0 && close(fd) == 0;
  }
  int Fd() const noexcept { return fd_; }
  bool Lock() noexcept { return Control(SNDRV_CTL_IOCTL_ELEM_LOCK, &id_); }
  bool Unlock() noexcept { return Control(SNDRV_CTL_IOCTL_ELEM_UNLOCK, &id_); }
  bool Subscribe() noexcept {
    int subscribe = 1;
    return Control(SNDRV_CTL_IOCTL_SUBSCRIBE_EVENTS, &subscribe);
  }
  bool Read(Stereo& value) noexcept {
    snd_ctl_elem_value element{};
    element.id = id_;
    if (!Control(SNDRV_CTL_IOCTL_ELEM_READ, &element)) return false;
    value = {element.value.integer.value[0], element.value.integer.value[1]};
    return value.left >= 0 && value.left <= 255 && value.right >= 0 && value.right <= 255;
  }
  bool Write(Stereo value) noexcept {
    snd_ctl_elem_value element{};
    element.id = id_;
    element.value.integer.value[0] = value.left;
    element.value.integer.value[1] = value.right;
    return Control(SNDRV_CTL_IOCTL_ELEM_WRITE, &element);
  }

  // Some drivers notify INFO on our own LOCK/UNLOCK. Only a pure INFO
  // notification is harmless. VALUE|INFO may include a change back to zero.
  static bool Revokes(const snd_ctl_event& event, unsigned numid) noexcept {
    if (event.type != SNDRV_CTL_EVENT_ELEM) return true;
    return event.data.elem.id.numid == numid &&
           event.data.elem.mask != SNDRV_CTL_EVENT_MASK_INFO;
  }

  // Unrelated controls on card 0 do not revoke the lease. Never assume
  // ownership after an event error.
  bool Changed() noexcept {
    for (int i = 0; i < 64; ++i) {
      snd_ctl_event event{};
      const auto n = read(fd_, &event, sizeof(event));
      if (n < 0 && errno == EAGAIN) return false;
      if (n < 0 && errno == EINTR) continue;
      if (n != static_cast<ssize_t>(sizeof(event)) || Revokes(event, id_.numid)) return true;
    }
    return true;
  }

 private:
  bool Control(unsigned long request, void* data) noexcept {
    return syscall(SYS_ioctl, fd_, request, data) == 0;
  }
  int fd_ = -1;
  snd_ctl_elem_id id_{};
};

inline std::int64_t Millis() noexcept {
  timespec now{};
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) return -1;
  return static_cast<std::int64_t>(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

// Lock only around the two read-modify-write transactions, never while
// waiting. Other mixer clients retain control throughout the muted interval.
template<class Mixer>
class Lease {
 public:
  explicit Lease(Mixer& mixer) noexcept : mixer_(mixer) {}

  bool Mute() noexcept {
    if (!mixer_.Lock()) return false;
    if (!mixer_.Read(original_) || original_.Silent() || !mixer_.Write({})) {
      mixer_.Unlock();
      return false;
    }
    // Subscribe before releasing the lock, after our own change was sent.
    Stereo actual;
    if (!mixer_.Subscribe() || !mixer_.Read(actual) || !actual.Silent() || !mixer_.Unlock()) {
      // Still exclusive. The file close releases the lock if unlock failed.
      for (int attempt = 0; attempt < 4; ++attempt) {
        if (attempt) (void)poll(nullptr, 0, 1);
        if (mixer_.Write(original_)) break;
      }
      mixer_.Unlock();
      return false;
    }
    owns_ = true;
    return true;
  }

  bool Observe() noexcept {
    if (owns_ && mixer_.Changed()) owns_ = false;
    return owns_;
  }

  bool Restore() noexcept {
    for (int attempt = 0; attempt < 4 && owns_; ++attempt) {
      if (attempt) (void)poll(nullptr, 0, 2);
      if (!mixer_.Lock()) continue;
      Stereo actual;
      if (Observe() && mixer_.Read(actual)) {
        if (!actual.Silent()) {
          owns_ = false;
        } else if (mixer_.Write(original_)) {
          // Do not write again on a failed readback. The control may already
          // have changed, and our own WRITE can now generate a VALUE event.
          owns_ = false;
          const bool verified = mixer_.Read(actual) && actual.left == original_.left &&
                                actual.right == original_.right;
          return mixer_.Unlock() && verified && attempt == 0;
        }
      }
      if (!mixer_.Unlock()) break;
    }
    return false;
  }

 private:
  Mixer& mixer_;
  Stereo original_{};
  bool owns_ = false;
};

inline bool ParentPresent(int pipe, pid_t parent) noexcept {
  pollfd p{pipe, POLLIN, 0};
  return getppid() == parent && poll(&p, 1, 0) == 0;
}

// Do not retain the caller's sockets, pipes or sound device handles. Old
// kernels lack close_range, and scanning the entire fd limit can be costly.
inline bool CloseInherited(int stop, int ready) noexcept {
  const int dir = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dir < 0) return false;
  struct Entry {
    std::uint64_t ino;
    std::int64_t off;
    unsigned short size;
    unsigned char type;
    char name[1];
  };
  alignas(Entry) char buf[2048];
  for (;;) {
    const long n = syscall(SYS_getdents64, dir, buf, sizeof(buf));
    if (n <= 0) {
      close(dir);
      return n == 0;
    }
    for (long offset = 0; offset < n;) {
      auto* entry = reinterpret_cast<const Entry*>(buf + offset);
      const char* p = entry->name;
      if (*p >= '0' && *p <= '9') {
        int fd = 0;
        while (*p >= '0' && *p <= '9') fd = fd * 10 + (*p++ - '0');
        if (fd != dir && fd != stop && fd != ready) close(fd);
      }
      offset += entry->size;
    }
  }
}

// This process is both the only writer and the watchdog. A crash in the
// caller, even between the mute and the acknowledgement, closes its pipe.
template<class Mixer>
inline bool Watch(Mixer& mixer, int stop, int ready, pid_t parent, std::int64_t until) noexcept {
  sigset_t blocked;
  if (sigfillset(&blocked) || sigprocmask(SIG_BLOCK, &blocked, nullptr)) return false;
  if (!CloseInherited(stop, ready) || !ParentPresent(stop, parent) || !mixer.Open()) return false;
  Lease<Mixer> lease(mixer);
  const auto now = Millis();
  if (now >= 0 && now < until && ParentPresent(stop, parent) && lease.Mute()) {
    const char ack = 1;
    bool released = false;
    if (write(ready, &ack, 1) == 1) {
      while (lease.Observe() && getppid() == parent) {
        const auto t = Millis();
        if (t < 0 || t >= until) break;
        // Also check the parent ID if another short-lived fork inherited a
        // copy of the control pipe before its exec.
        const int ms = until - t > 25 ? 25 : static_cast<int>(until - t);
        pollfd fds[] = {{stop, POLLIN, 0}, {mixer.Fd(), POLLIN, 0}};
        const int rc = poll(fds, 2, ms);
        if (rc < 0 || (fds[1].revents & (POLLERR | POLLHUP | POLLNVAL))) break;
        if (fds[0].revents) {
          char byte;
          released = fds[0].revents == POLLHUP && read(stop, &byte, 1) == 0 &&
                     getppid() == parent;
          break;
        }
      }
    }
    const bool restored = lease.Restore();
    const auto done = Millis();
    if (released && restored && done >= now && done < until && getppid() == parent) {
      const char receipt = 2;
      (void)write(ready, &receipt, 1);
    }
  }
  return mixer.Close();
}

template<class Mixer>
class Owner {
 public:
  Owner() = default;
  Owner(const Owner&) = delete;
  Owner& operator=(const Owner&) = delete;
  ~Owner() { End(); }

  bool Available() noexcept {
    if (Active()) return true;
    Mixer probe;
    if (!probe.Open()) return false;
    Stereo value;
    const bool available = probe.Read(value) && probe.Subscribe();
    probe.Close();
    return available;
  }

  bool Begin(int max_ms) noexcept {
    if (max_ms < 1 || max_ms > 10000 || Active() || pid_ > 0) return false;
    const auto start = Millis();
    if (start < 0) return false;
    int stop[2], ready[2];
    if (pipe2(stop, O_CLOEXEC | O_NONBLOCK)) return false;
    if (pipe2(ready, O_CLOEXEC | O_NONBLOCK)) {
      close(stop[0]); close(stop[1]);
      return false;
    }
    const pid_t parent = getpid();
    Mixer mixer;
    pid_ = fork();
    if (pid_ == 0) {
      close(stop[1]); close(ready[0]);
      _exit(Watch(mixer, stop[0], ready[1], parent, start + max_ms) ? 0 : 1);
    }
    close(stop[0]); close(ready[1]);
    if (pid_ < 0) {
      close(stop[1]); close(ready[0]);
      return false;
    }
    stop_ = stop[1];
    until_ = start + max_ms;
    pollfd p{ready[0], POLLIN, 0};
    char ack = 0;
    const int delay = max_ms < 20 ? max_ms : 20;
    const bool armed = poll(&p, 1, delay) > 0 && (p.revents & POLLIN) &&
                       read(ready[0], &ack, 1) == 1 && ack == 1;
    receipt_ = ready[0];
    if (!armed) End();
    return armed && Active();
  }

  bool Active() noexcept {
    if (pid_ <= 0) return false;
    const auto r = waitpid(pid_, nullptr, WNOHANG);
    if (r == pid_ || (r < 0 && errno == ECHILD)) {
      pid_ = -1;
      ClosePipe();
      CloseReceipt();
    }
    return stop_ >= 0;
  }

  bool End() noexcept {
    const auto start = Millis();
    bool normal = ClosePipe();
    bool complete = false;
    // Never kill the recovery worker. It owns the only saved volume.
    for (int i = 0; pid_ > 0 && i <= 12; ++i) {
      int status = 0;
      const auto r = waitpid(pid_, &status, WNOHANG);
      if (r == pid_) {
        pid_ = -1;
        complete = WIFEXITED(status) && WEXITSTATUS(status) == 0;
        break;
      }
      if (r < 0) {
        normal = false;
        if (errno == ECHILD) { pid_ = -1; break; }
      }
      if (i < 12 && poll(nullptr, 0, 1) < 0) normal = false;
    }
    char reply[2]{};
    const auto done = Millis();
    const bool ok = normal && complete && start >= 0 && done >= start &&
                    done - start <= 12 && done < until_ && receipt_ >= 0 &&
                    read(receipt_, reply, sizeof(reply)) == 1 && reply[0] == 2;
    CloseReceipt();
    return ok;
  }

 private:
  bool ClosePipe() noexcept {
    const int fd = stop_;
    stop_ = -1;
    return fd >= 0 && close(fd) == 0;
  }
  void CloseReceipt() noexcept {
    if (receipt_ >= 0) close(receipt_);
    receipt_ = -1;
  }
  int stop_ = -1;
  int receipt_ = -1;
  std::int64_t until_ = 0;
  pid_t pid_ = -1;
};
}  // namespace prompt_mix

class PromptMix final : public prompt_mix::Owner<prompt_mix::Softvol> {};
}  // namespace xiaoai_plus::audio
