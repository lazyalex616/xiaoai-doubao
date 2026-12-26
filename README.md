# 小爱变豆包
## Home assistant branch

This branch keeps the upstream installer and adds an optional single-speaker LAN gateway in `panel/`.
It integrates the stock ring, subband echo cancellation, spoken cues, Seeduplex search and session resumption.
The device application and the gateway can be deployed separately. This integration requires no firmware change
on an already provisioned OH2P. The rest of this README describes the upstream, direct-to-provider workflow.

### Gateway

Use the bundled Compose file from a private deployment directory, outside the checkout.

- Set `LAN_IP` in `.env` to the NAS address on a trusted 192.168.x.0/24 network. Bindings are IPv4-only.
  The console uses HTTP port 18761 without login. Anyone on that subnet can change settings.
  Requests must use the literal address, and writes must be same-origin JSON. Do not publish either port.
- Put the three runtime Python modules and the HTML, JS and CSS assets from `panel/` in `app/`.
  Install `aiohttp==3.14.5` and its dependencies in `pylib/` for the container's Python 3.12 and architecture.
- Provision `state/` for UID 10001, mode 0700. All credential files use mode 0600. Use a vault to supply a
  unique 64-character lowercase hexadecimal token in `device` and the TLS pair in `relay.key` and `relay.crt`.
  The dedicated certificate must include the literal LAN address as both a DNS and IP SAN for the embedded clients.
- Seed `settings.json` in that directory with the object below. Supply keys through private runtime provisioning
  or the console. The search credential is separate from the voice credential. Leave an unused key empty.

```json
{"revision":1,"provider":"doubao","search":false,"search_type":"default","sensitivity":"high","keys":{"doubao":"","search":"","gemini":""}}
```

The gateway connects to one provider per call. Changes to credentials, provider, model, search or voice apply on
the next call. Doubao uses Seeduplex 3.0 (1.2.6.1). Gemini Live 1 and Gemini 4 Live use BidiGenerateContent.
Only usage totals are persisted to SQLite. Cost is an estimate before credits and search fees. No audio or
transcripts are stored on the gateway. A Gemini resumption handle is kept in memory for up to an hour.
Provider availability and costs depend on the connected project. The gateway never sends audio to another
provider on failure.

### Existing OH2P client

For an existing v3 full-duplex install with memory and ordinary barge-in off, keep the original
`config.ini` intact. Install the rebuilt binary, the public `relay.crt` and a separate `relay.device`
beside it. The binding file contains only the 64-character device token (optional final LF), mode 0600.
The certificate common name and both SAN entries must identify the same private IPv4 address.
Use the service account as owner. Start without an explicit relay origin in the config. The binding
overrides credentials in memory, enables local cues, ring, subband echo control and session resumption,
and selects the endpoint from the certificate. The original provider credentials stay on disk unused.
Check with `--check-config -c config.ini` and confirm the applied revision on the console after startup.
The listener handles four tone combinations of the full repeated phrase and applies changes while idle.

For a new install using an explicit relay origin, omit `relay.device` and follow these steps instead.

Install the rebuilt ARM executable and the public `relay.crt` beside the private `config.ini`. Keep the
device's existing assets and persona. Under `[realtime]`, set `relay_origin` to `https://<NAS IPv4>:18762`,
`protocol = v3`, `model = 1.2.6.1`, `resume_dialog = on`, and `api_key` to the device token. Remove cloud
keys from the device config. Keep `[memory] enabled = off`. Under `[conversation]`, use
`duplex_mode = full`, `echo_canceller = subband` and `smart_turn = off`. For local cues, use
`[wakeup] spoken_cues = on` with a populated phrases directory and empty `say_hello`.
Use `kws_threshold = 0.035`. Legacy per-line thresholds for the repeated Doubao phrase are ignored.
The listener applies sensitivity changes while idle. Verify config with `--check-config -c config.ini`.
The stock assistant retains its own voice, wake word and system behavior.

Both providers share a bounded local command set. Native volume, playback, one-time alarms and timers
use fixed ubus calls. Night mode and stock voice are read-only. Lights use constrained room, brightness
and color temperature templates. A successful light command means the request was submitted to XiaoAi.
The lamp state is unknown. Media skips only verify a playing state. No arbitrary shell or raw NLP tool
is exposed. Only the relay mode enables these commands.

### Stock XiaoAi replies on OH2P

The five native reply preferences apply to color temperature, brightness, light power, speaker
volume and alarm volume. A checked switch plays the original response. An unchecked switch requests
quiet handling of known success phrases and already-at-target replies. A new gateway defaults all five
to unchecked. Old clients retain stock playback and the console marks unavailable controls.

