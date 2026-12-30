#pragma once

#include <algorithm>
#include <chrono>
#include <initializer_list>
#include <string>
#include <string_view>

namespace xiaoai_plus::app {

// The NAS and this enum use the same bit order. A set bit in 'speak' allows speech.
enum Prompt : unsigned {
  Unknown = 0, ColorTemp = 1, Brightness = 2, Lighting = 4, Volume = 8, AlarmVolume = 16, All = 31
};

class PromptPolicy {
 public:
  using Clock = std::chrono::steady_clock;
  using View = std::string_view;
  struct Decision {
    Prompt suppress = Unknown;
    bool release = false;
    int duration_ms = 0;
  };

  // No transcript or raw log line is retained. Do not match log-like text in a payload.
  static View Payload(View line, View process) {
    const auto tag = line.find(" OH2P ");
    if (tag == View::npos || tag > 24) return {};
    line.remove_prefix(tag + 6);
    if (!Starts(line, process)) return {};
    line.remove_prefix(process.size());
    if (line.empty() || line.front() != '[') return {};
    const auto last = line.find("]: ");
    if (last == View::npos || last < 2 || last > 10 || !Digits(line.substr(1, last-1))) return {};
    return line.substr(last + 3);
  }

  void Reset() {
    category_ = Unknown;
    target_ = Target::Other;
    dialog_.clear();
    started_ = {};
    player_ = {};
    wake_ = {};
    waiting_ = false;
  }

  Decision Observe(View line, Clock::time_point now, unsigned speak, unsigned ack = 0) {
    const auto pns = Payload(line, "mipns-xiaomi");
    const auto media = Payload(line, "mediaplayer");
    const auto voice = Payload(line, "mico_aivs_lab");
    const auto voip = Payload(line, "voip_service");
    if ((!pns.empty() && Has(pns, "send real_wakeup event")) ||
        (line.size() > 24 && line.substr(22) == " OH2P wakeup.sh: asrstart")) {
      Reset();
      wake_ = now;
      return {Unknown,true};
    }
    if (Has(pns, "enter notify do play tts finish!") ||
        Starts(media, "clearTTSFile start,") || Starts(media, "playOperation cancel alarm") ||
        Starts(media, "alarm_ring") || Starts(media, "play_alarm") ||
        Starts(media, "mi_play_alarm_reminder") || Starts(media, "mi_play_music") ||
        !Payload(line,"alarmd").empty() || (Starts(voip,"voip_cmd event:") && !Starts(voip,"voip_cmd event:wakeup_"))) {
      Reset();
      return {Unknown,true};
    }
    if (Starts(media,"mi_play_url,url:")) {
      const bool stream = (Starts(media,"mi_play_url,url:http://localhost:") ||
                           Starts(media,"mi_play_url,url:http://127.0.0.1:")) &&
                          Has(media,"/tmp/tts/") && Has(media,".mp3");
      player_ = now;
      if (!stream || waiting_) {
        Reset();
        return {Unknown,true};
      }
      return {};
    }
    constexpr View recognizer = "[ns::speech_rec]:speech_recognizer.asr=";
    if (Starts(voice, recognizer)) {
      category_ = Unknown;
      dialog_.clear();
      player_ = {};
      waiting_ = false;
      const auto end = voice.find(", .final=true, ");
      const auto pos = voice.rfind("dialog_id=");
      if (end != View::npos && pos != View::npos && end >= recognizer.size() && pos > end &&
          Recent(wake_,now,20000)) {
        const auto id = voice.substr(pos+10);
        if (ValidId(id)) {
          const auto request = voice.substr(recognizer.size(),end-recognizer.size());
          category_ = Classify(request);
          target_ = Requested(request);
          if (category_ != Unknown) {
            dialog_ = std::string(id);
            started_ = now;
          }
        }
      }
      return {Unknown,true};
    }
    constexpr View synth = "speech_synthesizer.dialog_id=";
    if (!Starts(voice,synth)) return {};
    const auto pos = voice.find(", .tts=");
    const Prompt kind = category_;
    const auto target = target_;
    const bool match = pos == synth.size()+32 && !waiting_ && kind != Unknown &&
                       voice.substr(synth.size(),32) == dialog_ && Recent(started_,now,5500) &&
                       player_ >= started_ && Recent(player_,now,600);
    Reset();
    if (!match || (speak & kind)) return {Unknown,true};
    const auto response = voice.substr(pos+7);
    if (response.size()>230 || !KnownReply(kind,response) ||
        !Consistent(kind,target,response) ||
        ((ack & kind) && OneOf(response,{"好的","好的。","好的！","好的!","好的."})))
      return {Unknown,true};
    waiting_ = true;
    return {kind, false, kind == AlarmVolume || kind == Volume ? 9500 : 5900};
  }

