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

// Keep all four syllables. Far-field Mandarin can lose the falling tone
// on either "dou". These pronunciations still map to one trigger label.
inline int AddRepeatPronunciations(std::string& lines) {
  if (("\n" + lines).find("\nd òu b āo d òu b āo @豆包豆包\n") == std::string::npos)
    return 0;
  int added = 0;
  for (const std::string variant : {"d ōu b āo d òu b āo", "d òu b āo d ōu b āo",
                                    "d ōu b āo d ōu b āo"}) {
    if (("\n" + lines).find("\n" + variant + " ") != std::string::npos) continue;
    lines += variant + " @豆包豆包\n";
    ++added;
  }
  return added;
}

}  // namespace xiaoai_plus::wakeup
