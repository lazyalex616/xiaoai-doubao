#include "wakeup/dual_wake_decider.hpp"
#include "wakeup/keyword_threshold.hpp"
#include "wakeup/trigger.hpp"

#include <cassert>
#include <chrono>
#include <string>
#include <vector>

int main() {
  using xiaoai_plus::wakeup::DualWakeDecider;
  using xiaoai_plus::wakeup::WakeLineForSpotter;
  using xiaoai_plus::wakeup::Trigger;
  using namespace std::chrono_literals;
  const DualWakeDecider::Time t{};

  // Both installed and newly packaged lexicons must follow the INI threshold.
  const std::string repeated = "d òu b āo d òu b āo @豆包豆包";
  assert(WakeLineForSpotter("d òu b āo d òu b āo #0.05 @豆包豆包") == repeated);
  assert(WakeLineForSpotter(repeated) == repeated);
  assert(WakeLineForSpotter("d ou b ao d òu b āo\t#0.08  :2.5 @豆包豆包") ==
         "d ou b ao d òu b āo :2.5 @豆包豆包");
  for (const std::string other : {"d òu b āo #0.05 @豆包", "b ì z uǐ #0.30 @结束",
                                  "a b #0.12 @豆包豆包同学", "a b #0.12"}) {
    assert(WakeLineForSpotter(other) == other);
  }

  using xiaoai_plus::wakeup::AddRepeatPronunciations;
  auto words = WakeLineForSpotter("d òu b āo d òu b āo #0.035 @豆包豆包") + "\n";
  assert(AddRepeatPronunciations(words)==3);
  assert(words == repeated + "\nd ōu b āo d òu b āo @豆包豆包\n"
                          "d òu b āo d ōu b āo @豆包豆包\nd ōu b āo d ōu b āo @豆包豆包\n");
  assert(AddRepeatPronunciations(words)==0);
  std::string custom = "d òu b āo @豆包\n";
  assert(AddRepeatPronunciations(custom)==0);
  // Combined lexicon: a long model hit wins over the short prefix.
  DualWakeDecider combined(true);
  assert(!combined.OnHit("豆包", t));
  assert(!combined.Tick(t + 500ms));
  assert(combined.OnHit("豆包豆包", t + 700ms) == "豆包豆包");
  assert(!combined.OnHit("豆包", t + 1000ms));
  assert(!combined.Tick(t + 1200ms));

  // Model resets after first short hit: a second short hit is one wake.
  combined.Reset();
  assert(!combined.OnHit("豆包", t));
  assert(combined.OnHit("豆包", t + 650ms) == "豆包");
  assert(!combined.OnHit("豆包", t + 1250ms));

  // A late second hit, without intervening Tick, releases just one wake.
  combined.Reset();
  assert(!combined.OnHit("豆包", t));
  assert(combined.OnHit("豆包", t + 1101ms) == "豆包");
  assert(!combined.OnHit("豆包", t + 1600ms));

  // A single short hit is released after the bounded hold.
  combined.Reset();
  assert(!combined.OnHit("豆包", t));
  assert(!combined.Tick(t + 1099ms));
  assert(combined.Tick(t + 1100ms) == "豆包");
  assert(!combined.OnHit("豆包豆包", t + 1500ms));

  // Short-only lexicon: first word wakes promptly; second half is suppressed.
  DualWakeDecider short_only(false);
  assert(short_only.OnHit("豆包", t) == "豆包");
  assert(!short_only.OnHit("豆包", t + 800ms));
  assert(short_only.OnHit("豆包", t + 1500ms) == "豆包");

  // Long-only lexicon has no prefix competition.
  DualWakeDecider long_only(false);
  assert(long_only.OnHit("豆包豆包", t) == "豆包豆包");

  // The rule does not delay or suppress unrelated wake labels.
  assert(long_only.OnHit("豆包同学", t + 100ms) == "豆包同学");

  std::vector<std::string> labels;
  Trigger trigger({"豆包", "豆包豆包"}, [&](const std::string& label) {
    labels.push_back(label);
    return true;
  });
  assert(trigger.Allows("豆包"));
  assert(trigger.Allows("豆包豆包"));
  assert(!trigger.Allows("豆包同学"));
  assert(trigger.FireFromText("豆包豆包"));
  assert(labels.size() == 1 && labels[0] == "豆包豆包");
}
