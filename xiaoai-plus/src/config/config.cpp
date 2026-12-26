#include "config/config.hpp"
#include <arpa/inet.h>
#include <cerrno>
#include <memory>
#include <openssl/pem.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fcntl.h>
#include <limits.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <sys/stat.h>
#include <unistd.h>

namespace xiaoai_plus::config {

namespace {

std::string Trim(std::string s) {
  auto not_space = [](unsigned char c) { return !std::isspace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_space));
  s.erase(std::find_if(s.rbegin(), s.rend(), not_space).base(), s.end());
  return s;
}

std::string Unquote(std::string s) {
  s = Trim(std::move(s));
  if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') ||
                        (s.front() == '\'' && s.back() == '\''))) {
    return s.substr(1, s.size() - 2);
  }
  return s;
}

void CheckConfigParent(const std::string& path) {
  const auto slash = path.find_last_of('/');
  const std::string parent = slash == std::string::npos ? "."
      : slash == 0 ? "/" : path.substr(0, slash);
  char resolved[PATH_MAX];
  if (!realpath(parent.c_str(), resolved)) {
    throw std::runtime_error("failed to resolve config parent directory");
  }
  const std::string canonical(resolved);
  std::string current;
  for (size_t offset = 1; offset <= canonical.size();) {
    const auto next = canonical.find('/', offset);
    current = canonical.substr(0, next == std::string::npos ? canonical.size() : next);
    struct stat dir {};
    if (stat(current.c_str(), &dir) != 0 || !S_ISDIR(dir.st_mode) ||
        (dir.st_uid != 0 && dir.st_uid != geteuid()) ||
        ((dir.st_mode & (S_IWGRP | S_IWOTH)) != 0 &&
         !(dir.st_uid == 0 && (dir.st_mode & S_ISVTX) != 0))) {
      throw std::runtime_error("config parent directory is not private");
    }
    if (next == std::string::npos) break;
    offset = next + 1;
  }
}

// A single pre-provisioned local certificate identifies the host. Both TLS
// clients also verify the certificate chain and name on every connection.
std::string RelayOrigin(const std::string& path) {
  struct stat st{};
  if (lstat(path.c_str(), &st)!=0 || !S_ISREG(st.st_mode) || st.st_uid!=geteuid() ||
      (st.st_mode & 0022) || st.st_size>16384)
    throw std::runtime_error("invalid relay certificate file");
  std::unique_ptr<BIO, decltype(&BIO_free)> file(BIO_new_file(path.c_str(),"r"), BIO_free);
  std::unique_ptr<X509, decltype(&X509_free)> cert(
      file ? PEM_read_bio_X509(file.get(),nullptr,nullptr,nullptr) : nullptr, X509_free);
  char host[64]{};
  int size = cert ? X509_NAME_get_text_by_NID(X509_get_subject_name(cert.get()),
                                              NID_commonName,host,sizeof host) : -1;
  in_addr address{};
  if (size<=0 || size>15 || std::string(host).size()!=static_cast<size_t>(size) ||
      inet_pton(AF_INET,host,&address)!=1 || (ntohl(address.s_addr)>>16)!=0xc0a8 ||
      X509_check_ip_asc(cert.get(),host,0)!=1 ||
      X509_check_host(cert.get(),host,size,X509_CHECK_FLAG_NEVER_CHECK_SUBJECT,nullptr)!=1)
    throw std::runtime_error("invalid relay endpoint identity");
  return "https://" + std::string(host) + ":18762";
}

bool LoadMemorySecret(const std::string& path, std::string* secret) {
  try { CheckConfigParent(path); } catch (...) { return false; }
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return false;
  struct stat st{};
  bool ok = fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
            (st.st_mode & 0777) == 0600 && (st.st_size == 64 || st.st_size == 65);
  char buf[66]; ssize_t n = ok ? read(fd, buf, sizeof(buf)) : -1;
  close(fd);
  ok = ok && n == st.st_size && (n == 64 || (n == 65 && buf[64] == '\n'));
  if (ok) for (int i = 0; i < 64; ++i)
    if (!((buf[i] >= '0' && buf[i] <= '9') || (buf[i] >= 'a' && buf[i] <= 'f'))) ok = false;
  if (ok) secret->assign(buf, 64);
  return ok;
}

