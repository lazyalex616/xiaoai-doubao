#pragma once

#include <cerrno>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace xiaoai_plus::audio {

// Private, fixed local clip. No network or text-to-speech call and no blocking
// wait on the log follower's normal path. Only this owner reaps its player.
class PromptAck final {
 public:
  using Clock = std::chrono::steady_clock;
  PromptAck() = default;
  PromptAck(const PromptAck&) = delete;
  PromptAck& operator=(const PromptAck&) = delete;
  ~PromptAck() {
    Cancel();
    if (pid_ > 0) {
      while (waitpid(pid_, nullptr, 0) < 0 && errno == EINTR) {}
    }
  }

  static bool Available() {
    const int fd = Open();
    if (fd < 0) return false;
    close(fd);
    return access(Player, X_OK) == 0;
  }

  bool Begin() {
    if (pid_ > 0) return false;
    const int fd = Open();
    if (fd < 0) return false;
    const char* args[] = {Player, "-q", "-D", "Playback", "-t", "raw",
                          "-f", "S16_LE", "-r", "24000", "-c", "1",
                          "--buffer-size", "1440", "--period-size", "360", nullptr};
    posix_spawn_file_actions_t actions{};
    pid_t child = -1;
    int rc = posix_spawn_file_actions_init(&actions);
    if (!rc) {
      rc = posix_spawn_file_actions_adddup2(&actions, fd, STDIN_FILENO);
      if (!rc) rc = posix_spawn(&child, Player, &actions, nullptr,
                                const_cast<char**>(args), environ);
      posix_spawn_file_actions_destroy(&actions);
    }
    close(fd);
    if (rc || child <= 0) return false;
    pid_ = child;
    until_ = Clock::now() + std::chrono::seconds(2);
    return true;
  }

  void Cancel() {
    if (pid_ > 0 && until_ != Clock::time_point{}) {
      until_ = {};
      // Only our unreaped audio child, never the stock player.
      kill(pid_, SIGKILL);
    }
  }

  bool Completed() {
    if (pid_ <= 0) return false;
    int status = 0;
    const auto r = waitpid(pid_, &status, WNOHANG);
    if (r == pid_) {
      pid_ = -1;
      return until_ != Clock::time_point{} && WIFEXITED(status) && WEXITSTATUS(status) == 0;
    }
    if (r < 0 && errno == ECHILD) pid_ = -1;
    else if (Clock::now() >= until_) Cancel();
    return false;
  }

 private:
  static constexpr const char* Player = "/usr/bin/aplay";
  static int Open() {
    const int fd = open("/data/xiaoai-plus/ack.pcm", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return -1;
    struct stat st{};
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
        !(st.st_mode & 0077) && st.st_size == 30720) return fd;
    close(fd);
    return -1;
  }

  pid_t pid_ = -1;
  Clock::time_point until_{};
};
}  // namespace xiaoai_plus::audio