The optional relay client follows new local events only. It pairs a final voice command and a short
response by dialogue ID, requires the local TTS stream and a recent timestamp, and accepts only
whole known replies. Errors, unknown wording and mismatched replies pass through. The device sends
capability bits and a counter to the gateway. The counter records matching playback starts under
a mute lease. It cannot measure acoustic silence or verify the physical lamp. No transcript is sent
to the console, and the gateway does not need access to a home automation hub.

The implementation temporarily lowers the shared ALSA playback channel during a match. It never
sends stop or pause commands, and never writes the saved volume. A watchdog restores the previous
levels on completion, missing playback start, timeout or parent exit, unless another mixer client
changed them. An opening syllable may escape and simultaneous audio can be attenuated. Only install
this build where that behavior is acceptable. Killing the watchdog itself or a persistent mixer
failure can prevent restoration. The stock firmware and its dialogue history are unchanged.

Two optional targets are excluded from normal builds. `oh2p_prompt_transition` follows the previous
client only during an in-place upgrade. It checks the old executable inode, exits on client replacement,
and reports filter capabilities separately from the previous client's voice and wake state. Its heartbeat
cannot mark a disconnected speaker as online. A normal boot uses the integrated filter directly.

`oh2p_prompt_probe` is a foreground hardware fixture. It requires an idle speaker and four length-prefixed
stereo 48 kHz signed 16-bit PCM buffers. It changes the real mixer and can play audible audio. Do not run
it as a background task. For isolated Linux checks, compile its source and `src/app/native_wake_monitor.cpp`
with `-DOH2P_HOST_SIM -Itests/prompt_fixture -Isrc`. This test uses a fake mixer and an ALSA null sink.
It checks the timing of synthetic events, the PCM peaks before and after filtering, and the failure path.
It does not measure the speaker or use the microphone.

For offline tests use Python 3.12 with aiohttp and run
`python -m unittest panel.test_server panel.test_doubao panel.test_gemini` from the repository root.
The existing CMake host harness also contains the native control and wake-word tests.


把家里的小米小爱音箱 Pro，改成孩子的英语玩伴。

孩子喊一声"豆包豆包"，就能和豆包用英语聊天。豆包认得家里每个孩子，下次还记得上次聊到哪儿。爸爸妈妈可以在手机网页上看孩子每天聊了什么。原来的"小爱同学"照常能用，开灯、放歌都不受影响。

## 它能做什么

