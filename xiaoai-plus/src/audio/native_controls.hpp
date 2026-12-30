#pragma once

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <string>

#include <nlohmann/json.hpp>

namespace xiaoai_plus::audio {
namespace native_controls {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

// OH2P puts ubus in /bin. Keep arguments and the environment separate from
// the incoming message, and bound both the response and the child lifetime.
inline Json Capture(char* const argv[], Clock::time_point deadline) {
  std::string output;
  constexpr size_t limit = 32768;
  output.reserve(limit);
  if (Clock::now() >= deadline) return nullptr;
  int fds[2];
  if (pipe2(fds, O_CLOEXEC) != 0) return nullptr;
  const int flags = fcntl(fds[0], F_GETFL);
  posix_spawn_file_actions_t io;
  if (fds[0] < 3 || flags < 0 || fcntl(fds[0], F_SETFL, flags | O_NONBLOCK) != 0 ||
      posix_spawn_file_actions_init(&io) != 0) {
    close(fds[0]);
    close(fds[1]);
    return nullptr;
  }
  char* env[] = {nullptr};
  pid_t pid = -1;
  const bool started =
      posix_spawn_file_actions_adddup2(&io, fds[1], STDOUT_FILENO) == 0 &&
      posix_spawn_file_actions_addopen(&io, STDIN_FILENO, "/dev/null", O_RDONLY, 0) == 0 &&
      posix_spawn_file_actions_addopen(&io, STDERR_FILENO, "/dev/null", O_WRONLY, 0) == 0 &&
      posix_spawn(&pid, argv[0], &io, nullptr, argv, env) == 0;
  posix_spawn_file_actions_destroy(&io);
  close(fds[1]);
  if (!started || pid <= 0) { close(fds[0]); return nullptr; }

  bool eof = false, exited = false;
  int status = 0;
  while (Clock::now() < deadline) {
    if (!eof) {
      char buffer[2048];
      const auto n = read(fds[0], buffer, sizeof(buffer));
      if (n > 0) {
        if (output.size() + static_cast<size_t>(n) > limit) break;
        output.append(buffer, static_cast<size_t>(n));
        continue;
      }
      if (n == 0) eof = true;
      else if (errno != EINTR && errno != EAGAIN) break;
    }
    if (!exited) {
      const auto r = waitpid(pid, &status, WNOHANG);
      if (r < 0 && errno != EINTR) { close(fds[0]); return nullptr; }
      exited = r == pid;
    }
    if (eof && exited) break;
    pollfd fd{eof ? -1 : fds[0], POLLIN, 0};
    if (poll(&fd, 1, eof ? 3 : 20) < 0 && errno != EINTR) break;
  }
  close(fds[0]);
  if (!exited) {
    // Never signal a PID after it has been reaped.
    if (waitpid(pid, nullptr, WNOHANG) == 0) {
      kill(pid, SIGKILL);
      for (int i = 0; i < 20; ++i) {
        const auto r = waitpid(pid, nullptr, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) break;
        (void)poll(nullptr, 0, 5);
      }
    }
    return nullptr;
  }
  if (!eof || !WIFEXITED(status) || WEXITSTATUS(status) != 0) return nullptr;
  return Json::parse(output, nullptr, false);
}

inline Json Ubus(std::string method, const Json& args, Clock::time_point deadline) {
  char path[] = "/bin/ubus", flag[] = "-t", timeout[] = "1";
  char command[] = "call";
  std::string service;
  if (method == "player_get_context" || method == "player_get_play_status" ||
      method == "player_set_volume" || method == "player_play_operation") service = "mediaplayer";
  else if (method == "query" || method == "create") service = "alarm";
  else if (method == "status") service = "nightmode";
  else if (method == "tts_vendor_show") service = "mibrain";
  else if (method == "ai_service") { service = "mibrain"; timeout[0] = '5'; }
  else return nullptr;
  auto payload = args.dump();
  char* argv[] = {path, flag, timeout, command, service.data(), method.data(), payload.data(), nullptr};
  const auto budget = std::chrono::milliseconds(method == "ai_service" ? 5100 : 1100);
  return Capture(argv, std::min(deadline, Clock::now() + budget));
}

inline bool Integer(const Json& n, int max) {
  return n.is_number_integer() && n >= 0 && n <= max;
}

inline Json Info(const Json& reply, bool require_code = true) {
  if (!reply.is_object() || !reply.contains("info") ||
      (require_code && !reply.contains("code")) ||
      (reply.contains("code") && !Integer(reply.at("code"), 0))) return nullptr;
  const auto& raw = reply.at("info");
  return raw.is_string() ? Json::parse(raw.get_ref<const std::string&>(), nullptr, false) : raw;
}

inline int ReadInfo(const Json& reply, const char* field, int max) {
  const auto info = Info(reply, false);
  if (!info.is_object() || !info.contains(field) || !Integer(info.at(field), max)) return -1;
  return info.at(field).get<int>();
}

inline Json Night(const Json& info) {
  Json data = Json::object();
  for (const auto key : {"sleep_mode", "total", "light", "volume"}) {
    if (info.at(key) != "night" && info.at(key) != "normal") return nullptr;
    data[key] = info.at(key);
  }
  for (const auto key : {"start", "stop"}) {
    const auto& s = info.at(key).get_ref<const std::string&>();
    if (s.size() != 5 || s[2] != ':' || s[0] < '0' || s[0] > '2' ||
        s[1] < '0' || s[1] > (s[0] == '2' ? '3' : '9') ||
        s[3] < '0' || s[3] > '5' || s[4] < '0' || s[4] > '9') return nullptr;
    data[key] = s;
  }
  return data;
}

inline Json Voice(const Json& info) {
  Json data = Json::object();
  for (const auto key : {"vendor", "language"}) {
    if (!info.at(key).is_array()) return nullptr;
    for (const auto& item : info.at(key)) {
      if (item.at("selected") != true) continue;
      if (data.contains(key)) return nullptr;
      const auto& label = item.contains("desc") && item.at("desc") != "" ? item.at("desc") : item.at("name");
      const auto& s = label.get_ref<const std::string&>();
      if (s.empty() || s.size() > 96 || std::any_of(s.begin(), s.end(),
          [](unsigned char c) { return c < 32 || c == 127; })) return nullptr;
      data[key] = s;
    }
    if (!data.contains(key)) return nullptr;
  }
  return data;
}

// Epoch seconds in, epoch seconds out. China Standard Time is UTC+08:00.
inline std::int64_t NextAlarm(std::int64_t now, int hour, int minute) {
  constexpr int offset = 8 * 3600;
  const auto target = ((now + offset) / 86400) * 86400 - offset + hour * 3600 + minute * 60;
  return target > now ? target : target + 86400;
}

inline Json ScheduleItem(const Json& item, bool alarm) {
  if (!Integer(item.at("timestamp"), INT32_MAX) || !Integer(item.at("volume"), 100)) return nullptr;
  Json data = {{"timestamp", item.at("timestamp")}, {"volume", item.at("volume")}};
  if (alarm) {
    if (!Integer(item.at("circle"), INT32_MAX) || !Integer(item.at("status"), INT32_MAX)) return nullptr;
    data["circle"] = item.at("circle");
    data["status"] = item.at("status");
  }
  return data;
}

template<class Call>
inline Json Schedule(const Json& msg, Call& call, Clock::time_point deadline, std::int64_t now) {
  const auto& action = msg.at("action");
  const bool create = action == "create_alarm" || action == "create_timer";
  const bool alarm = action == "alarms" || action == "create_alarm";
  const std::string type = alarm ? "alarm" : "timer";
  std::string created_id;
  std::int64_t target = 0;
  if (create) {
    if (alarm) {
      if (!Integer(msg.at("hour"), 23) || !Integer(msg.at("minute"), 59)) return nullptr;
    } else if (!Integer(msg.at("seconds"), 86400) || msg.at("seconds") == 0) return nullptr;
    const auto context = Info(call("player_get_context", Json::object(), deadline));
    if (!Integer(context.at("volume"), 100)) return nullptr;
    if (now < 0) now = std::time(nullptr);
    // The OH2P service accepts signed int32 timestamps. Reject an unset clock.
    if (now < 1577836800 || now > INT32_MAX) return nullptr;
    target = alarm ? NextAlarm(now, msg.at("hour").get<int>(), msg.at("minute").get<int>())
                   : now + msg.at("seconds").get<int>();
    if (target > INT32_MAX) return nullptr;
    Json args = {{"type", type}, {"timestamp", target}, {"volume", context.at("volume")},
                 {"event", "语音助手"}};
    if (alarm) args["circle"] = 0;
    const Json created = Info(call("create", args, deadline));
    created_id = created.at("baby_course").at("id").get<std::string>();
    if (created_id.empty() || created_id.size() > 256) return nullptr;
  }
  const auto info = Info(call("query", Json{{"type", type}}, deadline));
  const auto& items = info.at(type);
  if (!items.is_array()) return nullptr;
  if (create) {
    // Use the native ID only to verify the new entry. Do not send it to either cloud.
    for (const auto& item : items) {
      if (!item.contains("id") || item.at("id") != created_id) continue;
      const auto data = ScheduleItem(item, alarm);
      if (data.at("timestamp") != target || (alarm && data.at("circle") != 0)) return nullptr;
      return data;
    }
    return nullptr;
  }
  Json list = Json::array();
  for (const auto& item : items) {
    auto data = ScheduleItem(item, alarm);
    if (!data.is_object()) return nullptr;
    list.push_back(std::move(data));
  }
  std::sort(list.begin(), list.end(), [](const Json& a, const Json& b) {
    return a.at("timestamp") < b.at("timestamp");
  });
  if (list.size() > 10) list.erase(list.begin() + 10, list.end());
  return Json{{"count", items.size()}, {type + "s", std::move(list)}};
}

// Only these four fixed intents may reach the native language service. No
// text, device names or other parameters from either model pass through.
inline std::string LightCommand(const Json& msg) {
  const auto& room = msg.at("room");
  std::string lamp;
  for (const auto label : {"当前房间", "客厅", "卧室", "主卧", "次卧", "儿童房", "书房",
                           "厨房", "餐厅", "卫生间", "阳台", "走廊", "玄关", "全屋"}) {
    if (room == label) {
      lamp = room == "当前房间" ? "这里的灯" : std::string(label) + "灯";
      break;
    }
  }
  if (lamp.empty()) return {};
  const auto& action = msg.at("action");
  if (action == "light_on") return "打开" + lamp;
  if (action == "light_off") return "关闭" + lamp;
  const auto& value = msg.at("value");
  if (action == "brightness" && Integer(value, 100) && value >= 1)
    return "把" + lamp + "亮度调到" + std::to_string(value.get<int>()) + "%";
  if (action == "color_temp" && Integer(value, 6500) && value >= 1700)
    return "把" + lamp + "色温调到" + std::to_string(value.get<int>()) + "K";
  return {};
}

template<class Call>
inline Json Execute(const Json& msg, Call call, std::int64_t now = -1) {
  Json result = {{"type", "local.volume.result"}, {"call_id", ""}, {"ok", false}};
  try {
    if (!msg.is_object() || !msg.at("call_id").is_string()) return result;
    const auto& id = msg.at("call_id").get_ref<const std::string&>();
    if (id.empty() || id.size() > 128 ||
        id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.:") != std::string::npos)
      return result;
    result["call_id"] = id;
    if (msg.at("type") != "local.volume.request" || !msg.at("action").is_string()) return result;
    const auto& action = msg.at("action").get_ref<const std::string&>();
    const bool light_level = action == "brightness" || action == "color_temp";
    const bool light = light_level || action == "light_on" || action == "light_off";
    for (const auto& entry : msg.items()) {
      const auto& key = entry.key();
      if ((light && key == "room") || ((action == "set" || light_level) && key == "value") ||
          (action == "create_timer" && key == "seconds") ||
          (action == "create_alarm" && (key == "hour" || key == "minute"))) continue;
      if (key != "type" && key != "action" && key != "call_id" &&
          key != "event_id" && key != "question_id" && key != "response_id") return result;
    }
    if (light) {
      const auto command = LightCommand(msg);
      if (command.empty()) return result;
      const Json args = {{"nlp_text", command}, {"nlp", 1}, {"nlp_execute", 1}, {"tts", 0}, {"tts_play", 0}};
      const auto ack = call("ai_service", args, Clock::now() + std::chrono::milliseconds(5100));
      if (ack.is_object() && ack.contains("code") && Integer(ack.at("code"), 0)) {
        result["data"] = {{"submitted", true}, {"verified", false}};
        result["ok"] = true;
      }
      return result;
    }
    const auto deadline = Clock::now() + std::chrono::milliseconds(2400);
    if (action == "night_status" || action == "voice_status" || action == "alarms" ||
        action == "timers" || action == "create_timer" || action == "create_alarm") {
      Json data;
      if (action == "night_status") data = Night(Info(call("status", Json::object(), deadline)));
      else if (action == "voice_status") data = Voice(Info(call("tts_vendor_show", Json::object(), deadline)));
      else data = Schedule(msg, call, deadline, now);
      if (data.is_object()) {
        result["data"] = std::move(data);
        result["ok"] = true;
      }
      return result;
    }
    const bool media = action == "status" || action == "pause" || action == "play" ||
                       action == "next" || action == "prev";
    if (!media && action != "get" && action != "set" && action != "up" && action != "down") return result;
    if (action == "set" ? !Integer(msg.at("value"), 100) : msg.contains("value")) return result;
    const auto read = [&]() {
      const auto response = call(media ? "player_get_play_status" : "player_get_context",
                                 Json::object(), deadline);
      return ReadInfo(response, media ? "status" : "volume", media ? 3 : 100);
    };
    int target = -1;
    const bool write = action != "get" && action != "status";
    if (write) {
      Json args;
      if (media) {
        args = {{"action", action}, {"media", "common"}};
      } else {
        if (action == "set") {
          target = msg.at("value").get<int>();
        } else {
          const int before = read();
          if (before < 0) return result;
          target = std::clamp(before + (action == "up" ? 4 : -4), 0, 100);
          if (target == before) {
            result["value"] = before;
            result["at_limit"] = true;
            return result;
          }
        }
        args = {{"volume", target}, {"beep", 0}, {"tts_silence", true}};
      }
      const auto ack = call(media ? "player_play_operation" : "player_set_volume", args, deadline);
      if (!ack.is_object() || !ack.contains("code") || !Integer(ack.at("code"), 0)) return result;
    }
    const auto verified = [&](int actual) {
      if (actual < 0) return false;
      if (!write) return true;
      if (!media) return actual == target;
      // Track identity is not exposed by player_get_play_status. For skips we
      // can only verify that the command was accepted and playback is active.
      return actual == (action == "pause" ? 2 : 1);
    };
    int actual = read();
    if (write && actual >= 0 && !verified(actual) && Clock::now() < deadline) {
      (void)poll(nullptr, 0, 90);
      actual = read();  // Read again on slow players. Never replay a write.
    }
    if (actual >= 0) result[media ? "status" : "value"] = actual;
    result["ok"] = verified(actual);
  } catch (...) {
    // No original request, media metadata or error text crosses the boundary.
  }
  return result;
}
}  // namespace native_controls

inline nlohmann::json NativeControl(const nlohmann::json& msg) {
  return native_controls::Execute(msg, native_controls::Ubus);
}
}  // namespace xiaoai_plus::audio
