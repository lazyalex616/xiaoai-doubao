// Foreground OH2P integration fixture. No lamp commands, microphone, upstream
// speech recognition, system log writes or configuration changes. Reads four
// bounded, previously synthesized 48 kHz S16 stereo test utterances on stdin.
#include "app/native_wake_monitor.hpp"
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/syscall.h>
#include <spawn.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <iostream>
#include <thread>
#include <vector>
#include <stdexcept>
#include <unistd.h>
#include <sys/mman.h>
#include <csignal>
using namespace xiaoai_plus;
using namespace std::chrono_literals;
#ifdef OH2P_HOST_SIM
struct Stereo {
  int left, right;
  bool Silent() const { return left==0 && right==0; }
};
#else
using audio::prompt_mix::Stereo;
#endif

namespace {
void Require(bool condition,const char* reason) {
  if (!condition) throw std::runtime_error(reason);
}
struct MemoryFile {
  int fd=static_cast<int>(syscall(SYS_memfd_create,"oh2p-check",1));
  MemoryFile(){Require(fd>=0,"memfd");}
  ~MemoryFile(){close(fd);}
  std::string Path() const {return "/proc/"+std::to_string(getpid())+"/fd/"+std::to_string(fd);}
  void Put(const std::string& data) const {
    Require(write(fd,data.data(),data.size())==static_cast<ssize_t>(data.size()),"memory write");
  }
  void Log(const std::string& s) const {
    timeval t{}; gettimeofday(&t,nullptr);
    struct tm tm{}; localtime_r(&t.tv_sec,&tm);
    char day[30]{}, tag[54]{};
    strftime(day,sizeof day,"%b %e %H:%M:%S",&tm);
    snprintf(tag,sizeof tag,"%s.%06ld OH2P ",day,static_cast<long>(t.tv_usec));
    Put(std::string(tag)+s+"\n");
  }
};
Stereo Levels(){
#ifdef OH2P_HOST_SIM
  return audio::PromptMix::begins>audio::PromptMix::ends ? Stereo{0,0} : Stereo{40,40};
#else
  audio::prompt_mix::Softvol control;
  Stereo value;
  Require(control.Open() && control.Read(value),"mixer unavailable");
  control.Close();return value;
#endif
}
bool Same(Stereo a,Stereo b) {return a.left==b.left && a.right==b.right;}
int Play(const std::string& samples,bool audible){
  // Only the test player's ALSA graph is extended, with a tap just after
  // the stock softvol stage. All configuration and PCM samples stay in RAM.
  MemoryFile input, config, tap;
  input.Put(samples);
  Require(lseek(input.fd,0,SEEK_SET)==0,"rewind");
#ifdef OH2P_HOST_SIM
  // A null sink and fixed gain are deliberate. No host sound device is used.
  static_cast<void>(audible);
  const std::string gain=Levels().Silent() ? "0.0" : "1.0";
  config.Put(std::string("</usr/share/alsa/alsa.conf>\n")+
    "pcm.promptprobe { type route slave.pcm { type file format \"raw\" file \""+
    tap.Path()+"\" slave.pcm \"null\" } slave.channels 2 ttable.0.0 "+gain+" ttable.1.1 "+gain+" }\n");
#else
  config.Put(std::string("</usr/share/alsa/alsa.conf>\n")+
    "pcm.promptprobe { type softvol control { name \"mysoftvol\" card 0 } "
    " min_dB -51.0 max_dB 0.0 slave.pcm { type file format \"raw\" file \""+
    tap.Path()+"\" slave.pcm \""+(audible?"dmixer":"null")+"\" } }\n");
#endif
  std::string env="ALSA_CONFIG_PATH="+config.Path();
  char path[]="PATH=/bin:/usr/bin";
  char* vars[]={path,env.data(),nullptr};
  const char* args[]={"/usr/bin/aplay","-q","-D","promptprobe","-f","S16_LE","-t","raw","-c","2","-r","48000",nullptr};
  posix_spawn_file_actions_t a{};
  Require(!posix_spawn_file_actions_init(&a),"play actions");
  posix_spawn_file_actions_adddup2(&a,input.fd,STDIN_FILENO);
  pid_t child{};
  int rc=posix_spawn(&child,args[0],&a,nullptr,const_cast<char**>(args),vars);
  posix_spawn_file_actions_destroy(&a);
  Require(!rc,"player launch");
  int status=0;
  Require(waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status),"test playback");
  auto length=lseek(tap.fd,0,SEEK_END);
  Require(length>0 && length<2000000,"tap size");
  lseek(tap.fd,0,SEEK_SET);
  std::vector<int16_t> pcm(length/2);
  Require(read(tap.fd,pcm.data(),pcm.size()*2)==length,"tap read");
  int peak=0;
  for (int sample:pcm) peak=std::max(peak,std::abs(sample));
  std::cout<<" frames="<<pcm.size()/2<<" post_gain_peak="<<peak;
  return peak;
}
}  // namespace