- **两个助手一起用**：喊"豆包豆包"找豆包，喊"小爱同学"还是原来的小爱。
- **陪孩子说英语**：豆包只说英语，用简单的词陪孩子讲故事、猜谜语、讲笑话、做游戏。孩子说错了不批评，豆包会在回答里自然地把对的说法说一遍。孩子说中文，豆包就用简单的英语说一遍，接着玩。
- **认得是谁**：一开始先问"Hi! Are you Amy or Ben?"（换成你家孩子的英文名）。认错了，孩子说一下自己的名字就能改。
- **记得上次聊了什么**：下次再叫它，它会用英语问"上次我们聊了……，接着聊还是换个新的？"
- **爸爸妈妈能看**：在手机网页上看每个孩子每天聊了什么、说了哪些英文，也能删掉记录。每天晚上还能把当天的概况发到企业微信。
- **可以换成美式口音**：默认是中文女声，说英文带点中文口音。想要美式口音，对 AI 助手说"帮我换成美式口音"，只改一行设置，方法见[搭建指南](docs/搭建指南.md#换成美式口音可选)。
- **等孩子说完**：孩子说英语常常停下来想词，豆包会多等一会儿，不抢话。
- **说话就能操作**：说"大声点""小声点"调音量；说"再见"结束；没人说话 30 秒，自动结束。
- **连不上会提醒**：额度用完或断网时，小爱会说"豆包连不上了，请告诉爸爸妈妈"。

"认得是谁""记得上次"和"爸爸妈妈能看"这三项，需要另外准备一台服务器，见下面"改之前要知道"。

## 我家的音箱能改吗？

下面三条都满足才行：

1. **音箱是"小米智能音箱 Pro"**。其他小爱型号没试过；小度、天猫精灵等别的牌子不支持，也没有计划支持。
2. **音箱的系统版本是 1.62.2 或 1.62.41**。在米家 App 里打开这台音箱的设置就能看到（位置以 App 为准）。其他版本先别动。
3. **有一台电脑**。苹果芯片的 Mac 最省事：有现成的脚本，每一步自动检查，不对就停。2020 年底以后买的 Mac 基本都是：点屏幕左上角的苹果图标，选"关于本机"，芯片那一栏写着 M1、M2、M3、M4 之类就对了。只有 Windows 电脑也可以，已有网友在 Windows 11 上装成功：让 AI 助手照着脚本一步步手动做，见[搭建指南](docs/搭建指南.md)里"用 Windows 电脑"一节。

不满足也可以看看原理：[原理](docs/原理.md)讲清了每一步是怎么回事，[移植到其他设备](docs/移植到其他设备.md)写了换一台设备要改哪些地方。懂技术的朋友可以照着试，成功了欢迎回来分享。

## 改之前要知道

- **有风险**：改装要"刷机"，有可能把音箱刷坏，会失去保修，还可能违反小米的用户协议。除了作者家，还有三位网友装成功了，其中一位用的是 Windows。但每台音箱情况不同，后果要自己承担。
- **聊天要花钱，钱付给火山引擎**：豆包的语音服务来自火山引擎（字节跳动的云服务），要你自己注册账号、开通服务，这项服务是收费的。新开通有免费额度，我们家孩子天天聊，用了几周就用完了。用完以后具体怎么收费、一个月要花多少，我们自己也还没摸清，请以火山引擎官网的价格和你自己的账单为准。
- **认人、记住上次、家长网页，需要一台服务器**：要你自己租一台云服务器、准备一个网址。不弄也能正常聊天，只是豆包不认人，也不记得上次聊了什么。
- **别接受小米的系统升级**：升级会把改装冲掉。音箱不会坏，小爱照常能用，只是豆包没了，要重新改一遍。装好后，在米家 App 里把这台音箱的**自动升级关掉**（名字以 App 为准）：已经有网友没关，音箱在后台被自动升级了。

## 怎么改

**办法一：让 AI 助手带着你做，不用懂编程。**

1. 在本页面上方点绿色的"Code"按钮，选"Download ZIP"，下载后解压。
2. 打开 Claude Code 或 Codex 这类 AI 编程助手（需要有它们的账号），让它打开刚才解压的文件夹。
3. 对它说："帮我把音箱改装成豆包。"

项目里已经给它写好了说明。它会一步一步告诉你：什么时候插线、什么时候拔电源、去火山引擎的网页点哪里。真正动手刷机之前，它会先把风险讲清楚，等你明确同意才做。

全程大约需要：电脑上准备 10 分钟、刷机 10 分钟（真正读写只要一两分钟，等待和重试占大头）、开通火山引擎 15 分钟、装程序 10 分钟。第一次进刷机模式可能要试几次，作者自己也试了好几次才成功。

**办法二：找作者代改。** 加微信 **zd201893**，备注"小爱改装"。

## 孩子的数据去了哪里

- 孩子说话的声音，直接从音箱发给火山引擎，用来实时对话。
- 聊天的文字记录，存在你自己租的服务器上，作者看不到。没有服务器，就不保存文字记录。
- 爸爸妈妈可以随时在网页上删掉记录。等音箱同步之后，豆包就不会再提。

## 关于这个项目

这是一个爸爸给自家孩子做的英语玩伴。家里没人能陪孩子说英语，又不想让孩子总盯着屏幕，就把家里的小爱音箱改成了能记住孩子的豆包。

微信只处理代改装。自己改的时候遇到问题，请在本页面上方的"Issues"里留言，别人遇到同样的问题也能看到。

---

## 给懂技术的朋友

- 原理：[docs/原理.md](docs/原理.md)；移植到别的型号：[docs/移植到其他设备.md](docs/移植到其他设备.md)
- 手动操作步骤：[docs/搭建指南.md](docs/搭建指南.md)；火山引擎开通和看账单：[docs/火山引擎开通.md](docs/火山引擎开通.md)
- 给 AI 助手的说明：[AGENTS.md](AGENTS.md)
- 想支持别的型号或 Windows，欢迎在 Issues 里讨论，也欢迎提交代码。只有 Windows 电脑的，看[搭建指南](docs/搭建指南.md)里"用 Windows 电脑"一节，已有网友在 Windows 11 上装成功。

```
xiaoai-plus/   音箱端程序（C++，交叉编译后在音箱上运行）
server/        记忆后台和家长页（Python）
setup/         分步改装脚本
docs/          原理、移植、搭建指南、火山引擎开通
```

### 致谢

本项目基于 [kslr/xiaoai-plus](https://github.com/kslr/xiaoai-plus)（MIT）开发。让音箱接入豆包实时语音、自定义唤醒词这些底层能力都来自 xiaoai-plus，而 xiaoai-plus 又建立在 [idootop/open-xiaoai](https://github.com/idootop/open-xiaoai) 的工作之上。感谢两位作者。

我们在它们的基础上加了：儿童英语玩伴、认人和纠正、跨天记忆、记忆后台和家长页、企业微信日报，以及针对孩子声音的唤醒调优。

其他第三方组件见 [THIRD_PARTY.md](THIRD_PARTY.md)。

### 许可与声明

MIT 许可，见 [LICENSE](LICENSE)。

本项目是个人作品，与小米、字节跳动、火山引擎没有任何关系。"小爱同学""豆包"是各自公司的商标。
