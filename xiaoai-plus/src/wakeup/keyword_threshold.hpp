#pragma once

#include <sstream>
#include <string>

namespace xiaoai_plus::wakeup {

// sherpa gives a per-phrase #threshold precedence over keywords_threshold.
// Installed speakers may keep the old #0.05 lexicon across binary upgrades.
// Let the configured sensitivity control only the repeated Doubao wake word.
inline std::string WakeLineForSpotter(const std::string& line) {
  const auto at = line.rfind('@');
  if (at == std::string::npos || line.compare(at, std::string::npos, "@豆包豆包") != 0 ||
      line.find('#') == std::string::npos) {
    return line;
  }
  std::istringstream words(line.substr(0, at));
  std::string result;
  for (std::string word; words >> word;) {
    if (word.front() == '#') continue;
    result += word + " ";
  }
  return result + "@豆包豆包";
}

}  // namespace xiaoai_plus::wakeup
