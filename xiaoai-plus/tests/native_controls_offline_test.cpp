#include "audio/native_controls.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <vector>

using namespace xiaoai_plus::audio::native_controls;
using namespace std::chrono_literals;

int main(int argc, char** argv) {
  // Spawn this fixture in place of a subprocess. No test runs ubus.
  if (argc > 1) {
    const std::string mode = argv[1];
    if (mode == "hang") (void)poll(nullptr, 0, 4000);
    if (mode == "large") std::puts(std::string(40000, ' ').c_str());
    std::puts("{\"code\":0}");
    return mode == "fail" ? 7 : 0;
  }
  auto capture = [](std::string mode) {
    char exe[] = "/proc/self/exe";
    char* args[] = {exe, mode.data(), nullptr};
    return Capture(args, Clock::now() + 200ms);
  };
  assert(capture("ok").at("code") == 0);
  assert(capture("large").is_null());
  assert(capture("fail").is_null());
  const auto start = Clock::now();
  assert(capture("hang").is_null());
  assert(Clock::now() - start < 1000ms);
  assert(waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD);

  const auto request = [](const std::string& action) -> Json {
    return {{"type", "local.volume.request"}, {"action", action}, {"call_id", "test-01"},
            {"event_id", "e1"}, {"question_id", "q1"}, {"response_id", "r1"}};
  };
  int volume = 32, status = 2, writes = 0, calls = 0;
  auto mock = [&](std::string name, const Json& args, Clock::time_point) -> Json {
    ++calls;
    if (name == "player_get_context") {
      assert(args.empty());
      return {{"code", 0}, {"info", Json({{"volume", volume}, {"song", "private"}}).dump()}};
    }
    if (name == "player_get_play_status") {
      assert(args.empty());
      return {{"code", 0}, {"info", {{"status", status}, {"title", "private"}}}};
    }
    ++writes;
    if (name == "player_set_volume") {
      assert(args.size() == 3 && args.at("volume").is_number_integer());
      assert(args.at("beep") == 0 && args.at("tts_silence") == true);
      volume = args.at("volume").get<int>();
    } else {
      assert(name == "player_play_operation" && args.at("media") == "common" && args.size() == 2);
      status = args.at("action") == "pause" ? 2 : 1;
    }
    return {{"code", 0}};
  };
  const auto run = [&](const Json& msg, const char* field, int value) {
    const auto got = Execute(msg, mock);
    const Json expected = {{"type", "local.volume.result"}, {"call_id", "test-01"},
                           {"ok", true}, {field, value}};
    assert(got == expected);
  };
  run(request("get"), "value", 32);
  run(request("up"), "value", 36);
  run(request("down"), "value", 32);
  auto set = request("set");
  set["value"] = 99;
  run(set, "value", 99);
  run(request("up"), "value", 100);
  const auto ceiling = Execute(request("up"), mock);
  assert(ceiling.at("ok") == false && ceiling.at("at_limit") == true && ceiling.at("value") == 100);
  volume = 1;
  run(request("down"), "value", 0);
  const auto floor = Execute(request("down"), mock);
  assert(floor.at("ok") == false && floor.at("at_limit") == true && floor.at("value") == 0);
  run(request("status"), "status", 2);
  status = 3;
  run(request("status"), "status", 3);
  status = 4;
  assert(Execute(request("status"), mock).at("ok") == false);
  for (auto name : {"play", "next", "prev", "pause"}) run(request(name), "status", name == std::string("pause") ? 2 : 1);
  assert(writes == 9);

  const int before = calls;
  std::vector<Json> invalid = {nullptr, Json::object(), request("set"), request("reboot"),
                               request("get;echo bad"), request("volume")};
  for (const auto& value : Json::array({nullptr, "12", true, -1, 101, 12.0, std::numeric_limits<uint64_t>::max()})) {
    set["value"] = value;
    invalid.push_back(set);
  }
  for (auto key : {"method", "value", "type", "action", "call_id"}) {
    auto bad = request("up");
    bad[key] = "not allowed";
    invalid.push_back(bad);
  }
  for (const auto& bad : invalid) assert(Execute(bad, mock).at("ok") == false);
  assert(before == calls);
  for (const auto& malformed : Json::array({nullptr, "raw", Json{{"info", "broken"}},
                                            Json{{"info", {{"volume", 101}}}},
                                            Json{{"info", {{"volume", 1}}}, {"code", -1}}})) {
    auto broken = [&](const auto&, const auto&, auto) { return malformed; };
    assert(Execute(request("up"), broken).at("ok") == false);
  }
  auto blocked = [&](const std::string& name, const Json& args, Clock::time_point deadline) -> Json {
    if (name == "player_set_volume") { ++writes; return {{"code", 0}}; }
    return mock(name, args, deadline);
  };
  const auto mismatch = Execute(request("up"), blocked);
  assert(mismatch.at("ok") == false && mismatch.at("value") == 0 && writes == 10);
  auto denied = [](const auto&, const auto&, auto) -> Json { return {{"code", 1}, {"info", "private"}}; };
  const auto rejected = Execute(request("play"), denied);
  assert(rejected.at("ok") == false && rejected.dump().find("private") == std::string::npos);
  constexpr std::int64_t midnight = 1735660800;  // 2025-01-01 00:00 in Shanghai
  assert(NextAlarm(midnight, 0, 0) == midnight + 86400);
  assert(NextAlarm(midnight + 86399, 0, 0) == midnight + 86400);
  assert(NextAlarm(midnight, 23, 59) == midnight + 86340);
  Json night = {{"sleep_mode", "night"}, {"total", "normal"}, {"volume", "normal"},
                {"light", "night"}, {"start", "22:30"}, {"stop", "07:00"}, {"secret", "private"}};
  Json voice = {
      {"vendor", Json::array({{{"name", "private"}, {"selected", false}},
                              {{"name", "private"}, {"desc", "小爱"}, {"selected", true}}})},
      {"language", Json::array({{{"name", "普通话"}, {"selected", true}}})}};
  Json alarm_list = Json::array(), timer_list = Json::array();
  int creates = 0, requests = 0;
  bool wrong_id = false;
  auto device = [&](const std::string& name, const Json& args, Clock::time_point) -> Json {
    ++requests;
    const auto reply = [](const Json& info) -> Json { return {{"code", 0}, {"info", info.dump()}}; };
    if (name == "status") return reply(night);
    if (name == "tts_vendor_show") return reply(voice);
    if (name == "player_get_context") return reply({{"volume", 35}});
    const bool alarm = args.at("type") == "alarm";
    auto& items = alarm ? alarm_list : timer_list;
    if (name == "create") {
      ++creates;
      assert(args.at("volume") == 35 && args.at("event") == "语音助手");
      assert(alarm ? args.at("circle") == 0 : !args.contains("circle"));
      auto item = args;
      if (alarm) item["status"] = 1;
      item["id"] = "private" + std::to_string(creates);
      items.push_back(item);
      return reply({{"baby_course", {{"id", wrong_id ? Json("wrong") : item.at("id")}}}});
    }
    assert(name == "query" && args.size() == 1);
    return reply({{alarm ? "alarm" : "timer", items}});
  };
  auto check = [&](const Json& msg) -> Json {
    const auto got = Execute(msg, device, midnight);
    assert(got.at("ok") == true && got.dump().find("private") == std::string::npos);
    assert(got.dump().find("语音助手") == std::string::npos);
    return got.at("data");
  };
  assert(check(request("night_status")).size() == 6);
  assert(check(request("voice_status")).at("vendor") == "小爱");
  assert(check(request("timers")).at("count") == 0);
  auto timer = request("create_timer");
  for (const int seconds : {86400, 1}) {
    timer["seconds"] = seconds;
    assert(check(timer).at("timestamp") == midnight + seconds);
  }
  assert(check(request("timers")).at("timers").at(0).at("timestamp") == midnight + 1);
  auto alarm = request("create_alarm");
  alarm["hour"] = 7;
  alarm["minute"] = 30;
  assert(check(alarm).at("timestamp") == midnight + 27000);
  assert(check(request("alarms")).at("alarms").at(0).at("circle") == 0);
  wrong_id = true;
  assert(Execute(timer, device, midnight).at("ok") == false && creates == 4);
  assert(Execute(alarm, denied, midnight).at("ok") == false);
  night["start"] = "24:00";
  assert(Execute(request("night_status"), device).at("ok") == false);
  voice["vendor"][0]["selected"] = true;
  assert(Execute(request("voice_status"), device).at("ok") == false);
  const int previous = requests;
  for (const auto& n : Json::array({-1, 0, 86401, true, nullptr, "100", 5.0})) {
    timer["seconds"] = n;
    assert(Execute(timer, device).at("ok") == false);
  }
  for (const auto& n : Json::array({-1, 24, true, nullptr, "10", 7.0})) {
    alarm["hour"] = n;
    assert(Execute(alarm, device).at("ok") == false);
  }
  alarm["hour"] = 0;
  alarm["minute"] = 60;
  assert(Execute(alarm, device).at("ok") == false);
  alarm["minute"] = 45;
  for (const auto key : {"event", "circle", "id", "type", "timestamp", "volume", "seconds", "value"}) {
    auto bad = alarm;
    bad[key] = "arbitrary";
    assert(Execute(bad, device).at("ok") == false);
  }
  assert(previous == requests);
  int submitted = 0;
  std::string command;
  auto lights = [&](const std::string& name, const Json& args, Clock::time_point deadline) -> Json {
    assert(deadline - Clock::now() > 4s);
    assert(name == "ai_service" && args.size() == 5 && args.at("nlp") == 1 &&
           args.at("nlp_execute") == 1 && args.at("tts") == 0 && args.at("tts_play") == 0);
    command = args.at("nlp_text").get<std::string>();
    ++submitted;
    return {{"code", 0}, {"info", "private"}};
  };
  auto verify_light = [&](const Json& msg, const std::string& expected) {
    const auto got = Execute(msg, lights);
    const Json submission = {{"submitted", true}, {"verified", false}};
    assert(got.at("ok") == true && got.at("data") == submission && command == expected);
    assert(got.dump().find("private") == std::string::npos && got.dump().find(command) == std::string::npos);
  };
  auto light = request("light_on");
  light["room"] = "当前房间";
  verify_light(light, "打开这里的灯");
  light["room"] = "客厅";
  verify_light(light, "打开客厅灯");
  light["action"] = "light_off";
  verify_light(light, "关闭客厅灯");
  light["action"] = "brightness";
  light["value"] = 50;
  verify_light(light, "把客厅灯亮度调到50%");
  light["action"] = "color_temp";
  light["value"] = 4000;
  verify_light(light, "把客厅灯色温调到4000K");
  assert(Execute(light, denied).at("ok") == false);
  for (const auto& n : Json::array({1699, 6501, 2300.0, true, "3000", nullptr})) {
    light["value"] = n;
    assert(Execute(light, lights).at("ok") == false);
  }
  light["action"] = "brightness";
  for (const auto& n : Json::array({-1, 0, 101, 35.5, true, "100", nullptr})) {
    light["value"] = n;
    assert(Execute(light, lights).at("ok") == false);
  }
  light["action"] = "light_on";
  assert(Execute(light, lights).at("ok") == false);
  light.erase("value");
  light["room"] = "客厅灯然后打开其他设备";
  assert(Execute(light, lights).at("ok") == false);
  light["room"] = "厨房";
  light["nlp_text"] = "arbitrary";
  assert(Execute(light, lights).at("ok") == false);
  assert(Execute(request("light_on"), lights).at("ok") == false && submitted == 5);
  std::puts("PASS native controls, schedules, night and voice, light templates, readback, bounded subprocess");
}