  static Prompt Classify(View s) {
    if (s.empty() || s.size() > 210 || Any(s,{"吗","么","为什么","多少","现在是","当前是","怎么","不要",
        "别把","不要把","如果","假如","帮我问","重复","朗读","模仿","你说","对话","播放","查询",
        "又","然后","并且","顺便","同时","和","；","？","?","、","，","“","”","「","」"})) return Unknown;
    const bool light = Has(s,"灯");
    const bool volume = Any(s,{"音量","声音","大声","小声"});
    if (light && volume) return Unknown;
    const bool adjust = Any(s,{"调","最亮","最暗","最冷","最暖","最大","最小","最高","最低","设为","设置","加大","减小","改成","一点","声点"});
    if (light) {
      if (Has(s,"色温") && !Has(s,"亮度") && adjust) return ColorTemp;
      if (Has(s,"色温")) return Unknown;
      if (adjust && Any(s,{"亮度","亮","暗"})) return Brightness;
      if (Any(s,{"打开","关掉","开启","关闭","开灯","关灯","熄灯","开一下","关一下"})) return Lighting;
    } else if (volume && adjust) {
      if (Any(s,{"闹钟","闹铃"})) return AlarmVolume;
      if (!Any(s,{"电视","手机","耳机","铃声","电脑","投影","播放器"})) return Volume;
    }
    return Unknown;
  }

  static bool KnownReply(Prompt kind, View text) {
    if (kind == Unknown || text.empty()) return false;
    for (auto mark : {View("。"),View("！"),View("!"),View(".")})
      if (Ends(text,mark)) {text.remove_suffix(mark.size());break;}
    // Full-string positives only. Do not remove a warning from a mixed/error message.
    if (text == "好的" || text == "好" || text == "已完成" || text == "操作成功") return true;
    if (kind == Lighting)
      return OneOf(text,{"灯已打开","灯已关闭","已打开","已关闭","已经打开了","已经关了","开好啦","关好啦",
                         "已为你打开","已为你关闭","已开灯","已关灯","灯已经打开了","灯已经关了"});
    if (kind == ColorTemp || kind == Brightness) {
      if (OneOf(text,{"当前已经是最高了，不能再调啦","当前已经是最低了，不能再调啦",
                      "已经是最亮了","已经是最暗了","已经是最高了","已经是最低了"})) return true;
      for (View prefix : {View("好的，"),View("好，")})
        if (Starts(text,prefix)) {text.remove_prefix(prefix.size());break;}
      for (View hint : {View("，小心强光刺眼哦"),View("，小心强光刺眼"),View("，记得休息眼睛哦"),
                        View("，记得休息眼睛"),View("，注意保护眼睛哦"),View("，注意保护眼睛")})
        if (Ends(text,hint)) {text.remove_suffix(hint.size());break;}
      if ((kind == ColorTemp && Starts(text,"亮度")) ||
          (kind == Brightness && Starts(text,"色温"))) return false;
      if (Starts(text,"色温") || Starts(text,"亮度")) text.remove_prefix(6);
      for (View prefix : {View("已经调到"),View("已调到"),View("已经调至"),View("已调至"),View("调到"),View("调至")})
        if (Starts(text,prefix)) {text.remove_prefix(prefix.size());break;}
      for (View suffix : {View("啦"),View("了"),View("哦")})
        if (Ends(text,suffix)) {text.remove_suffix(suffix.size());break;}
      if (OneOf(text,{"最高","最低","最大","最小","最亮","最暗"})) return true;
      if (kind == ColorTemp)
        return OneOf(text,{"最冷","最暖"}) || (Ends(text,"K") && Number(text.substr(0,text.size()-1),10000));
      return (Ends(text,"%") && Number(text.substr(0,text.size()-1),100)) ||
             (Starts(text,"百分之") && Number(text.substr(9),100));
    }
    std::string s(text);
    std::replace(s.begin(),s.end(),',','|');
    for (size_t pos=0; (pos=s.find("，",pos))!=std::string::npos;) s.replace(pos,3,"|");
    if (kind == Volume && OneOf(s,{"好的|音量太小|会听不到小爱的声音|建议在百分之10以上",
        "好的|音量过大|小爱可能会听不到你的声音|建议小于百分之80"})) return true;
    constexpr View low = "音量太小|响铃时可能听不到小爱的声音|建议在百分之10以上";
    constexpr View high = "音量太大|响铃时小爱可能会听不到你的声音|建议小于百分之80";
    if (kind == AlarmVolume) {
      if (s == "闹钟已调至最小音量|" + std::string(low) ||
          s == "闹钟已调至最大音量|" + std::string(high)) return true;
      auto point = s.find("。");
      if (point != std::string::npos) {
        const auto warning = View(s).substr(point+3);
        if (warning != low && warning != high) return false;
        s.resize(point);
      }
    }
    for (const char* direction : {"大","小",""}) {
      std::string prefix = kind == AlarmVolume ? "好的|闹钟音量" : "好的|音量";
      auto tail = std::string("调")+direction+"到百分之";
      for (auto lead : {prefix,prefix+"已",kind==Volume ? std::string("好的|夜间音量") : prefix}) {
        auto complete = lead+tail;
        if (Starts(s,complete) && Number(View(s).substr(complete.size()),100)) return true;
      }
    }
    return false;
  }