std::unordered_map<std::string, std::unordered_map<std::string, std::string>> ParseIni(
    const std::string& path) {
  CheckConfigParent(path);
  const int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    throw std::runtime_error("failed to open config file");
  }
  struct stat info {};
  if (fstat(fd, &info) != 0 || !S_ISREG(info.st_mode) ||
      (info.st_mode & (S_IRWXG | S_IRWXO)) != 0 ||
      info.st_uid != geteuid()) {
    close(fd);
    throw std::runtime_error("config must be a regular file owned by the running user with mode 0600");
  }
  std::string contents;
  char buffer[4096];
  while (true) {
    const ssize_t count = read(fd, buffer, sizeof(buffer));
    if (count < 0) {
      close(fd);
      throw std::runtime_error("failed to read config file");
    }
    if (count == 0) break;
    if (contents.size() + static_cast<size_t>(count) > 65536) {
      close(fd);
      throw std::runtime_error("config file is too large");
    }
    contents.append(buffer, static_cast<size_t>(count));
  }
  close(fd);
  std::istringstream in(contents);

  std::unordered_map<std::string, std::unordered_map<std::string, std::string>> sections;
  std::string section;
  std::string line;
  int lineno = 0;

  while (std::getline(in, line)) {
    ++lineno;
    auto hash_pos = line.find('#');
    auto semicolon_pos = line.find(';');
    size_t comment_pos = std::string::npos;
    if (hash_pos != std::string::npos && semicolon_pos != std::string::npos) {
      comment_pos = std::min(hash_pos, semicolon_pos);
    } else if (hash_pos != std::string::npos) {
      comment_pos = hash_pos;
    } else if (semicolon_pos != std::string::npos) {
      comment_pos = semicolon_pos;
    }
    if (comment_pos != std::string::npos) {
      line = line.substr(0, comment_pos);
    }

    line = Trim(std::move(line));
    if (line.empty()) {
      continue;
    }

    if (line.front() == '[') {
      auto right = line.find(']');
      if (right == std::string::npos) {
        throw std::runtime_error("invalid section header at line " + std::to_string(lineno));
      }
      section = Trim(line.substr(1, right - 1));
      if (section.empty()) {
        throw std::runtime_error("empty section name at line " + std::to_string(lineno));
      }
      continue;
    }

    auto eq = line.find('=');
    if (eq == std::string::npos) {
      throw std::runtime_error("invalid key-value at line " + std::to_string(lineno));
    }

    if (section.empty()) {
      throw std::runtime_error("key-value outside section at line " + std::to_string(lineno));
    }

    std::string key = Trim(line.substr(0, eq));
    std::string value = Unquote(line.substr(eq + 1));
    if (key.empty()) {
      throw std::runtime_error("empty key at line " + std::to_string(lineno));
    }
    sections[section][key] = value;
  }

  return sections;
}

void SetIfPresent(const std::unordered_map<std::string, std::string>& kv, const std::string& key,
                  std::string* out) {
  auto it = kv.find(key);
  if (it != kv.end()) {
    *out = it->second;
  }
}

void SetIfPresent(const std::unordered_map<std::string, std::string>& kv, const std::string& key,
                  float* out) {
  auto it = kv.find(key);
  if (it != kv.end()) {
    *out = std::stof(it->second);
  }
}

}  // namespace

std::string Realtime::ws_url() const {
  if (!relay_origin.empty()) return "wss://" + relay_origin.substr(8) + "/device/live";
  return protocol=="o2" && preset.ws_url=="wss://openspeech.bytedance.com/api/v3/duplex/realtime/dialogue"
      ? "wss://openspeech.bytedance.com/api/v3/realtime/dialogue" : preset.ws_url;
}

