// One transient upgrade component. It cannot start an assistant or outlive
// the old client. The installed full client uses the same NativeWakeMonitor.
#include "app/native_wake_monitor.hpp"
#include "config/config.hpp"
#include "memory/service.hpp"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace xiaoai_plus;
namespace {
volatile std::sig_atomic_t done = 0;
void Finish(int) { done=1; }
bool Legacy(const std::string& exe, const struct stat& old) {
  char path[256]{};
  struct stat current{};
  const auto n=readlink(exe.c_str(),path,sizeof(path)-1);
  return n>0 && !std::strcmp(path,"/data/xiaoai-plus/xiaoai_plus_speaker (deleted)") &&
         stat(exe.c_str(),&current)==0 && current.st_ino==old.st_ino && current.st_dev==old.st_dev;
}
}

int main(int argc,char** argv) {
  if(argc!=2 || std::strlen(argv[1])>7 || !*argv[1] || std::strspn(argv[1],"0123456789")!=std::strlen(argv[1])) return 2;
  if(chdir("/data/xiaoai-plus"))return 2;
  const auto exe=std::string("/proc/")+argv[1]+"/exe";
  struct stat old{};
  if(stat(exe.c_str(),&old)||!Legacy(exe,old))return 3;
  // A nonblocking lock on the executable prevents duplicate workers.
  int lock=open("/proc/self/exe",O_RDONLY|O_CLOEXEC);
  if(lock<0 || flock(lock,LOCK_EX|LOCK_NB))return 4;
  std::signal(SIGPIPE,SIG_IGN);
  std::signal(SIGINT,Finish);
  std::signal(SIGTERM,Finish);
  try {
    auto cfg=config::load("/data/xiaoai-plus/config.ini");
    if (cfg.realtime.relay_origin.empty() || cfg.realtime.api_key.size()!=64) return 5;
    config::Memory target;
    target.server_url=cfg.realtime.relay_origin;
    target.device_secret=cfg.realtime.api_key;
    auto heartbeat=memory::HttpsTransport(target,cfg.realtime.preset.ca_file);
    app::NativeWakeMonitor monitor([]{});
    monitor.Start();
    int applied=0;
    auto deadline=std::chrono::steady_clock::now();
    while(!done && Legacy(exe,old)) {
      if(std::chrono::steady_clock::now()>=deadline) {
        try {
          auto reply=heartbeat("/device/settings",{{"native_only",true},{"applied_revision",applied},
            {"native_filter",monitor.Capabilities()},{"native_suppressed",monitor.Suppressed()}});
          if(reply.status==200 && !monitor.Blocked()) {
            unsigned speak=0;
            const auto& prefs=reply.body.at("native_prompts");
            const auto revision=reply.body.at("revision").get<int>();
            for(auto entry:{std::pair<const char*,app::Prompt>{"color_temp",app::ColorTemp},
                {"brightness",app::Brightness},{"lighting",app::Lighting},{"volume",app::Volume},
                {"alarm_volume",app::AlarmVolume}})
              if(prefs.at(entry.first).get<bool>())speak|=entry.second;
            monitor.SetPrompts(speak);
            applied=revision;
          }
        } catch(...) { /* Keep last settings on a transient outage. */ }
        deadline=std::chrono::steady_clock::now()+std::chrono::seconds(applied && monitor.Capabilities()?10:2);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(180));
    }
    monitor.Stop();
    return 0;
  } catch(...) { return 6; }
}