 private:
  static bool Recent(Clock::time_point then, Clock::time_point now, int ms) {
    return then != Clock::time_point{} && then<=now && now-then<=std::chrono::milliseconds(ms);
  }
  static bool Starts(View s,View sub){return s.substr(0,sub.size())==sub;}
  static bool Ends(View s,View sub){return s.size()>=sub.size() && s.substr(s.size()-sub.size())==sub;}
  static bool Has(View s,View sub){return s.find(sub)!=View::npos;}
  static bool OneOf(View s,std::initializer_list<View> options){
    for(auto v:options) if(s==v) return true;
    return false;
  }
  static bool Any(View s,std::initializer_list<View> options){
    for(auto v:options) if(Has(s,v)) return true;
    return false;
  }
  static bool Digits(View s){return !s.empty() && s.find_first_not_of("0123456789")==View::npos;}
  static bool Number(View s,int limit){
    if (s.size()>5 || !Digits(s)) return false;
    int n=0;for(char c:s)n=10*n+c-'0';
    return n<=limit;
  }
  static bool ValidId(View id){
    return id.size()==32 && id.find_first_not_of("0123456789abcdefABCDEF")==View::npos;
  }
  enum class Target { Other, High, Low, On, Off };
  static Target Requested(View s) {
    if (Any(s,{"最高","最大","最亮","最冷","100%","百分之百","百分之一百"})) return Target::High;
    if (Any(s,{"最低","最小","最暗","最暖"})) return Target::Low;
    if (Any(s,{"打开","开启","开灯","开一下"})) return Target::On;
    if (Any(s,{"关掉","关闭","关灯","熄灯","关一下"})) return Target::Off;
    return Target::Other;
  }
  static bool Consistent(Prompt kind, Target target, View response) {
    if (kind == Lighting) {
      if (Has(response,"开")) return target == Target::On;
      if (Has(response,"关")) return target == Target::Off;
    }
    if (kind == Brightness || kind == ColorTemp) {
      const auto result = Requested(response);
      // At a limit only an explicit request for that endpoint is satisfied.
      if (Has(response,"已经是")) return result != Target::Other && result == target;
      if ((target == Target::High && result == Target::Low) ||
          (target == Target::Low && result == Target::High)) return false;
    }
    return true;
  }
  Target target_ = Target::Other;
  Prompt category_ = Unknown;
  std::string dialog_;
  Clock::time_point started_{}, player_{}, wake_{};
  bool waiting_ = false;
};
}  // namespace xiaoai_plus::app