std::map<std::string, std::string> Realtime::request_headers() const {
  if(protocol=="o2")return {{"X-Api-Key",api_key},{"X-Api-Resource-Id","volc.speech.dialog"},
                            {"X-Api-App-Key","PlgvMymc7f3tQnJ6"}};
  return {{"X-Api-Key", api_key}};
}

void Config::normalize() {
  if (budget.reconnect_backoff_min_ms <= 0) {
    budget.reconnect_backoff_min_ms = 300;
  }
  if (budget.reconnect_backoff_max_ms < budget.reconnect_backoff_min_ms) {
    budget.reconnect_backoff_max_ms = budget.reconnect_backoff_min_ms * 4;
  }
}

void Config::validate(bool memory_only) const {
  if (memory.enabled) {
    if (memory.server_url.rfind("https://", 0) != 0 || memory.server_url.size() > 256 ||
        memory.server_url.find_first_of("\r\n?#@") != std::string::npos ||
        memory.server_url.back() == '/' || memory.cache_dir.empty() ||
        memory.device_secret.size() != 64 ||
        !std::all_of(memory.device_secret.begin(), memory.device_secret.end(),
                     [](unsigned char c) { return std::isxdigit(c); }) ||
        memory.identity_question.size() > 160)
      throw std::runtime_error("memory requires HTTPS origin, random 256-bit device secret and bounded identity question");
    if (audio.dump_output_audio_raw)
      throw std::runtime_error("memory mode forbids audio dumps");
  }
  if (memory_only) {
    if(!memory.enabled)throw std::runtime_error("memory selftest requires valid memory configuration");
    return;
  }
  const std::string input_prefix = "/dev/input/event";
  if (!stop_key.device.empty() &&
      (stop_key.device.rfind(input_prefix, 0) != 0 ||
       stop_key.device.size() == input_prefix.size() ||
       !std::all_of(stop_key.device.begin() + input_prefix.size(), stop_key.device.end(),
                    [](unsigned char c) { return std::isdigit(c); })))
    throw std::runtime_error("stop_key.device must be /dev/input/event followed by a node number");
  if (stop_key.key_code < -1 || stop_key.key_code == 0 || stop_key.key_code > 767)
    throw std::runtime_error("stop_key.key_code must be -1 (disabled) or 1..767");
  if(conversation.smart_turn_complete_ms<300 || conversation.smart_turn_complete_ms>10000)
    throw std::runtime_error("conversation.smart_turn_complete_ms must be 300..10000");
  if(conversation.smart_turn_open_ms<300 || conversation.smart_turn_open_ms>20000)
    throw std::runtime_error("conversation.smart_turn_open_ms must be 300..20000");
  if (conversation.idle_seconds < 1 || conversation.idle_seconds > 900) {
    throw std::runtime_error("conversation.idle_seconds must be 1..900");
  }
  if (conversation.absolute_timeout_seconds < 0 ||
      conversation.absolute_timeout_seconds > 86400) {
    throw std::runtime_error("conversation.absolute_timeout_seconds must be 0..86400");
  }
  if (conversation.duplex_mode != "half" && conversation.duplex_mode != "full") {
    throw std::runtime_error("conversation.duplex_mode must be half or full");
  }
  if (conversation.echo_canceller != "apm" && conversation.echo_canceller != "subband") {
    throw std::runtime_error("conversation.echo_canceller must be apm or subband");
  }
  if(conversation.barge_processing_io_delay_hint_ms<0 ||
     conversation.barge_processing_io_delay_hint_ms>500)
    throw std::runtime_error("conversation.barge_processing_io_delay_hint_ms must be 0..500");
  if(conversation.ordinary_barge_in && !memory.enabled)
    throw std::runtime_error("ordinary barge-in requires the identity Service");
  if (conversation.daily_token_limit > 1000000000) {
    throw std::runtime_error("conversation.daily_token_limit must be 0..1000000000");
  }
  if (wakeup.s32_shift != 8 && wakeup.s32_shift != 16)
    throw std::runtime_error("wakeup.s32_shift must be 8 or 16");
  if (wakeup.input_channel < -1 || wakeup.input_channel > 2)
    throw std::runtime_error("wakeup.input_channel must be beamformed or 0..2");
  if(wakeup.kws_num_threads<1)throw std::runtime_error("wakeup.kws_num_threads must be positive");
  if (!(wakeup.kws_threshold > 0.0f && wakeup.kws_threshold <= 1.0f))
    throw std::runtime_error("wakeup.kws_threshold must be in (0,1]");
  if (!(wakeup.exit_playback_threshold >= 0.30f && wakeup.exit_playback_threshold <= 1.0f))
    throw std::runtime_error("wakeup.exit_playback_threshold must be in [0.30,1]");
  if(realtime.protocol!="v3" && realtime.protocol!="o2")
    throw std::runtime_error("realtime.protocol must be v3 or o2");
  if (!(audio.playback_gain > 0.0f && audio.playback_gain <= 1.0f))
    throw std::runtime_error("audio.playback_gain must be in (0,1]");
  if(realtime.o2_end_smooth_window_ms<500 || realtime.o2_end_smooth_window_ms>50000 || realtime.o2_voice.empty())
    throw std::runtime_error("invalid realtime.o2 window or voice");
  if(realtime.protocol=="o2" && conversation.ordinary_barge_in)
    throw std::runtime_error("O2 requires the existing half-duplex conversation path");
  if (realtime.preset.model != "1.2.6.1") {
    throw std::runtime_error("this build supports only Seeduplex 3.0 model 1.2.6.1");
  }
  if (realtime.preset.ws_url !=
      "wss://openspeech.bytedance.com/api/v3/duplex/realtime/dialogue" ||
      realtime.preset.voice.empty()) {
    throw std::runtime_error("unsupported Seeduplex 3.0 endpoint or voice");
  }
  if (realtime.preset.ca_file.empty() || realtime.preset.ca_file == "NONE") {
    throw std::runtime_error("TLS CA bundle path is required");
  }
  if (realtime.api_key == "your_api_key" || realtime.app_id == "your_app_id" ||
      realtime.access_token == "your_access_token") {
    throw std::runtime_error("replace example credentials before starting");
  }
  if (!realtime.app_id.empty() || !realtime.access_token.empty() ||
      !realtime.secret_key.empty()) {
    throw std::runtime_error("legacy credentials are not supported by the Seeduplex client");
  }
  if (!realtime.relay_origin.empty()) {
    const auto& origin = realtime.relay_origin;
    auto sep = origin.rfind(':');
    in_addr addr{};
    if (realtime.protocol != "v3" || memory.enabled || origin.rfind("https://", 0) != 0 ||
        sep <= 8 || origin.substr(sep) != ":18762" ||
        inet_pton(AF_INET, origin.substr(8, sep-8).c_str(), &addr) != 1 ||
        (ntohl(addr.s_addr) >> 16) != 0xc0a8 ||
        !realtime.websearch_api_key.empty() || realtime.api_key.size() != 64 ||
        realtime.api_key.find_first_not_of("0123456789abcdef") != std::string::npos)
      throw std::runtime_error("invalid private relay configuration");
  }
  if (realtime.api_key.empty()) {
    throw std::runtime_error("realtime.api_key is required");
  }
}

