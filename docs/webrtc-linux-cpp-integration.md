# 在自研 Linux C/C++ 应用中集成 WebRTC

> 面向场景：你有一个 Linux 上的 C/C++ 程序（设备端、机器人、桌面客户端、采集/编码服务、工业网关……），
> 需要与浏览器或其它终端做**实时音视频** / **低延迟数据通道**互通。
> 本文覆盖：选型、三条主流集成路线（含可运行代码）、信令设计、NAT/TURN 部署、排障与生产化。

目录

- [0. 结论先行](#0-结论先行)
- [1. WebRTC 到底包含哪些部分](#1-webrtc-到底包含哪些部分)
- [2. 选型：三条路线怎么选](#2-选型三条路线怎么选)
- [3. 信令：绕不开的第一件事](#3-信令绕不开的第一件事)
- [4. 路线 A：libdatachannel（C API，推荐大多数应用）](#4-路线-alibdatachannelc-api推荐大多数应用)
- [5. 路线 B：GStreamer webrtcbin（有管线就用它）](#5-路线-bgstreamer-webrtcbin有管线就用它)
- [6. 路线 C：Google libwebrtc 原生 C++](#6-路线-cgoogle-libwebrtc-原生-c)
- [7. Linux 音视频采集与编码（自备管线时必读）](#7-linux-音视频采集与编码自备管线时必读)
- [8. 网络与部署：STUN / TURN / 防火墙](#8-网络与部署stun--turn--防火墙)
- [9. 调试与排障](#9-调试与排障)
- [10. 生产化 checklist](#10-生产化-checklist)
- [11. 参考资料](#11-参考资料)

---

## 0. 结论先行

| 你的场景 | 推荐方案 | 说明 |
|---|---|---|
| 只要**数据通道**（控制指令、文件、遥测、远程操作），音视频另有人管 | **libdatachannel**（C API） | 轻量、几 MB、依赖少、C 直接调用，ICE/DTLS/SRTP/SCTP 全都有 |
| 已有 **GStreamer 管线**（v4l2src、rtspclientsink、硬件编码器） | **GStreamer webrtcbin** | 复用现有元素，代码量最小；LGPL |
| 要**完整的浏览器级体验**：回声消除、带宽自适应、屏幕共享、simulcast | **Google libwebrtc**（C++） | 功能最全，但构建重、无稳定 ABI、需自己包一层 C 接口 |
| 需要**多方通话 / 录制 / 转推 RTMP/RTSP/GB28181** | 不要用 P2P：用 **MediaMTX / SRS / Janus / mediasoup / OvenMediaEngine**，客户端改用 **WHIP/WHEP** 接入 | 自己写 SFU 是另一个项目 |
| 嵌入式 / 资源受限，但需要端到端加密传输 | **libdatachannel**，或 **Amazon KVS WebRTC C SDK**（Apache-2.0，纯 C） | KVS SDK 与 AWS 服务强绑定，但代码可借鉴 |
| 需要**极简发布端**：Linux 应用把摄像头推到浏览器/录制服务器 | GStreamer + **whipclientsink**（gst-plugins-rs），或 libwebrtc | WHIP 用 HTTP POST 交换 SDP，**不用自建信令** |

**先别急着编译 libwebrtc。** 它需要 20 GB+ 磁盘、几十分钟到几小时的编译，而且 API 每个版本都在变。
建议顺序：

1. 先把**信令 + 一对 DataChannel** 跑通（libdatachannel 半小时能跑起来，示例见 `examples/libdatachannel-c/`）；
2. 再接媒体（选 webrtcbin 或 libwebrtc）；
3. 最后处理 NAT/TURN 与生产化。

---

## 1. WebRTC 到底包含哪些部分

WebRTC 不是一个库，而是一组 IETF/W3C 标准拼起来的协议栈。一个 Linux 应用要"集成 WebRTC"，
本质上是把这几个模块接进你自己的事件循环：

```
   ┌─────────────── 你的应用 ───────────────┐
   │  业务逻辑 / UI / 设备控制               │
   │                                        │
   │  ① 信令（必须自己实现）                 │  ← 交换 SDP + ICE candidate
   │     WebSocket / HTTP / MQTT / 私有协议   │
   │                                        │
   │  ② 媒体管线（可选，看你选哪条路线）      │
   │     采集 → AEC/NS/AGC → 编码 → RTP 打包 │
   │                                        │
   │  ③ WebRTC 传输栈                        │  ← 库负责
   │     ICE(STUN/TURN) → DTLS → SRTP/SCTP   │
   │     + RTCP（NACK/PLI/REMB/TWCC）        │
   └────────────────────────────────────────┘
                    ↓ UDP/TCP
                对端（浏览器/另一台设备）
```

关键事实：

- **信令不在 WebRTC 标准里**。SDP 怎么传、房间怎么管、谁先 offer，全部由你决定。90% 的"集成失败"其实是信令没设计好。
- **媒体平面**由库负责：ICE 打洞、DTLS 握手、SRTP 加解密、RTP/RTCP 收发。
- **媒体处理**（采集、编码、AEC、抖动缓冲、带宽估计）在三条路线里归属不同，见下表。

| 能力 | 浏览器 | libdatachannel | GStreamer webrtcbin | Google libwebrtc |
|---|---|---|---|---|
| ICE / DTLS / SRTP | ✅ | ✅（内置 libjuice 或 libnice） | ✅（libnice） | ✅ |
| SCTP DataChannel | ✅ | ✅ | ✅（需 usrsctp） | ✅ |
| RTP 打包/解包 | ✅ | ✅（packetizer/depacketizer） | ✅（pay/depay 元素） | ✅ |
| 音视频编解码 | ✅ | ❌ 自备（x264/OpenH264/libvpx/libopus） | ✅ 现成元素 | ✅ 内置 + 可选硬件 |
| AEC / NS / AGC | ✅ | ❌ 自备 | ⚠️ `webrtcdsp` + `webrtcechoprobe` | ✅ AEC3 |
| 抖动缓冲 / 音画同步 | ✅ | ⚠️ 需自己做 | ✅ | ✅ |
| 带宽估计 / 拥塞控制 | ✅ | ⚠️ 只有 REMB/pacing 等部件 | ⚠️ 部分（TWCC 需配置） | ✅ 完整（GCC/TWCC） |
| 编译时间 | — | 几分钟 | 装包即可 | 数十分钟~数小时 |
| 许可证 | — | MPL-2.0 | LGPL-2.1+ | BSD-3-Clause |

---

## 2. 选型：三条路线怎么选

### 2.1 libdatachannel —— 轻量、C 友好

- 纯 C/C++ 实现，**自带 C API**（`rtc/rtc.h`），不需要 GObject，不需要 C++ 异常/RTTI 之外的东西。
- 依赖：OpenSSL/GnuTLS/MbedTLS 三选一 + usrsctp + libjuice（或 libnice）+ libsrtp（媒体时）。
- 只支持 **BUNDLE** 模式（所有媒体/数据走一个传输），这对 WebRTC 端点是标准做法，不影响互通。
- 媒体能力 = **传输 + RTP 打包/解包**；**编码器、解码器、AEC、抖动缓冲要你自己提供**。
- 适合：控制类应用、设备联网、嵌入式、想完全掌控媒体管线的项目。

### 2.2 GStreamer webrtcbin —— 已有管线的首选

- `webrtcbin` 是 GStreamer 的 PeerConnection 元素，实现了 offer/answer、ICE、DTLS、SRTP、DataChannel。
- 采集/编码/渲染全部用现成元素：`v4l2src`、`x264enc`、`rtph264pay`、`decodebin`、`autovideosink`……
- 适合：已经在用 GStreamer（比如做 RTSP 拉流、录像、硬件编码），或者不想自己写采集与编解码。
- 代价：需要理解 GObject/GstPad/信号、`GstPromise` 异步模型；摄像头/麦克风设备侧控制（曝光、增益）要写 v4l2/alsa 代码或走 `v4l2src` 属性。

### 2.3 Google libwebrtc —— 功能最全，成本最高

- 浏览器同款实现：AEC3、噪声抑制、自动增益、带宽估计、simulcast、屏幕共享、硬件编码适配。
- 没有稳定 ABI：**必须固定到某个 commit/branch-heads，并在你的 CI 里一起编译**。
- 通常做法是包一层**稳定的 C 接口**（`.so` + 头文件），或者干脆把 WebRTC 放进独立进程，主程序通过 IPC 通信，避免 C++ 符号冲突和崩溃扩散。
- 适合：对通话质量有硬要求（会议、远程操控、工业巡检），且团队能承担构建维护成本。

### 2.4 不要自己写 SFU

多方（>2 人）、录制、转推、大规模分发，属于媒体服务器领域：

- **MediaMTX**：单二进制，支持 WebRTC(WHIP/WHEP)、RTSP、RTMP、SRT、HLS，最容易上手。
- **SRS 6**：国产、文档多，支持 WebRTC/WHIP/WHEP、GB28181、RTMP 转推。
- **Janus**：C 写成，插件化网关，适合做定制媒体处理。
- **mediasoup**：C++ SFU 库（不是服务器），你自己写 Node/C++ 业务层，控制力最强。
- **OvenMediaEngine / LiveKit**：开箱即用的低延迟流媒体/会议平台。

**WHIP/WHEP**（IETF WISH 工作组标准，用 HTTP POST/PATCH 交换 SDP）是近年最省事的接入方式：
POST 一个 offer 就拿到 answer，不需要自己写 WebSocket 信令。GStreamer 侧的 `whipclientsink` / `whepsrc` 在 `gst-plugins-rs` 里。

---

## 3. 信令：绕不开的第一件事

### 3.1 最小协议（JSON over WebSocket）

对于 P2P 直连，只需要三类消息：

```json
// 1) 会话描述：sdp 必须是完整 SDP 文本（含 \r\n）
{"type":"offer",  "sdp":"v=0\r\no=- 4611 2 IN IP4 127.0.0.1\r\n..."}
{"type":"answer", "sdp":"v=0\r\no=- 4612 2 IN IP4 127.0.0.1\r\n..."}

// 2) trickle ICE 候选
{"type":"candidate", "candidate":"candidate:1 1 UDP 2122260223 192.168.1.10 54400 typ host",
                     "mid":"0", "mline":0}

// 3) 你自己的房间/鉴权/心跳消息（示例）
{"type":"join", "room":"robot-42", "token":"..."}
{"type":"leave"}
```

要点：

- **trickle ICE**：不要等候选收集完再发 SDP。收到候选就转发，连接建立快一个数量级。
- **角色**：约定谁 offer。最稳的是"客户端发起、服务端应答"或使用 **perfect negotiation**（见 3.4）。
- **SDP 里的 `a=ice-ufrag`、`a=fingerprint`、`a=setup`** 必须原样交换，不要改写（改写 = 自己实现 SDP munging，容易出 DTLS 角色冲突）。
- 信令消息要带**会话 ID**，浏览器刷新 / 设备重连时用于清理旧 PeerConnection。

### 3.2 交互时序

```
调用方(offerer)                         被叫方(answerer)
   │── createOffer / createDataChannel ──▶│
   │── {type:offer, sdp} ────────────────▶│ setRemoteDescription(offer)
   │                                      │ createAnswer
   │◀──────────── {type:answer, sdp} ─────│ setLocalDescription(answer)
   │ setRemoteDescription(answer)         │
   │                                      │
   │── {type:candidate, ...} ────────────▶│ addIceCandidate
   │◀──────────── {type:candidate, ...} ──│
   │                                      │
   │======== ICE 连通，DTLS 握手，SRTP =====│
```

注意：**候选可以早于 answer 到达**（offerer 在 setLocalDescription 后就开始收集）。
两端都要支持"先到先存、等 remoteDescription 设置后再 add"。

### 3.3 浏览器端最小代码（作为对端/测试工具）

```html
<script>
const pc = new RTCPeerConnection({
  iceServers: [{ urls: ['stun:stun.l.google.com:19302'] }]
});
const ws = new WebSocket(`ws://${location.hostname}:8080/signal`);

ws.onopen = async () => {
  const offer = await pc.createOffer();
  await pc.setLocalDescription(offer);
  ws.send(JSON.stringify({ type: 'offer', sdp: offer.sdp }));
};

ws.onmessage = async (ev) => {
  const msg = JSON.parse(ev.data);
  if (msg.type === 'answer') {
    await pc.setRemoteDescription({ type: 'answer', sdp: msg.sdp });
  } else if (msg.type === 'candidate' && msg.candidate) {
    // 注意：remoteDescription 未设置时浏览器会抛错，需要排队
    await pc.addIceCandidate({ candidate: msg.candidate, sdpMid: msg.mid });
  }
};

pc.onicecandidate = (e) => {
  if (e.candidate) ws.send(JSON.stringify({
    type: 'candidate', candidate: e.candidate.candidate, mid: e.candidate.sdpMid
  }));
};
pc.onconnectionstatechange = () => console.log('pc:', pc.connectionState);
</script>
```

### 3.4 双方同时 offer / 重协商：perfect negotiation

如果你要做**动态增删轨**（比如运行中打开摄像头、切换分辨率），就会需要重协商。
两端同时 offer 会冲突（glare）。标准解法是 perfect negotiation 模式：
一端固定为 `polite`（被冲突时 rollback），另一端 `impolite`；双方在 `negotiationneeded` 时发起 offer，
收到对方 offer 时按 polite 角色决定 rollback 还是忽略。

libdatachannel 和 libwebrtc 都提供 `setRemoteDescription(..., "rollback")` / `SetRemoteDescription` 相应能力；
两端角色在信令层用一个字段（如 `{"role":"polite"}`）约定好即可。

### 3.5 只用媒体服务器时：WHIP/WHEP

如果不需要 P2P，直接走 WHIP：

```bash
# 用 GStreamer（需带 whipclientsink 的 gst-plugins-rs 构建）
gst-launch-1.0 v4l2src ! video/x-raw,width=1280,height=720,framerate=30/1 ! \
  videoconvert ! x264enc tune=zerolatency bitrate=2500 speed-preset=ultrafast ! \
  rtph264pay config-interval=-1 ! whipclientsink whip-endpoint="http://mediamtx:8889/cam/whip"
```

服务端（MediaMTX）自动完成 SDP 交换、ICE、录制、转 HLS/WebRTC 分发。
**这通常是"Linux 应用 + 浏览器看画面"最短的实现路径。**

---

## 4. 路线 A：libdatachannel（C API，推荐大多数应用）

### 4.1 安装

Debian/Ubuntu 官方源**没有**这个包（AUR / vcpkg / conan / FreeBSD ports 有），Linux 上一般源码编译或使用包管理器：

```bash
# 源码构建（推荐，能锁定版本；--recurse-submodules 拉 usrsctp/libjuice/libsrtp/plog）
git clone --recurse-submodules https://github.com/paullouisageneau/libdatachannel.git
cmake -S libdatachannel -B libdatachannel/build \
      -DCMAKE_BUILD_TYPE=Release \
      -DUSE_GNUTLS=0 -DUSE_NICE=0          # 用 OpenSSL + libjuice
      # 只要数据通道、不需要媒体时加：-DNO_MEDIA=ON ; 不需要 WebSocket 时：-DNO_WEBSOCKET=ON
cmake --build libdatachannel/build -j"$(nproc)"
sudo cmake --install libdatachannel/build
sudo ldconfig

# 其它包管理器
# vcpkg: vcpkg install libdatachannel
# conan: conan install --requires=libdatachannel/<version> --build=missing
```

安装后用 CMake 引入：

```cmake
find_package(LibDataChannel CONFIG REQUIRED)
target_link_libraries(myapp PRIVATE LibDataChannel::LibDataChannel)
```

> 需要媒体（packetizer）时确保构建时 `RTC_ENABLE_MEDIA=ON`（默认开）；需要 WebSocket 信令时 `RTC_ENABLE_WEBSOCKET=ON`（默认开）。

### 4.2 核心 API 速查

| 分类 | 函数 |
|---|---|
| 全局 | `rtcInitLogger(level, cb)`、`rtcPreload()`、`rtcCleanup()`、`rtcSetThreadPoolSize(n)` |
| PeerConnection | `rtcCreatePeerConnection(&cfg)`、`rtcSetRemoteDescription(pc, sdp, type)`、`rtcSetLocalDescription(pc, type)`、`rtcAddRemoteCandidate(pc, cand, mid)`、`rtcClosePeerConnection`、`rtcDeletePeerConnection` |
| 回调 | `rtcSetLocalDescriptionCallback`、`rtcSetLocalCandidateCallback`、`rtcSetStateChangeCallback`、`rtcSetIceStateChangeCallback`、`rtcSetGatheringStateChangeCallback`、`rtcSetDataChannelCallback`、`rtcSetTrackCallback` |
| DataChannel | `rtcCreateDataChannel(pc, "label")`、`rtcCreateDataChannelEx`、`rtcSetOpenCallback`、`rtcSetMessageCallback`、`rtcSendMessage`、`rtcGetBufferedAmount`、`rtcSetBufferedAmountLowThreshold` |
| 媒体 Track | `rtcAddTrackEx(pc, &rtcTrackInit)`、`rtcSetH264Packetizer` 等、`rtcChainRtcpSrReporter`、`rtcChainRtcpNackResponder`、`rtcChainPliHandler`、`rtcSetTrackRtpTimestamp`、`rtcTransformSecondsToTimestamp`、`rtcSendMessage(track, frame, size)`、`rtcSetFrameCallback(track, cb)` |
| WebSocket | `rtcCreateWebSocket(url)`、`rtcCreateWebSocketServer(&cfg, cb)`、`rtcSendMessage(ws, ...)` |

**自动协商**：`rtcConfiguration.disableAutoNegotiation` 默认 `false`，意味着：
- 调用 `rtcCreateDataChannel()` 后库会自动生成 offer 并触发 `rtcSetLocalDescriptionCallback`；
- 调用 `rtcSetRemoteDescription(offer)` 后库会自动生成 answer。
**不要重复手动调用 `rtcSetLocalDescription()`**，那是关闭自动协商时才需要的。

### 4.3 一个完整的最小程序

见 [`examples/libdatachannel-c/`](../examples/libdatachannel-c/)：原生端起一个 WebSocket 服务器，
浏览器打开页面后发起 offer，原生端自动应答并建立 DataChannel，双方互发消息。
核心流程（节选，完整代码见示例）：

```c
/* 1) 浏览器通过 WebSocket 连上来 */
static void on_ws_client(int wsserver, int ws, void *p) {
    Conn *c = calloc(1, sizeof *c);
    c->ws = ws;
    rtcSetUserPointer(ws, c);
    rtcSetMessageCallback(ws, on_ws_message);      /* 收 SDP / candidate */
    rtcSetClosedCallback(ws, on_ws_closed);

    /* 2) 为这个连接创建 PeerConnection */
    rtcConfiguration cfg = {0};
    static const char *ice[] = { "stun:stun.l.google.com:19302" };
    cfg.iceServers = ice;
    cfg.iceServersCount = 1;

    c->pc = rtcCreatePeerConnection(&cfg);
    rtcSetUserPointer(c->pc, c);
    rtcSetLocalDescriptionCallback(c->pc, on_local_description);  /* 发出 answer */
    rtcSetLocalCandidateCallback(c->pc, on_local_candidate);      /* 发出 candidate */
    rtcSetStateChangeCallback(c->pc, on_state);
    rtcSetDataChannelCallback(c->pc, on_data_channel);            /* 收到远端通道 */
}

/* 3) 收到浏览器 offer → 自动 setLocalDescription 生成 answer */
static void on_ws_message(int ws, const char *text, int size, void *p) {
    Conn *c = p;
    json_object *root = json_tokener_parse(text);
    ...
    if (type == "offer")  rtcSetRemoteDescription(c->pc, sdp, "offer");
    if (type == "candidate") rtcAddRemoteCandidate(c->pc, cand, mid);
}

/* 4) 库生成本地描述 → 通过 WebSocket 发回浏览器 */
static void on_local_description(int pc, const char *sdp, const char *type, void *p) {
    Conn *c = p;
    json_object *o = json_object_new_object();
    json_object_object_add(o, "type", json_object_new_string(type));
    json_object_object_add(o, "sdp",  json_object_new_string(sdp));
    rtcSendMessage(c->ws, json_object_to_json_string(o), -1);
    json_object_put(o);
}
```

构建：

```bash
cmake -S examples/libdatachannel-c -B build && cmake --build build -j
./build/pc_server            # 监听 ws://0.0.0.0:8000
# 浏览器打开 examples/libdatachannel-c/web/index.html（或 python3 -m http.server 8100 后访问）
```

**音视频版本**：同一目录的 `pc_media.c`（+ `web/media.html`）把上面这套信令换成"原生端 offer、浏览器 answer"，
并补全了真实媒体链路：V4L2 采集 → I420 转换 → libvpx 编 VP8；ALSA 采集 → libopus 编 Opus；
经 `rtcSetVP8Packetizer` / `rtcSetOpusPacketizer` 打包，`rtcChainRtcpSrReporter` 做 A/V 同步，
`rtcChainPliHandler` 响应关键帧请求。它对应本节 4.4 / 4.5 的发送与接收代码，可直接对照阅读。

### 4.4 发送媒体：编码器要你自己接

libdatachannel 不编码。典型链路：

```
V4L2 采集(YUYV/MJPEG) → libyuv 转 I420 → x264/OpenH264 编码(Annex-B) → rtcSendMessage(track, 帧)
```

**H.264 发送示例**（关键参数都在 `rtcTrackInit` / `rtcPacketizerInit` 里）：

```c
static const uint8_t PT = 96, SSRC = 0xC0FFEE;   /* 与 SDP 中 payload/ssrc 对应 */

int tr = rtcAddTrackEx(pc, &(rtcTrackInit){
    .direction   = RTC_DIRECTION_SENDONLY,
    .codec       = RTC_CODEC_H264,
    .payloadType = PT,
    .ssrc        = SSRC,
    .mid         = "video",
    .name        = "camera",     /* CNAME */
    .msid        = "stream1",
    .trackId     = "video1",
    .profile     = "42e01f",     /* constrained baseline 3.1，浏览器兼容性最好 */
});

rtcPacketizerInit pkt = {
    .ssrc = SSRC, .cname = "camera", .payloadType = PT,
    .clockRate = 90000,
    .nalSeparator = RTC_NAL_SEPARATOR_LENGTH,   /* 与编码器输出一致：长度前缀 or Annex-B 起始码 */
};
rtcSetH264Packetizer(tr, &pkt);
rtcChainRtcpSrReporter(tr);                     /* 让对端能同步时间戳 */
rtcChainRtcpNackResponder(tr, 512);             /* 丢包重传 */
rtcChainPliHandler(tr, on_pli);                 /* 对端请求关键帧 → 编码器产 IDR */

/* 每次发送：先推进 RTP 时间戳，再送一帧编码数据 */
uint32_t ts;
rtcTransformSecondsToTimestamp(tr, frame_pts_seconds, &ts);  /* 秒 → 90kHz */
rtcSetTrackRtpTimestamp(tr, ts);
rtcSendMessage(tr, (const char *)annexb_au, (int)annexb_au_size);
```

要点：
- **首帧必须是 IDR**，并且 SPS/PPS 要跟着 IDR 一起发（x264 用 `repeat-headers=1`，OpenH264 用 `bEnableFrameSkip=0` + 手动塞 SPS/PPS）。
- 编码器输出格式要和 `nalSeparator` 一致；x264 输出 Annex-B（`00 00 00 01`），OpenH264 也是 Annex-B。
- **收到 PLI 必须尽快出 IDR**，否则对端一直花屏/黑屏。
- 分辨率/帧率变化 = 重新协商（新 offer），不要偷偷改编码参数。

### 4.5 接收媒体：拿到的是"编码帧"，要自己解码

```c
/* 远端 track 建立时被调用 */
static void on_track(int pc, int tr, void *p) {
    rtcSetH264Depacketizer(tr, RTC_NAL_SEPARATOR_LENGTH);  /* 输出长度前缀的 NAL */
    rtcSetFrameCallback(tr, on_video_frame);               /* 重组好的整帧 */
    rtcChainRtcpReceivingSession(tr);                      /* 维护 RTCP 状态/同步时间戳 */
}
static void on_video_frame(int tr, const char *data, int size,
                           const rtcFrameInfo *info, void *p) {
    /* 交给你选的解码器：OpenH264 / FFmpeg / VA-API ... */
    /* info->timestamp / info->timestampSeconds 可用于 A/V 同步 */
}
```

`rtcSetFrameCallback` 拿到的是 **depacketize 之后的编码帧**，不是 YUV。想直接转发到别处（比如推流到 RTMP）需要解码再编码，或者自己实现 RTP 转发中间件。

### 4.6 libdatachannel 的坑（务必看）

1. **回调线程**：所有回调在库内部线程上执行，**不要阻塞**、不要在里面做重活（编码/写盘/网络请求请投递到自己的工作队列）。
2. **删除顺序**：`rtcClosePeerConnection` → `rtcDeletePeerConnection` → 最后 `rtcCleanup()`；`rtcCleanup()` **不能在回调里调用**。
3. **`rtcSetRemoteDescription` 前不要 add candidate**，候选消息要排队到远端描述设置之后。
4. **DataChannel 大消息**：单条消息受 `rtcMaxMessageSize()` 限制（通常 64 KB / 256 KB），更大的文件要自己分片，并注意 `rtcGetBufferedAmount` 做流控，否则内存暴涨。
5. **媒体无 AEC、无抖动缓冲、无完整带宽估计**：要做通话必须自己解决，或换路线 B/C。
6. **只支持 BUNDLE**（一个传输承载所有媒体+数据），这是它自身实现决定的，与浏览器互通没问题。
7. **许可证 MPL-2.0**：修改库文件需公开修改；以动态/静态链接方式使用你的程序不受传染，但需保留版权声明与许可证文本。
8. 版本 ≥ 0.22 才有完整 media 能力（`rtcAddTrackEx`、`rtcSetFrameCallback`）；更老的版本 API 不一致，务必看仓库里对应 tag 的 `rtc/rtc.h` 与 `DOC.md`。

---

## 5. 路线 B：GStreamer webrtcbin（有管线就用它）

### 5.1 安装

```bash
# Ubuntu/Debian
sudo apt install \
  libgstreamer1.0-dev libgstreamer-plugins-base1.0-dev \
  gstreamer1.0-plugins-base gstreamer1.0-plugins-good \
  gstreamer1.0-plugins-bad gstreamer1.0-plugins-ugly \
  gstreamer1.0-nice gstreamer1.0-tools \
  libgstreamer-plugins-bad1.0-dev \
  libjson-glib-dev libsoup-3.0-dev       # 信令用（示例用 libsoup-2.4 也行）

# 验证 webrtcbin 存在
gst-inspect-1.0 webrtcbin
```

`webrtcbin` 自 GStreamer 1.16 起可用，1.18+ 支持 `latency` 属性，1.22+ 有更多统计与数据通道能力。

### 5.2 发送 + 接收一体化管线

```bash
gst-launch-1.0 \
  webrtcbin bundle-policy=max-bundle name=webrtc stun-server=stun://stun.l.google.com:19302 \
  videotestsrc is-live=true ! videoconvert ! queue ! \
    vp8enc deadline=1 keyframe-max-dist=2000 ! rtpvp8pay ! queue ! \
    application/x-rtp,media=video,encoding-name=VP8,payload=96 ! webrtc. \
  audiotestsrc is-live=true ! audioconvert ! audioresample ! queue ! \
    opusenc ! rtpopuspay ! queue ! \
    application/x-rtp,media=audio,encoding-name=OPUS,payload=97 ! webrtc.
```

要点：
- **payload 号必须和 SDP 一致**：`application/x-rtp,...,payload=96` 这里写的号会出现在 offer 里。
- 摄像头输入换成 `v4l2src device=/dev/video0 ! video/x-raw,width=1280,height=720,framerate=30/1`。
- H.264 用 `x264enc tune=zerolatency speed-preset=ultrafast bitrate=2500 key-int-max=60 ! rtph264pay config-interval=-1`。
  `config-interval=-1` 表示**每个 IDR 前都重复 SPS/PPS**，这是与浏览器互通的保险做法。

### 5.3 C 代码：我们需要自己接信令

`webrtcbin` 只负责媒体和连接，SDP/ICE 必须由你的程序转发。核心是 4 个信号/动作：

```c
GstElement *webrtc = gst_bin_get_by_name(GST_BIN(pipeline), "webrtc");

/* ① 需要协商时（管线进入 PLAYING，或加了轨道/数据通道）→ 生成 offer */
static void on_negotiation_needed(GstElement *webrtc, gpointer user_data) {
    GstPromise *promise = gst_promise_new_with_change_func(on_offer_created, user_data, NULL);
    g_signal_emit_by_name(webrtc, "create-offer", NULL, promise);
}

/* ② offer 生成完成 → 本地设置 + 通过你自己的 WebSocket 发给对端 */
static void on_offer_created(GstPromise *promise, gpointer user_data) {
    const GstStructure *reply = gst_promise_get_reply(promise);
    GstWebRTCSessionDescription *offer = NULL;
    gst_structure_get(reply, "offer", GST_TYPE_WEBRTC_SESSION_DESCRIPTION, &offer, NULL);
    gst_promise_unref(promise);

    g_signal_emit_by_name(webrtc, "set-local-description", offer, NULL);

    gchar *sdp_text = gst_sdp_message_as_text(offer->sdp);
    signal_send_offer(sdp_text);              /* ← 你的信令：{"type":"offer","sdp":...} */
    g_free(sdp_text);
    gst_webrtc_session_description_free(offer);
}

/* ③ 本地 ICE 候选 → 发给对端（trickle） */
static void on_ice_candidate(GstElement *webrtc, guint mline_index,
                             gchar *candidate, gpointer user_data) {
    signal_send_candidate(mline_index, candidate);
}

/* ④ 收到对端 SDP / candidate */
void on_remote_sdp(const gchar *sdp_text, const gchar *type) {
    GstSDPMessage *sdp;
    gst_sdp_message_new(&sdp);
    gst_sdp_message_parse_buffer((guint8 *)sdp_text, strlen(sdp_text), sdp);
    GstWebRTCSessionDescription *desc =
        gst_webrtc_session_description_new(
            strcmp(type, "offer") == 0 ? GST_WEBRTC_SDP_TYPE_OFFER
                                       : GST_WEBRTC_SDP_TYPE_ANSWER, sdp);

    if (desc->type == GST_WEBRTC_SDP_TYPE_OFFER) {
        /* 设置远端 offer 后自动创建 answer：先 set-remote，再 create-answer。
           on_answer_created 与 on_offer_created 同构：
           gst_structure_get(reply, "answer", ...) → set-local-description → 发信令 */
        GstPromise *p = gst_promise_new_with_change_func(on_answer_created, NULL, NULL);
        g_signal_emit_by_name(webrtc, "set-remote-description", desc, p);
    } else {
        g_signal_emit_by_name(webrtc, "set-remote-description", desc, NULL);
    }
    gst_webrtc_session_description_free(desc);
}

void on_remote_candidate(guint mline_index, const gchar *cand) {
    g_signal_emit_by_name(webrtc, "add-ice-candidate", mline_index, cand);
}
```

> 完整可编译版本（WebSocket 信令、数据通道、统计打印）见 GStreamer 官方示例仓库：
> `gst-examples/webrtc/sendrecv/gst/webrtc-sendrecv.c`（本文代码即按其结构精简）。

接收端：`webrtcbin` 的 `src_%u` pad 出现时接 `decodebin` → `autovideosink` / `autoaudiosink`：

```c
static void on_pad_added(GstElement *webrtc, GstPad *pad, GstElement *pipeline) {
    if (GST_PAD_DIRECTION(pad) != GST_PAD_SRC) return;
    GstElement *decodebin = gst_element_factory_make("decodebin", NULL);
    g_signal_connect(decodebin, "pad-added", G_CALLBACK(on_decodebin_pad), pipeline);
    gst_bin_add(GST_BIN(pipeline), decodebin);
    gst_element_sync_state_with_parent(decodebin);
    gst_pad_link(pad, gst_element_get_static_pad(decodebin, "sink"));
}
```

### 5.4 音频回声消除

GStreamer 侧的 AEC 走 `webrtcdsp` + `webrtcechoprobe`（gst-plugins-bad，依赖 `webrtc-audio-processing`）：

```
# 采集侧：webrtcdsp 处理麦克风
pulsesrc ! audioconvert ! audioresample ! audio/x-raw,rate=48000,channels=1 ! \
  webrtcdsp echo-cancel=true noise-suppression-level=2 gain-control=true ! \
  opusenc ! ...

# 播放侧：webrtcechoprobe 把"即将播放的远端音频"作为回声参考喂给 webrtcdsp
... ! decodebin ! audioconvert ! webrtcechoprobe ! autoaudiosink
```

注意：`webrtcdsp` 需要**参考信号**（render stream），所以播放链路里必须有 `webrtcechoprobe`，否则 AEC 不起作用。
如果不想引入 GStreamer 的音频链路，可以单独用 `libwebrtc-audio-processing`（Debian: `libwebrtc-audio-processing-dev`）
在你的 ALSA/PulseAudio 采集回调里做 AEC/NS/AGC，把播放数据交给它作为参考。

### 5.5 webrtcbin 的坑

1. **offer 里没有轨道就没有媒体**：先把 pay 元素的 caps 链到 `webrtc.`，再 `set_state(PLAYING)` 触发协商。
2. **payload 号/编码名必须与 SDP 完全一致**，否则浏览器报 `m-line 不匹配` 或黑屏。
3. **`videoconvert` 不能省**：`v4l2src` 输出的格式可能不被编码器支持。
4. **`GstPromise` 的引用计数**：`gst_promise_unref` 时机错了会崩，参照官方示例。
5. **`add-ice-candidate` 要接受空字符串**表示候选收集结束（可选）。
6. **调试**：`GST_DEBUG=webrtcbin:7,webrtc*:6,nice:6 ./app`；`GST_DEBUG_DUMP_DOT_DIR=/tmp` 导出管线图。
7. **许可证**：GStreamer 核心 LGPL-2.1+，`webrtcbin` 在 gst-plugins-bad 中同样是 LGPL；`x264enc`/`openh264enc` 分别涉及 GPL / BSD+专利，发布闭源产品时注意编解码器选择（VP8/VP9/AV1 更安全）。

### 5.6 想再省事：gst-plugins-rs 的 webrtcsink

`gst-plugins-rs` 里的 `webrtcsink` 内置了信令（自带 WebSocket 服务器 + 浏览器页面）、自动协商、码率自适应，
`whipclientsink` / `whepsrc` 则直接对接 WHIP/WHEP 服务器。如果目标只是"把 Linux 上的画面推到浏览器"，
这几乎是零代码方案。

---

## 6. 路线 C：Google libwebrtc 原生 C++

> 这是成本最高、能力最强的路线。除非你需要 AEC3/完整拥塞控制，否则先用 A/B。

### 6.1 构建

```bash
# 依赖（Ubuntu）
sudo apt install git python3 pkg-config lsb-release
sudo apt install build-essential libglib2.0-dev libgtk-3-dev \
     libgbm-dev libnss3-dev libxss-dev libasound2-dev

# 1) depot_tools
git clone https://chromium.googlesource.com/chromium/tools/depot_tools.git
export PATH="$PWD/depot_tools:$PATH"

# 2) 拉取源码（约 20~30 GB，注意磁盘）
mkdir webrtc-checkout && cd webrtc-checkout
fetch --nohooks webrtc
gclient sync

# 3) 固定版本（生产必须！记录 commit）
cd src
git checkout branch-heads/6xxx          # 或某个具体 commit

# 4) 生成构建：关闭测试/示例/工具，开 RTTI
gn gen out/Release --args='
  is_debug=false
  rtc_include_tests=false
  rtc_build_examples=false
  rtc_build_tools=false
  is_component_build=false
  use_custom_libcxx=false
  use_rtti=true
  rtc_enable_protobuf=false
  symbol_level=1
'

# 5) 编译（多核机器上通常 20~60 分钟）
ninja -C out/Release webrtc
```

产物：`out/Release/obj/libwebrtc.a`（不同版本路径/目标名可能不同，用
`gn ls out/Release | grep -i webrtc` 确认；有的版本需要 `ninja -C out/Release` 全量构建）。

**交叉编译**（ARM64 设备）：最稳妥是在目标架构的机器/容器里编译。交叉编译需要准备 sysroot，
并设置 `target_cpu="arm64"`、`target_os="linux"`、`sysroot`、`use_sysroot=false` 等参数；
clang 交叉工具链的路径问题是最常见的失败点。

### 6.2 必须做的一层封装：C ABI 或独立进程

libwebrtc **没有稳定 ABI**，且大量使用 `rtc::` 内部类型、`rtc::scoped_refptr` 等 C++ 构造。推荐两种架构：

```
方案 1：稳定 C 接口 .so
  主程序(C/C++) ── dlopen/link ──▶ libwebrtc_wrapper.so
                                    ├─ 持有 PeerConnectionFactory
                                    ├─ 回调通过函数指针 + void* user 传回
                                    └─ 内部线程：signaling/worker/network

方案 2：独立进程
  主程序 ── Unix socket / shared memory ──▶ webrtc_helper（静态链接 libwebrtc）
  优点：崩溃隔离、ABI 隔离、可单独重启；缺点：IPC 数据拷贝
```

无论哪种，接口都建议只暴露：`create/destroy`、`offer/answer`、`add_ice`、`set_remote_sdp`、
`send_data`、`on_data/on_track/on_state` 这些稳定语义。

### 6.3 关键对象与线程模型

```
PeerConnectionFactory（全局一个，创建代价高）
 ├─ network thread    ← UDP/TCP、ICE（rtc::Thread::CreateWithSocketServer）
 ├─ worker thread     ← 编码器/音频处理等 CPU 密集任务
 ├─ signaling thread  ← PeerConnection 回调和状态机
 ├─ AudioDeviceModule ← Linux 上负责麦克风采集 + 扬声器播放（AEC 的参考信号来自这里）
 └─ VideoEncoderFactory / VideoDecoderFactory / AudioMixer / AudioProcessing
```

**线程纪律**：
- `CreatePeerConnectionFactory` 的三个线程必须常驻（用 `rtc::Thread::Create*` 并 `Start()`）。
- 所有 `pc->*` 调用建议投递到 signaling thread（`signaling_thread->PostTask`）。
- 回调里不要做耗时操作；libwebrtc 内部也是这么要求的。

### 6.4 骨架代码

```cpp
#include "api/create_peerconnection_factory.h"
#include "api/peer_connection_interface.h"
#include "modules/audio_device/include/audio_device.h"
#include "rtc_base/thread.h"

using namespace webrtc;

int main() {
    auto network   = rtc::Thread::CreateWithSocketServer(); network->Start();
    auto worker    = rtc::Thread::Create();                 worker->Start();
    auto signaling = rtc::Thread::Create();                 signaling->Start();

    /* Linux 上 kPlatformDefaultAudio 会打开 ALSA/PulseAudio 设备；
       具体重载随版本变化，见 modules/audio_device/include/audio_device.h */
    std::unique_ptr<TaskQueueFactory> task_queue_factory = CreateDefaultTaskQueueFactory();
    rtc::scoped_refptr<AudioDeviceModule> adm =
        AudioDeviceModule::Create(AudioDeviceModule::kPlatformDefaultAudio,
                                  task_queue_factory.get());

    // ⚠️ 该函数签名随版本变化明显（新版本引入 MediaEngine，旧版本直接传 encoder/decoder factory）
    // 请以你固定版本的 api/create_peerconnection_factory.h 为准
    rtc::scoped_refptr<PeerConnectionFactoryInterface> factory =
        CreatePeerConnectionFactory(network.get(), worker.get(), signaling.get(),
                                    adm, /* media_engine / encoder+decoder factories */);

    PeerConnectionInterface::RTCConfiguration cfg;
    cfg.sdp_semantics = SdpSemantics::kUnifiedPlan;   // 新代码统一用 Unified Plan
    cfg.servers.push_back(PeerConnectionInterface::IceServer{"stun:stun.l.google.com:19302"});

    MyObserver observer;   // 实现 PeerConnectionObserver
    auto pc = factory->CreatePeerConnection(cfg, nullptr, nullptr, &observer);

    // 1) 加数据通道
    DataChannelInit dci; dci.ordered = true;
    auto dc = pc->CreateDataChannel("ctrl", &dci);
    dc->RegisterObserver(&my_dc_observer);

    // 2) 加视频轨（媒体源来自 V4L2，见 6.5）
    //    pc->AddTrack(VideoTrack::Create("video", video_source), {"stream1"});

    // 3) 生成 offer → SetLocalDescription → 你通过信令发出去
    pc->CreateOffer(&my_create_observer,
                    PeerConnectionInterface::RTCOfferAnswerOptions());

    // 4) 收到远端 SDP：
    //    pc->SetRemoteDescription(std::move(answer_or_offer), &my_set_desc_observer);
    // 5) 收到远端候选：
    //    pc->AddIceCandidate(&candidate);
}
```

Observer 需要实现（或按需实现）：

```cpp
class MyObserver : public PeerConnectionObserver {
    void OnIceCandidate(const IceCandidateInterface *c) override { /* 信令发送 */ }
    void OnConnectionChange(PeerConnectionInterface::PeerConnectionState s) override {}
    void OnDataChannel(rtc::scoped_refptr<DataChannelInterface> dc) override {}
    void OnTrack(rtc::scoped_refptr<RtpTransceiverInterface> t) override {}
    void OnIceConnectionChange(PeerConnectionInterface::IceConnectionState s) override {}
};
```

### 6.5 音频：ADM 既负责采集也负责播放（AEC 的关键）

- 想用 WebRTC 的 **AEC3**，最省事的路径是**让 ADM 直接打开 ALSA/PulseAudio 设备**：
  ADM 内部会把"播放出去的远端音频"作为 render 参考送给 APM，这是 AEC 能工作的前提。
  自己用 ALSA 采集、自己播放，就必须手动把播放数据喂给 `AudioProcessing::ProcessReverseStream()`。
- 独立在 Linux 上用 WebRTC 的音频处理，还有一个更轻的选择：**webrtc-audio-processing**
  （PulseAudio/PipeWire 也用它；Debian `libwebrtc-audio-processing-dev` 提供稳定的 C++ API：
  `AudioProcessing` + `EchoCancellation` + `NoiseSuppression` + `GainControl`）。
- 若用 APM 但自己采集：48 kHz、10 ms 一帧（480 sample）、单声道；`ProcessStream()` 原位处理。

### 6.6 视频：采集与编码

**方案 1：用 libwebrtc 自带的 V4L2 采集**（`modules/video_capture`）：

```cpp
VideoCaptureModule::DeviceInfo *info = VideoCaptureModule::DeviceInfo::Create();
int n = info->NumberOfDevices();
// info->GetDeviceName(i, name, sizeof(name), id, sizeof(id)) → "/dev/video0"
rtc::scoped_refptr<VideoCaptureModule> cap = VideoCaptureModule::Create(id);
cap->RegisterCaptureDataCallback(&my_capture_observer);  // 收到 VideoFrame
cap->StartCapture(VideoCaptureCapability{w, h, fps, VideoType::kI420});
```
（`VideoCaptureModule` 在新版本被标为 legacy，但仍在维护。）

**方案 2：自己 V4L2 采集，构造 `webrtc::VideoFrame` 注入自定义 `VideoTrackSource`**。
好处是能直接接 MIPI 摄像头、硬件 ISP、DMA-BUF 等特殊链路。

**编码器**：
- 默认用内置软件编码器（VP8/VP9/H.264，H.264 需要构建时打开对应开关，且受专利约束）。
- 硬件编码：实现 `VideoEncoderFactory`，把 `CreateVideoEncoder(SdpVideoFormat)` 映射到
  VA-API（Intel）/ NVENC（NVIDIA）/ V4L2 M2M（ARM）编码器。浏览器对 **H.264 Constrained Baseline** 兼容性最好。

### 6.7 集成到 CMake 的注意点

```cmake
# libwebrtc 的头文件在 src/ 下
target_include_directories(myapp PRIVATE ${WEBRTC_SRC})
target_link_libraries(myapp PRIVATE
    ${WEBRTC_OUT}/obj/libwebrtc.a
    # 系统依赖（不同版本略有差异，链接失败时按 undefined symbol 补齐）
    pthread dl rt X11 Xext Xdamage Xfixes Xrender Xtst
    glib-2.0 gobject-2.0 gio-2.0 gtk-3 gdk-3
    alsa
    ${WEBRTC_OUT}/obj/third_party/abseil-cpp/absl/... # 新版 libwebrtc 依赖 absl
)
```

常见坑：
- **RTTI/异常/STL ABI**：libwebrtc 默认 `-fno-exceptions -fno-rtti`（本指南打开了 RTTI，因为很多封装需要）。
  你的程序如果开了异常/RTTI，确保编译选项一致，否则类型信息/符号会对不上。
- **absl / 内置 libc++**：新版 libwebrtc 依赖 absl；若 `use_custom_libcxx=false` 用的是系统 libstdc++，
  你的程序和库必须用同一个标准库和同一份 `_GLIBCXX_USE_CXX11_ABI`。
- **调试符号/体积**：`symbol_level=1`、`is_debug=false`、strip 后依然几十 MB 属正常。
- **许可证**：WebRTC 本身 BSD-3-Clause；但 H.264/H.265 的**专利许可**要单独评估（Via LA / Access Advance），
  VP8/VP9/AV1 由 AOMedia 提供相对宽松的专利政策。

---

## 7. Linux 音视频采集与编码（自备管线时必读）

### 7.1 V4L2 采集最小流程

```c
int fd = open("/dev/video0", O_RDWR | O_NONBLOCK);
struct v4l2_format fmt = {0};
fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
fmt.fmt.pix.width = 1280;
fmt.fmt.pix.height = 720;
fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;   /* 或 MJPEG / NV12 */
fmt.fmt.pix.field = V4L2_FIELD_NONE;
ioctl(fd, VIDIOC_S_FMT, &fmt);
/* 帧率：VIDIOC_S_PARM（v4l2_streamparm）设置，略 */

struct v4l2_requestbuffers req = {0};
req.count = 4; req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; req.memory = V4L2_MEMORY_MMAP;
ioctl(fd, VIDIOC_REQBUFS, &req);

for (i = 0; i < req.count; i++) {              /* mmap + QBUF */
    struct v4l2_buffer buf = {0};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE; buf.memory = V4L2_MEMORY_MMAP; buf.index = i;
    ioctl(fd, VIDIOC_QUERYBUF, &buf);
    void *p = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, buf.m.offset);
    ioctl(fd, VIDIOC_QBUF, &buf);
}
enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
ioctl(fd, VIDIOC_STREAMON, &type);

/* 循环：poll() → VIDIOC_DQBUF → 取 v4l2_buffer.timestamp（默认 CLOCK_MONOTONIC）
         → 转 I420 或直接喂硬件编码器 → VIDIOC_QBUF 归还 */
```

用 **libyuv** 做 `YUYV/NV12/MJPEG → I420` 转换（比手写 SIMD 快且稳）；MJPEG 需要 libjpeg-turbo 解码。

### 7.2 音频采集

- **ALSA**：`snd_pcm_open("default")` → `SND_PCM_ACCESS_RW_INTERLEAVED` → 48 kHz / S16_LE / 1~2 ch → 每次读 10 ms（480 样本）。
  `snd_pcm_readi` 阻塞读，或用 `snd_pcm_wait` + nonblock。
- **PulseAudio**：`pa_simple_read()` 简单但会阻塞；生产建议用异步 API 或直接走 PipeWire。
- **PipeWire**：现代桌面默认；可以用 `pw-cat`/GStreamer `pipewiresrc` 避开直接写 PipeWire API。
- **AEC 的参考信号**：如果你自己采集、自己播放，务必把播放缓冲交给 AEC 作为 render 参考（见 6.5 / 5.4），否则回声消不掉。

### 7.3 编码器选型

| 编码 | 库/元素 | 用途 | 备注 |
|---|---|---|---|
| H.264 | x264（GPL）、OpenH264（BSD + 专利池） | 兼容性最好 | 用 Constrained Baseline 3.1，`repeat-headers=1` |
| VP8 | libvpx | 浏览器互操作好 | WebRTC 传统默认，无专利费 |
| VP9 | libvpx | 更高压缩 | 编码慢，低延迟场景要调 `deadline=realtime` |
| AV1 | libaom / SVT-AV1 | 最新，压缩最好 | 编码开销大，浏览器已支持 |
| Opus | libopus | 音频必选 | 48 kHz，10/20 ms 帧 |
| 硬件 | VA-API / NVENC / V4L2 M2M | 省 CPU | 注意 profile/level 与浏览器兼容性 |

### 7.4 屏幕共享（Linux 桌面）

- Wayland：通过 **xdg-desktop-portal** 的 ScreenCast 接口拿 PipeWire 流（`pipewiresrc` + portal 授权对话框）。
- X11：`ximagesrc`（GStreamer）或 XShm 截屏。
- 只有 PipeWire 方式在 Wayland 下是正规做法；直接抓 X11 在纯 Wayland 会话下不可用。

### 7.5 时间戳与音画同步

- 视频 RTP 时间戳时钟是 **90 kHz**；音频 Opus 通常 48 kHz。
- 采集时间戳用 `CLOCK_MONOTONIC`，不要用 `gettimeofday`（会被 NTP 调整跳变）。
- 送达对端后靠 **RTCP SR**（Sender Report）做 NTP ↔ RTP 映射，libdatachannel 的
  `rtcChainRtcpSrReporter` / `rtcGetTrackRtcpSyncTimestamps` 就是干这个的。
- 音画不同步的典型原因：两路用了不同起始时间戳、音频重采样没做、编码器 B 帧（WebRTC 场景请关闭 B 帧）。

---

## 8. 网络与部署：STUN / TURN / 防火墙

### 8.1 先理解 ICE

- **host 候选**：本机网卡地址，同一局域网能通。
- **srflx 候选**：通过 STUN 得到的公网映射地址，NAT 是 Cone 型时能通。
- **relay 候选**：通过 TURN 服务器中继，**任何 NAT 都能通**，但消耗服务器带宽。

P2P 成功率在没有 TURN 时大概 70%~85%；**生产必须有 TURN**（对称 NAT、企业防火墙、4G/5G 网络都需要）。

### 8.2 客户端配置

libdatachannel：

```c
const char *ice[] = { "stun:stun.l.google.com:19302",
                      "turn:webrtc:secret@turn.example.com:3478?transport=udp" };
cfg.iceServers = ice; cfg.iceServersCount = 2;

/* 验证 TURN 时强制只使用 relay 候选；日常使用保持 All（允许直连，TURN 兜底） */
cfg.iceTransportPolicy = RTC_TRANSPORT_POLICY_RELAY;
```

GStreamer：`webrtcbin stun-server=stun://stun.example.com:3478 turn-server=turn://user:pass@turn.example.com:3478`

浏览器端对应 `new RTCPeerConnection({ iceServers: [...], iceTransportPolicy: 'relay' })`。
本仓库示例已把这段配置集中到 `examples/libdatachannel-c/ice_config.c` 与
`examples/libdatachannel-c/web/ice.js`，可用 `--force-relay` / `?relay=1` 强制中继。

> Firefox 154+ 默认会忽略 loopback 地址上的 STUN/TURN 服务（`localhost`/`127.0.0.1`，
> 见 [Mozilla Bug 1973521](https://bugzilla.mozilla.org/show_bug.cgi?id=1973521)）。
> 本地开发时浏览器页面应使用本机 LAN IP 作为 TURN 地址，不能把 TURN 配到 `localhost`；
> 否则 `relay` 模式下没有候选，ICE 会报 701。

### 8.3 coturn 最小配置（`/etc/turnserver.conf`）

```ini
listening-port=3478
tls-listening-port=5349
fingerprint
lt-cred-mech
user=webrtc:secret
realm=turn.example.com
external-ip=203.0.113.10
min-port=49152
max-port=65535
no-multicast-peers
# TLS 证书（可选，用于 443 端口兜底）
# cert=/etc/letsencrypt/live/turn.example.com/fullchain.pem
# pkey=/etc/letsencrypt/live/turn.example.com/privkey.pem
```

```bash
sudo systemctl restart coturn
# 验证：用 trickle 客户端 / webrtc 测试页 https://webrtc.github.io/samples/
```

本仓库的 `examples/libdatachannel-c/turn/start-turnserver.sh` 是可直接运行的版本，会生成
监听端口、`relay-ip`（本机网卡地址）、relay 端口段和演示账号，并在前台启动 coturn；完整说明见
`examples/libdatachannel-c/turn/README.md`。

防火墙：放行 **UDP 3478**、**TCP 3478**、**UDP 49152-65535**（relay 端口段，按实际配置调整），以及需要的 5349/TCP（TLS）。
注意云厂商安全组默认是全开的还是只开了部分端口。

### 8.4 企业网 / 严格网络

- 只允许 443 时：**TURN over TLS（turns:443）** 是唯一可靠方案。
- TCP 候选（libdatachannel `enableIceTcp`）可以作为补充，但延迟高。
- 注意：libdatachannel 使用 libjuice 后端时只支持 **TURN over UDP**，不支持 TURN TCP/TLS；
  原生端若必须走 `turns:443`，需要改用 libnice 后端或其他客户端。
- 部署 TURN 时要考虑：**带宽 = 每路视频码率 × 转发人数 × 2**，阿里云/腾讯云 EIP 带宽按量计费，注意成本。

### 8.5 mDNS 候选

Chrome 会用 mDNS（`xxx.local`）隐藏本机 IP。原生端如果也发 mDNS 候选，需要解析 `.local`（libdatachannel 支持 mDNS）；
如果局域网内两端在同一网段却连不上，先检查是不是 mDNS 解析问题（用 `avahi-resolve -n` 验证）。

### 8.6 信令与 TURN 凭证安全

- 信令走 **wss + token 鉴权**，不要裸 ws 暴露在公网。
- TURN 不要给静态密码：用 **TURN REST API（时间戳 + HMAC）** 由信令服务器下发临时凭证。
- 限制 `realm`、禁用 multicast、按用户限速（`user-quota`）。

---

## 9. 调试与排障

### 9.1 看"连接状态"而不是猜

- 浏览器：`chrome://webrtc-internals`（Chrome/Edge）、`about:webrtc`（Firefox）——看 ICE 候选对、DTLS 状态、
  `inbound-rtp` 的 `framesDecoded`、`jitterBufferDelay`、`packetsLost`、`nackCount`。
- libdatachannel：`rtcInitLogger(RTC_LOG_DEBUG/VERBOSE, cb)`，打印 ICE/DTLS/SRTP 细节。
- GStreamer：`GST_DEBUG=webrtc*:6,nice:6`；`GST_DEBUG_DUMP_DOT_DIR=/tmp` 生成 pipeline 图。
- 抓包：`sudo tcpdump -i any -n udp -w cap.pcap`，Wireshark 里看 STUN/DTLS 握手；SRTP 默认加密无法直接看媒体，先看 RTCP 统计。

### 9.2 症状 → 原因对照表

| 症状 | 优先排查 |
|---|---|
| 一直 `connecting` / `checking` | 候选没交换完；TURN 不通；防火墙拦 UDP；`ice-ufrag/pwd` 被改写 |
| `connected` 但黑屏 | SDP 与 RTP 不匹配（payload、编码名、clock rate）；H.264 profile 不支持；首帧不是 IDR |
| 有画面没声音 | 音频 m-line 方向错（recvonly/sendonly）；Opus 48k；RTP 时间戳没动 |
| 花屏/马赛克 | 没开 NACK/RTX；丢包严重；SPS/PPS 缺失 |
| 声音断续/爆音 | 采集缓冲过大、重采样缺失、音频线程被阻塞 |
| 数据通道大文件慢 | 没做流控（`bufferedAmount`）；未分片；SCTP 窗口小 |
| 一段时间后断 | 心跳缺失；NAT 映射超时（TURN 默认 600s 需要 refresh） |
| 只有局域网能用 | 没配 TURN |
| 同一台机器能通，跨网不通 | TURN 端口/带宽；对称 NAT；mDNS |

### 9.3 快速自检清单

1. 双方 SDP 是否同样交换？`a=ice-ufrag`、`a=fingerprint` 是否原样？
2. 是否至少有一条 srflx/relay 候选？只有 host 候选 = 没连 STUN。
3. `chrome://webrtc-internals` 里 `iceConnectionState` 到哪一步？
4. 抓包看 STUN Binding 请求有没有响应；TURN Allocate 是否 401/438。
5. 媒体：`packetsReceived` 在涨但 `framesDecoded` 不涨 → 解码/打包问题，不是网络问题。

---

## 10. 生产化 checklist

**架构**
- [ ] 版本固定：libwebrtc commit / libdatachannel tag / GStreamer 版本记录在案，CI 可重现构建。
- [ ] 隔离：WebRTC 放独立线程或独立进程，崩溃可自愈（看门狗 + 自动重连）。
- [ ] 信令协议版本化，向后兼容。

**资源**
- [ ] 每路连接的内存/CPU 基线测试（libdatachannel 一路约几 MB；libwebrtc 一路几十 MB）。
- [ ] 编码器实例复用，避免每路一个 x264 实例。
- [ ] 限制并发连接数、单连接码率上限。

**可靠性**
- [ ] 断线重连（指数退避 + 信令会话恢复）。
- [ ] ICE restart（网络切换时 `restartIce` / 重新 offer）。
- [ ] TURN 备用列表（多个 relay，按地区/运营商）。

**可观测性**
- [ ] 采集：RTT、丢包率、jitter、发送/接收码率、`framesDecoded`、重传数、relay 比例。
- [ ] 日志带 session id，能与信令日志关联。

**安全与合规**
- [ ] 信令 wss + token；TURN 临时凭证；SDP 输入校验（拒绝异常 m-line、超大 SDP）。
- [ ] 开源许可证合规：MPL-2.0（libdatachannel）修改文件需公开；LGPL（GStreamer）动态链接；BSD（libwebrtc/KVS）。
- [ ] 编解码专利评估（H.264/H.265 需授权；VP8/VP9/AV1 由 AOMedia 提供免费专利许可）。

**测试**
- [ ] 与 Chrome/Firefox/Safari 的互通矩阵；与移动端 SDK 互通。
- [ ] 弱网测试：`tc netem` 模拟 5% 丢包、200ms RTT、限速。
- [ ] 72 小时长稳测试（内存泄漏、句柄泄漏）。

---

## 11. 参考资料

- WebRTC 官方文档：<https://webrtc.googlesource.com/src/+/main/docs/>
- libdatachannel 仓库（README / DOC.md / BUILDING.md / examples）：<https://github.com/paullouisageneau/libdatachannel>
- libdatachannel C API 头文件：`include/rtc/rtc.h`
- GStreamer webrtcbin 文档：<https://gstreamer.freedesktop.org/documentation/webrtc/index.html>
- GStreamer 官方 sendrecv 示例：<https://gitlab.freedesktop.org/gstreamer/gst-examples/-/tree/master/webrtc>
- gst-plugins-rs（webrtcsink / whipclientsink）：<https://gitlab.freedesktop.org/gstreamer/gst-plugins-rs>
- WHIP/WHEP：<https://datatracker.ietf.org/doc/draft-ietf-wish-whip/>
- coturn：<https://github.com/coturn/coturn>
- webrtc-audio-processing（APM 独立包）：<https://gitlab.freedesktop.org/pulseaudio/webrtc-audio-processing>
- MediaMTX（WHIP/WHEP 服务器）：<https://github.com/bluenviron/mediamtx>
- Amazon Kinesis Video Streams WebRTC C SDK：<https://github.com/awslabs/amazon-kinesis-video-streams-webrtc-sdk-c>
- 测试工具：<https://webrtc.github.io/samples/>、`chrome://webrtc-internals`
