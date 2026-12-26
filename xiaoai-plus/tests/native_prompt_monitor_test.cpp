#ifdef NDEBUG
#error Assertions required
#endif
#include "app/native_wake_monitor.hpp"

#include <cassert>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <sys/time.h>
#include <thread>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace xiaoai_plus;
using Mix = audio::PromptMix;

static std::string Stamp(int past=0) {
  timeval tv{};
  gettimeofday(&tv,nullptr);
  tv.tv_sec-=past;
  std::tm tm{};
  localtime_r(&tv.tv_sec,&tm);
  char d[64]{}, text[90]{};
  strftime(d,sizeof d,"%b %e %H:%M:%S",&tm);
  snprintf(text,sizeof text,"%s.%06ld OH2P ",d,static_cast<long>(tv.tv_usec));
  return text;
}

int main() {
  char path[]="/tmp/oh2p-prompt-test-XXXXXX";
  const int fd=mkstemp(path);
  assert(fd>=0);
  close(fd);
  const std::string id(32,'d');
  const std::string arm="mipns-xiaomi[5]: send real_wakeup event";
  auto append=[&](const std::string& msg,int delay=0){
    std::ofstream f(path,std::ios::app);
    f<<Stamp(delay)<<msg<<"\n";
  };
  auto attempt=[&](std::string response,int delay=0){
    append("wakeup.sh: asrstart");
    append("mico_aivs_lab[6]: [ns::speech_rec]:speech_recognizer.asr=把灯色温调到最低, .final=true, nlp=false, dialog_id="+id);
    append("wakeup.sh: asrend");
    append("mediaplayer[8]: mi_play_url,url:http://localhost:8888//tmp/tts/mock.mp3");
    append("mico_aivs_lab[6]: speech_synthesizer.dialog_id="+id+", .tts="+response,delay);
  };
  const std::string good="色温最低了，记得休息眼睛哦。";
  attempt(good);
  app::NativeWakeMonitor m([]{},path);
  m.SetPrompts(0);
  m.Start();
  auto wait=[&](auto predicate){
    for(int i=0; i<70 && !predicate(); ++i) std::this_thread::sleep_for(10ms);
    assert(predicate());
  };
  wait([&]{return m.Capabilities()==31;});
  std::this_thread::sleep_for(120ms);
  assert(!m.Blocked() && Mix::begins==0);
  append(arm);
  wait([&]{return m.Blocked();});
  attempt("小爱没找到这盏灯。");
  attempt(good,8);
  std::this_thread::sleep_for(80ms);
  assert(Mix::begins==0);
  m.SetPrompts(app::ColorTemp);
  attempt(good);
  std::this_thread::sleep_for(80ms);
  assert(Mix::begins==0);
  m.SetPrompts(0);
  attempt(good);
  wait([]{return Mix::begins==1;});
  append("mipns-xiaomi[5]: [mipns::notify]:[W]enter notify do play tts start!");
  wait([&]{return m.Suppressed()==1;});
  append("mipns-xiaomi[5]: [mipns::notify]:[W]enter notify do play tts finish!");
  wait([]{return Mix::ends==1;});
  attempt(good);
  wait([]{return Mix::begins==2;});
  wait([]{return Mix::ends==2;});
  assert(m.Suppressed()==1);
  attempt(good);
  wait([]{return Mix::begins==3;});
  append("alarmd[9]: ringing");
  wait([]{return Mix::ends==3;});
  assert(m.Suppressed()==1);
  m.Stop();
  unlink(path);
}