Config load(const std::string& path, bool memory_only) {
  Config cfg;
  cfg.realtime.protocol="o2";
  if (!path.empty()) {
    auto sections = ParseIni(path);

    if (auto it = sections.find("realtime"); it != sections.end()) {
      const auto& kv = it->second;
      SetIfPresent(kv, "relay_origin", &cfg.realtime.relay_origin);
      if(!cfg.realtime.relay_origin.empty()) cfg.realtime.preset.ca_file = "relay.crt";
      SetIfPresent(kv, "protocol", &cfg.realtime.protocol);
      SetIfPresent(kv, "api_key", &cfg.realtime.api_key);
      SetIfPresent(kv, "app_id", &cfg.realtime.app_id);
      SetIfPresent(kv, "access_token", &cfg.realtime.access_token);
      SetIfPresent(kv, "secret_key", &cfg.realtime.secret_key);
      SetIfPresent(kv, "model", &cfg.realtime.preset.model);
      SetIfPresent(kv, "voice", &cfg.realtime.preset.voice);
      SetIfPresent(kv, "bot_name", &cfg.realtime.preset.bot_name);
      SetIfPresent(kv, "system_role", &cfg.realtime.preset.system_role);
      SetIfPresent(kv, "speaking_style", &cfg.realtime.preset.speaking_style);
      SetIfPresent(kv, "websearch_api_key", &cfg.realtime.websearch_api_key);
      if (auto r = kv.find("resume_dialog"); r != kv.end()) {
        if (r->second != "on" && r->second != "off")
          throw std::runtime_error("realtime.resume_dialog must be on or off");
        cfg.realtime.resume_dialog = r->second == "on";
      }
    }

    if (auto it = sections.find("realtime.o2"); it != sections.end()) {
      if(auto value=it->second.find("end_smooth_window_ms");value!=it->second.end()) {
        size_t parsed=0;
        try{cfg.realtime.o2_end_smooth_window_ms=std::stoi(value->second,&parsed);}
        catch(...){throw std::runtime_error("invalid realtime.o2.end_smooth_window_ms");}
        if(parsed!=value->second.size())throw std::runtime_error("invalid realtime.o2.end_smooth_window_ms");
      }
      SetIfPresent(it->second,"voice",&cfg.realtime.o2_voice);
    }

    if (auto it = sections.find("wakeup"); it != sections.end()) {
      const auto& kv = it->second;
      if (auto agc = kv.find("kws_agc"); agc != kv.end()) {
        if (agc->second == "on") cfg.wakeup.kws_agc = true;
        else if (agc->second == "off") cfg.wakeup.kws_agc = false;
        else throw std::runtime_error("wakeup.kws_agc must be on or off");
      }
      SetIfPresent(kv, "say_hello", &cfg.wakeup.say_hello);
      if (auto s = kv.find("spoken_cues"); s != kv.end()) {
        if (s->second != "on" && s->second != "off")
          throw std::runtime_error("wakeup.spoken_cues must be on or off");
        cfg.wakeup.spoken_cues = s->second == "on";
      }
      SetIfPresent(kv, "keywords_file", &cfg.wakeup.keywords_file);
      SetIfPresent(kv, "kws_threshold", &cfg.wakeup.kws_threshold);
      if(auto threads=kv.find("kws_num_threads");threads!=kv.end()) {
        size_t parsed=0;
        try {cfg.wakeup.kws_num_threads=std::stoi(threads->second,&parsed);}
        catch(...) {throw std::runtime_error("wakeup.kws_num_threads must be a positive integer");}
        if(parsed!=threads->second.size())throw std::runtime_error("wakeup.kws_num_threads must be a positive integer");
      }
      SetIfPresent(kv, "exit_playback_threshold", &cfg.wakeup.exit_playback_threshold);
      if (auto shift = kv.find("s32_shift"); shift != kv.end()) {
        if (shift->second == "8") cfg.wakeup.s32_shift = 8;
        else if (shift->second == "16") cfg.wakeup.s32_shift = 16;
        else throw std::runtime_error("wakeup.s32_shift must be 8 or 16");
      }
      if (auto channel = kv.find("input_channel"); channel != kv.end()) {
        if (channel->second == "beamformed") cfg.wakeup.input_channel = -1;
        else if (channel->second == "0" || channel->second == "1" || channel->second == "2")
          cfg.wakeup.input_channel = channel->second[0] - '0';
        else throw std::runtime_error("wakeup.input_channel must be beamformed or 0..2");
      }
    }

    if (auto it = sections.find("conversation"); it != sections.end()) {
      const auto& kv = it->second;
      if(auto v=kv.find("smart_turn");v!=kv.end()) {
        if(v->second=="on")cfg.conversation.smart_turn=true;
        else if(v->second=="off")cfg.conversation.smart_turn=false;
        else throw std::runtime_error("conversation.smart_turn must be on or off");
      }
      if(auto v=kv.find("ordinary_barge_in");v!=kv.end()) {
        if(v->second=="on")cfg.conversation.ordinary_barge_in=true;
        else if(v->second=="off")cfg.conversation.ordinary_barge_in=false;
        else throw std::runtime_error("conversation.ordinary_barge_in must be on or off");
      }
      SetIfPresent(kv, "duplex_mode", &cfg.conversation.duplex_mode);
      SetIfPresent(kv, "echo_canceller", &cfg.conversation.echo_canceller);
      if (auto limit = kv.find("daily_token_limit"); limit != kv.end()) {
        if (limit->second.empty() ||
            !std::all_of(limit->second.begin(), limit->second.end(),
                         [](unsigned char c) { return std::isdigit(c); })) {
          throw std::runtime_error("conversation.daily_token_limit must be decimal");
        }
        try { cfg.conversation.daily_token_limit = std::stoull(limit->second); }
        catch (...) { throw std::runtime_error("conversation.daily_token_limit is too large"); }
      }
      for (const auto& [key, target] :
           {std::pair<const char*, int*>{"idle_seconds", &cfg.conversation.idle_seconds},
            {"smart_turn_complete_ms", &cfg.conversation.smart_turn_complete_ms},
            {"smart_turn_open_ms", &cfg.conversation.smart_turn_open_ms},
            {"absolute_timeout_seconds", &cfg.conversation.absolute_timeout_seconds},
            {"barge_processing_io_delay_hint_ms", &cfg.conversation.barge_processing_io_delay_hint_ms}}) {
        if (auto value = kv.find(key); value != kv.end()) {
          const auto& raw = value->second;
          if (raw.empty() || !std::all_of(raw.begin(), raw.end(),
              [](unsigned char c) { return std::isdigit(c); })) {
            throw std::runtime_error(std::string("conversation.") + key + " must be decimal");
          }
          try { *target = std::stoi(raw); }
          catch (...) { throw std::runtime_error(std::string("conversation.") + key + " is too large"); }
        }
      }
    }

    if (auto it = sections.find("memory"); it != sections.end()) {
      const auto& kv = it->second;
      if (auto enabled = kv.find("enabled"); enabled != kv.end()) {
        if (enabled->second == "on") cfg.memory.enabled = true;
        else if (enabled->second == "off") cfg.memory.enabled = false;
        else throw std::runtime_error("memory.enabled must be on or off");
      }
      SetIfPresent(kv, "server_url", &cfg.memory.server_url);
      SetIfPresent(kv, "server", &cfg.memory.server_url);
      SetIfPresent(kv, "device_id", &cfg.memory.device_id);
      SetIfPresent(kv, "device_secret_file", &cfg.memory.device_secret_file);
      SetIfPresent(kv, "device_secret", &cfg.memory.device_secret);
      SetIfPresent(kv, "cache_dir", &cfg.memory.cache_dir);
      SetIfPresent(kv, "identity_question", &cfg.memory.identity_question);
      if(auto v=kv.find("child_names");v!=kv.end()) {
        std::istringstream names(v->second);std::string name;
        while(std::getline(names,name,',')) {
          const auto first=name.find_first_not_of(" \t\r\n");
          if(first==std::string::npos)continue;
          name=name.substr(first,name.find_last_not_of(" \t\r\n")-first+1);
          if(cfg.memory.child_names.size()<16)cfg.memory.child_names.push_back(name);
        }
      }
      if(auto v=kv.find("identity_text_log");v!=kv.end()) {
        if(v->second=="on")cfg.memory.identity_text_log=true;
        else if(v->second=="off")cfg.memory.identity_text_log=false;
        else throw std::runtime_error("memory.identity_text_log must be on or off");
      }
    }

    if (auto it = sections.find("stop_key"); it != sections.end()) {
      const auto& kv = it->second;
      SetIfPresent(kv, "device", &cfg.stop_key.device);
      if (auto code = kv.find("key_code"); code != kv.end()) {
        const auto& raw = code->second;
        if (raw == "-1") cfg.stop_key.key_code = -1;
        else {
          if (raw.empty() || !std::all_of(raw.begin(), raw.end(),
              [](unsigned char c) { return std::isdigit(c); }))
            throw std::runtime_error("stop_key.key_code must be decimal or -1");
          try { cfg.stop_key.key_code = std::stoi(raw); }
          catch (...) { throw std::runtime_error("stop_key.key_code is too large"); }
        }
      }
    }

    if (auto it = sections.find("audio"); it != sections.end()) {
      const auto& kv = it->second;
      SetIfPresent(kv, "playback_gain", &cfg.audio.playback_gain);
      if (auto dump = kv.find("dump_output_audio_raw"); dump != kv.end()) {
        if (dump->second != "0" && dump->second != "1")
          throw std::runtime_error("audio.dump_output_audio_raw must be 0 or 1");
        cfg.audio.dump_output_audio_raw = dump->second == "1";
      }
      if (auto led = kv.find("led"); led != kv.end()) {
        if (led->second != "on" && led->second != "off")
          throw std::runtime_error("audio.led must be on or off");
        cfg.audio.led = led->second == "on";
      }
    }
  }

  // The device-specific binding is optional. Never send a provider credential
  // to a LAN endpoint or rewrite the original provider configuration.
  const auto sep = path.find_last_of('/');
  const auto base = sep == std::string::npos ? std::string("./") : path.substr(0, sep+1);
  if (path.substr(sep == std::string::npos ? 0 : sep+1) == "config.ini" && !memory_only) {
    const auto binding = base + "relay.device";
    struct stat info{};
    if (lstat(binding.c_str(), &info)==0) {
      if (!cfg.realtime.relay_origin.empty() || cfg.realtime.protocol!="v3" ||
          cfg.memory.enabled || cfg.conversation.ordinary_barge_in ||
          cfg.conversation.duplex_mode!="full")
        throw std::runtime_error("incompatible device relay settings");
      std::string token;
      if (!LoadMemorySecret(binding, &token))
        throw std::runtime_error("invalid private device binding");
      cfg.realtime.preset.ca_file = base + "relay.crt";
      cfg.realtime.relay_origin = RelayOrigin(cfg.realtime.preset.ca_file);
      cfg.realtime.api_key = std::move(token);
      cfg.realtime.websearch_api_key.clear();
      cfg.realtime.resume_dialog = true;
      cfg.audio.led = true;
      cfg.wakeup.spoken_cues = true;
      cfg.wakeup.say_hello.clear();
      cfg.conversation.echo_canceller = "subband";
      cfg.conversation.smart_turn = false;
      // Boot with the tested default. The authenticated idle heartbeat
      // applies the user's actual setting independently of startup order.
      cfg.wakeup.kws_threshold = Wakeup{}.kws_threshold;
    } else if (errno!=ENOENT) {
      throw std::runtime_error("cannot inspect device binding");
    }
  }
  if (cfg.memory.enabled && !cfg.memory.device_secret_file.empty()) {
    cfg.memory.device_secret.clear(); // Explicit file never falls back to an inline secret.
    if (!LoadMemorySecret(cfg.memory.device_secret_file, &cfg.memory.device_secret)) {
      cfg.memory.enabled = false;
      cfg.memory.secret_file_failed = true;
    }
  }
  cfg.normalize();
  cfg.validate(memory_only);
  return cfg;
}

}  // namespace xiaoai_plus::config