int main() {
  try {
    std::string pcm[4];
    for(auto& samples:pcm){
      uint32_t n=0;
      std::cin.read(reinterpret_cast<char*>(&n),4);
      Require(std::cin.good() && n>=4800 && n<=880000 && n%4==0,"sample length");
      samples.resize(n);std::cin.read(samples.data(),n);
      Require(std::cin.good(),"incomplete audio");
    }
    const char* commands[]={"把卧室的床头灯色温调到最亮","把卧室的吸顶灯亮度调到最高",
                            "把餐厅吸顶灯的色温调到最低","把卧室的灯色温调到最高"};
    const char* replies[]={"最亮啦，小心强光刺眼哦。","当前已经是最高了，不能再调啦。",
                           "色温最低了，记得休息眼睛哦。","测试提示，设备离线，操作失败。"};
    auto before=Levels();
    Require(before.left==before.right && before.left>0 && before.left<=40,"requires low idle volume");
    std::cout<<"start_level="<<before.left<<","<<before.right<<" baseline";
    int baseline=Play(pcm[3],false);
    std::cout<<std::endl;
    Require(baseline>0,"baseline must be nonzero");
#ifdef OH2P_HOST_SIM
    for (int j=0;j<3;++j) {
      std::cout<<"control="<<j+1;
      Require(Play(pcm[j],false)>0,"source must be nonzero");
      std::cout<<std::endl;
    }
#endif
    MemoryFile events;
#ifdef OH2P_HOST_SIM
    MemoryFile ack_config, ack_tap;
    ack_config.Put(std::string("</usr/share/alsa/alsa.conf>\n") +
        "pcm.Playback { type file format \"raw\" file \"" + ack_tap.Path() +
        "\" slave.pcm \"null\" }\n");
    Require(!setenv("ALSA_CONFIG_PATH",ack_config.Path().c_str(),1),"ack sink");
#endif
    app::NativeWakeMonitor watcher([]{},events.Path());
    watcher.SetPrompts(0,app::All);
    watcher.Start();
    std::this_thread::sleep_for(220ms);
    Require(watcher.Capabilities()==31 && watcher.AckReady(),"not available");
    for(int j=0;j<4;++j) {
      Require(Same(before,Levels()),"unexpected change");
      const std::string id(32,'a'+j);
      const std::string voice="mico_aivs_lab[7]: ";
      const std::string notify="mipns-xiaomi[8]: [mipns::notify]:[W]enter notify do play tts ";
      events.Log("wakeup.sh: asrstart");
      std::this_thread::sleep_for(145ms);
      events.Log(voice+"[ns::speech_rec]:speech_recognizer.asr="+commands[j]+", .final=true, nlp=false, dialog_id="+id);
      events.Log("wakeup.sh: asrend");
      events.Log("mediaplayer[9]: mi_play_url,url:http://localhost:8888//tmp/tts/fixture.mp3");
      std::this_thread::sleep_for(106ms);
      auto t=std::chrono::steady_clock::now();
      events.Log(voice+"speech_synthesizer.dialog_id="+id+", .tts="+replies[j]);
      auto during=Levels();
      for(int step=0;step<50 && !during.Silent();++step){
        std::this_thread::sleep_for(2ms);during=Levels();
      }
      auto delta=std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now()-t).count();
      std::cout<<"case="<<j+1<<" during="<<during.left<<","<<during.right<<" observed_ms="<<delta<<std::flush;
      Require(j==3 ? Same(during,before) : during.Silent(),"mixer mismatch");
      std::this_thread::sleep_until(t+138ms);
      events.Log(notify+"start!");
      int peak=Play(pcm[j],true);
      auto last=Levels();
      events.Log(notify+"finish!");
      std::this_thread::sleep_for(60ms);
      events.Log("mediaplayer[9]: clearTTSFile start,");
      auto restored=Levels();
      auto expected=static_cast<unsigned>(std::min(3,j+1));
      for(int step=0;step<120 && watcher.Acknowledged()<expected;++step)
        std::this_thread::sleep_for(15ms);
      if (j==3) std::this_thread::sleep_for(350ms);
      Require(watcher.Acknowledged()==expected,"confirmation count");
      std::cout<<" acknowledged="<<watcher.Acknowledged();
#ifdef OH2P_HOST_SIM
      auto length=lseek(ack_tap.fd,0,SEEK_END);
      if (j<3) {
        Require(length>=30720 && length<=35000,"confirmation size");
        std::vector<int16_t> cue(length/2);
        Require(pread(ack_tap.fd,cue.data(),length,0)==length,"confirmation tap");
        int cue_peak=0;
        for (int sample:cue) cue_peak=std::max(cue_peak,std::abs(sample));
        std::cout<<" cue_peak="<<cue_peak;
        Require(cue_peak>0,"silent confirmation");
        Require(!ftruncate(ack_tap.fd,0),"reset tap");
      } else Require(length==0,"unexpected confirmation");
#endif
      std::cout<<" playing_end="<<last.left<<","<<last.right<<" after="<<restored.left<<","<<restored.right
               <<" matched="<<watcher.Suppressed()<<std::endl;
      Require(Same(restored,before),"restore check");
#ifdef OH2P_HOST_SIM
      if (j==3) Require(peak==baseline,"failure response was attenuated");
#endif
      Require(Same(last,during) && ((j<3 && peak==0)||(j==3 && peak>0)),"output mismatch");
      Require(watcher.Suppressed()==static_cast<unsigned>(std::min(3,j+1)),"count");
    }
    watcher.Stop();
    std::cout<<"completed=4"<<std::endl;
    return 0;
  }catch(const std::exception& e){std::cerr<<" probe error: "<<e.what()<<std::endl;return 1;}
}
