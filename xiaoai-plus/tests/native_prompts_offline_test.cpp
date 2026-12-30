#ifdef NDEBUG
#error Assertions required
#endif
#include "app/prompt_policy.hpp"

#include <cassert>
#include <iostream>
#include <sstream>
#include <vector>

using namespace xiaoai_plus::app;
using namespace std::chrono_literals;
using Policy = PromptPolicy;
using Time = Policy::Clock::time_point;

// Optional local replay consumes sanitized events and emits numeric counts only.
int Replay(unsigned mask) {
  Policy policy;
  std::string line;
  int results[32]{};
  int started=0, finished=0;
  bool pending=false;
  while (std::getline(std::cin,line)) {
    int h,m,s,us;
    if (line.size()<23 || std::sscanf(line.c_str()+7,"%d:%d:%d.%d",&h,&m,&s,&us)!=4) return 2;
    const auto now = Time{}+std::chrono::microseconds(((h*60LL+m)*60+s)*1000000+us);
    auto d=policy.Observe(line,now,mask);
    if (pending && line.find("enter notify do play tts start!")!=std::string::npos) ++started;
    if (pending && line.find("enter notify do play tts finish!")!=std::string::npos) ++finished;
    if (d.release) pending=false;
    if (d.suppress) { ++results[d.suppress]; pending=true; }
  }
  std::cout<<"color="<<results[1]<<" brightness="<<results[2]<<" start="<<started<<" finish="<<finished<<"\n";
  return 0;
}

int main(int argc, char** argv) {
  if (argc==2) return Replay(std::stoul(argv[1]));
  const std::string tag="Jun 10 12:15:26.456789 OH2P ";
  const auto rec=tag+"mico_aivs_lab[3]: [ns::speech_rec]:speech_recognizer.asr=";
  const auto out=tag+"mico_aivs_lab[3]: speech_synthesizer.dialog_id=";
  const auto url=tag+"mediaplayer[1]: mi_play_url,url:http://localhost:8888//tmp/tts/fixture.mp3";
  const auto start=tag+"wakeup.sh: asrstart";
  const std::string id(32,'e'), alt(32,'d');
  const std::string query="把卧室的床头灯色温调到最亮", reply="最亮啦，小心强光刺眼哦。";
  assert(Policy::Classify(query)==ColorTemp);
  assert(Policy::Classify("把吸顶灯亮度调到最高")==Brightness);
  assert(Policy::Classify("卧室灯调暗一点")==Brightness);
  assert(Policy::Classify("请打开餐厅灯")==Lighting);
  assert(Policy::Classify("音量调大一点")==Volume);
  assert(Policy::Classify("闹钟音量调到百分之五")==AlarmVolume);
  for (auto s:{"现在的音量是多少","空调温度调到最低","如果把灯调到最亮会怎么样",
               "请重复把灯调亮一点","打开客厅灯和卧室灯","把电视音量调大","不要打开灯","灯的色温是多少"})
    assert(Policy::Classify(s)==Unknown);
  assert(Policy::KnownReply(ColorTemp,reply));
  assert(Policy::KnownReply(Brightness,"当前已经是最高了，不能再调啦。"));
  assert(Policy::KnownReply(ColorTemp,"色温最低了，记得休息眼睛哦。"));
  assert(Policy::KnownReply(Lighting,"灯已经关了。"));
  assert(Policy::KnownReply(Volume,"好的,音量太小,会听不到小爱的声音，建议在百分之10以上"));
  assert(Policy::KnownReply(Volume,"好的，夜间音量调大到百分之24"));
  assert(Policy::KnownReply(AlarmVolume,"好的，闹钟音量调到百分之20"));
  for (auto s:{"","好的，操作失败","最亮啦，小心强光刺眼哦。还有一盏灯离线了。",
               "部分操作成功","当前设备离线","请问是哪盏灯？","好的，没找到设备",
               "有灯没有调好","我没有听清","对不起，闹钟音量最大可调到百分之100",
               "好的，灯没有打开","设置失败，记得休息眼睛哦。","好的，已经是最高了，另一盏灯无法设置。"})
    for(auto k:{Brightness,ColorTemp,Lighting,Volume,AlarmVolume}) assert(!Policy::KnownReply(k,s));
  const auto t=Time{}+50s;
  const auto final=rec+query+", .final=true, nlp=false, dialog_id="+id;
  const auto answer=out+id+", .tts="+reply;
  auto replacement=[&](const std::string& request,const std::string& response) {
    Policy policy;
    policy.Observe(start,t,0,All);
    policy.Observe(rec+request+", .final=true, nlp=false, dialog_id="+id,t+500ms,0,All);
    policy.Observe(url,t+900ms,0,All);
    return policy.Observe(out+id+", .tts="+response,t+980ms,0,All).suppress;
  };
  assert(replacement(query,reply)==ColorTemp);
  assert(replacement("灯亮度调到最高","当前已经是最高了，不能再调啦。")==Brightness);
  assert(replacement("灯亮度调高一点","当前已经是最高了，不能再调啦。")==Unknown);
  assert(replacement("灯亮度调到最低","当前已经是最高了，不能再调啦。")==Unknown);
  assert(replacement("灯亮度调到最低","色温最低了，记得休息眼睛哦。")==Unknown);
  assert(replacement("打开卧室灯","灯已关闭。")==Unknown);
  assert(replacement("打开卧室灯","灯已打开。")==Lighting);
  assert(replacement("音量调小一点","好的,音量太小,会听不到小爱的声音，建议在百分之10以上")==Volume);
  assert(replacement("闹钟音量调到百分之20","好的，闹钟音量调到百分之20")==AlarmVolume);
  for (auto s:{"好的","好的。","好的！","灯没有响应。","部分操作成功。","已经是最暗了。",
               "色温最低了，记得休息眼睛哦。","亮度已调至最高。","100%","好的，设备离线。"})
    assert(replacement(query,s)==Unknown);
  for(int i=0;i<15;++i) {
    Policy p;
    auto run=[&](const std::string& line,auto dt){return p.Observe(line,t+dt,i==1?ColorTemp:Unknown);};
    if (i!=2) run(start,0ms);
    if (i!=3) run(i==4?rec+query+", .final=false, dialog_id="+id:final,500ms);
    if(i!=5)run(i==14 ? tag+"mediaplayer[1]: mi_play_url,url:music" : url,900ms);
    if(i==6)run(start,920ms);
    if(i==7)run(tag+"alarmd[1]: ring",930ms);
    if(i==8)run(tag+"voip_service[1]: voip_cmd event:ring",940ms);
    if(i==9)run(out+alt+", .tts="+reply,945ms);
    if(i==10)run(out+id+", .tts=设备离线",950ms);
    const auto got=run(i==11?tag+"other[2]: "+answer:answer,i==12?1900ms:1015ms);
    assert(got.suppress == ((i==0 || i==13) ? ColorTemp : Unknown));
    if(i==13) assert(run(url,1020ms).release);
    assert(run(answer,2050ms).suppress == Unknown);
  }
}
