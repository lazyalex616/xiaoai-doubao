#pragma once

#include "app/native_wake_monitor.hpp"
#include <nlohmann/json.hpp>
#include <utility>

namespace xiaoai_plus::app {

inline void ApplyPrompts(NativeWakeMonitor& monitor, const nlohmann::json& data) {
  unsigned stock = 0, ack = 0;
  for (auto [name, bit] : {std::pair<const char*,Prompt>{"color_temp", ColorTemp},
                           {"brightness", Brightness}, {"lighting", Lighting},
                           {"volume", Volume}, {"alarm_volume", AlarmVolume}}) {
    if (data.contains("native_reply_modes")) {
      const auto& modes = data.at("native_reply_modes");
      if (modes.contains(name) && modes.at(name) == "ack") ack |= bit;
      else if (!modes.contains(name) || modes.at(name) != "mute") stock |= bit;
    } else if (!data.contains("native_prompts") ||
               !data.at("native_prompts").contains(name) ||
               data.at("native_prompts").at(name) != false) {
      stock |= bit;
    }
  }
  monitor.SetPrompts(stock, ack);
}
}  // namespace xiaoai_plus::app
