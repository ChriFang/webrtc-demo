# 示例：libdatachannel C API —— 数据通道 + 音视频两条链路

本目录包含两个原生端示例，演示 Linux C/C++ 应用集成 WebRTC 的两种典型用法：

| 示例 | 源码 / 页面 | 内容 | 协商方向 |
|---|---|---|---|
| 数据通道 | `pc_server.c` + `web/index.html` | 内置 WebSocket 信令 + PeerConnection；浏览器建 DataChannel，双方互发消息 | 浏览器 offer，原生 answer |
| 音视频 | `pc_media.c` + `web/media.html` | **V4L2 采集视频 → 转 I420 → libvpx 编 VP8**；**ALSA 采集音频 → libopus 编 Opus**；经 libdatachannel 打包/加密发送，浏览器 `<video>` 播放 | 原生 offer（它持有媒体），浏览器 answer |

```
                          ┌───────────────────────── pc_media.c ─────────────────────────┐
 /dev/video0 ─V4L2→ NV12/YUYV ─I420→ libvpx(VP8) ─┐                                     │
                                                  ├─ rtcSendMessage(track, frame)       │
 default(ALSA) ─PCM→ libopus(Opus) ───────────────┘        ↓                            │
                                              RTP 打包 / SRTP / DTLS / ICE               │
                                                           ↓                            │
                                                     浏览器 <video>                      │
                          └─────────────────────────────────────────────────────────────┘
```

两个示例共用同一套信令 JSON（本质是 SDP + trickle ICE）：

```json
{"type":"offer",    "sdp":"v=0\r\n..."}
{"type":"answer",   "sdp":"v=0\r\n..."}
{"type":"candidate","candidate":"candidate:1 1 UDP 2122260223 192.168.1.10 54400 typ host","mid":"video"}
```

## 依赖

| 依赖 | 安装方式 |
|---|---|
| libdatachannel ≥ 0.22 | **Debian/Ubuntu 官方源没有**，源码编译（见下）或 vcpkg/conan |
| json-c | `sudo apt install libjson-c-dev` |
| 音视频示例额外依赖 | `sudo apt install libvpx-dev libopus-dev libasound2-dev` |
| TURN 中继服务（可选） | `sudo apt install coturn`；本目录的 `turn/start-turnserver.sh` 负责启动 |
| CMake ≥ 3.16 + 编译器 | `sudo apt install cmake build-essential` |

源码编译 libdatachannel：

```bash
git clone --recurse-submodules https://github.com/paullouisageneau/libdatachannel.git
cmake -S libdatachannel -B libdatachannel/build \
      -DCMAKE_BUILD_TYPE=Release -DUSE_GNUTLS=0 -DUSE_NICE=0
cmake --build libdatachannel/build -j"$(nproc)"
sudo cmake --install libdatachannel/build
sudo ldconfig
```

## 编译

```bash
cd examples/libdatachannel-c
cmake -S . -B build
cmake --build build -j
```

只想要数据通道示例（没装 vpx/opus/alsa 时）：

```bash
cmake -S . -B build -DBUILD_MEDIA_DEMO=OFF
cmake --build build -j
```

## 运行 1：数据通道（pc_server）

```bash
./build/pc_server                       # 监听 ws://0.0.0.0:8000
cd web && python3 -m http.server 8100   # 另开终端
# 浏览器打开 http://<Linux 机器IP>:8100/index.html
```

预期：浏览器日志出现 `DataChannel 已打开`，原生端打印 `[dc N] recv: hello from browser`。

## 运行 2：音视频（pc_media）

```bash
# 默认 640x480@30、/dev/video0、ALSA default、信令端口 8000
./build/pc_media

# 720p / 指定设备 / 只发一路
./build/pc_media --width 1280 --height 720 --fps 30 --video /dev/video0 --audio default
./build/pc_media --no-video        # 只有声音
./build/pc_media --no-audio        # 只有画面
```

另开终端起网页服务：

```bash
cd web && python3 -m http.server 8100
# 浏览器打开 http://<Linux 机器IP>:8100/media.html，点“连接并播放”
```

预期原生端日志：

```
[ice] ICE: STUN=stun:stun.l.google.com:19302, TURN=turn:webrtc@127.0.0.1:3478?transport=udp, policy=all
[probe] ...
[video] /dev/video0: 640x480 NV12
[video] VP8 编码: 640x480 @30fps, 921 kbps
[pc] video track = 1 (VP8, pt=96, ssrc=0x11223344)
[pc] audio track = 2 (Opus, pt=111, ssrc=0x55667788)
[ws 7] new client
  -> sent offer (...)
  <- recv answer (...)
  [pc 1] ice = connected
  [pc 1] state = connected
[audio] Opus 编码: 48 kHz 单声道 20 ms/帧 (32 kbps)
[video] 发送第 1 帧, ... bytes (keyframe)
```

浏览器页面：`连接状态: connected`，视频自动播放（点击按钮是为了绕过浏览器的音频自动播放限制）。

## 运行 3：TURN 中继（跨网 / 验证中继路径）

两个示例默认已经把 **STUN + 本地 TURN** 放进 `iceServers`，所以只要 TURN 服务在运行，
不需要改代码。跨网、对称 NAT 或需要确认媒体不直连时，用 `--force-relay` / `?relay=1`
强制只走 TURN。

```bash
# 终端 1：启动 coturn（首次需要 sudo apt install coturn）
./turn/start-turnserver.sh

# 终端 2：原生端强制 relay
./build/pc_server --force-relay
./build/pc_media --force-relay

# 浏览器（数据通道 / 音视频示例）
# http://<本机IP>:8100/index.html?relay=1
# http://<本机IP>:8100/media.html?relay=1
```

如果安装 coturn 后系统服务 `coturn.service` 已经自动启动，会占用 3478 端口。启动本项目脚本前先执行
`sudo systemctl disable --now coturn`；脚本现在也会检测端口冲突并给出提示。

默认账号是 `webrtc / webrtc-turn-demo`，端口 3478，relay 端口 49160-49200/udp。
原生端默认连接 `turn:127.0.0.1:3478`；TURN 在别的机器时加 `--turn-host <IP>`。
浏览器默认用页面所在 host 作为 TURN 地址，可用 `?turnHost=...` 覆盖。

> Firefox 154+ 默认忽略 loopback 地址上的 STUN/TURN。页面若是用 `http://localhost:8100/`
> 打开的，`?relay=1` 会因为没有 relay 候选而失败（`ICE candidate error: 701`）；请改用
> `http://<本机LAN IP>:8100/media.html?relay=1`，或加 `&turnHost=<本机LAN IP>`。

强制 relay 后浏览器日志里能看到 `typ relay` 的本地候选；此时连接成功即可确认媒体经过
TURN。更多参数、NAT/防火墙配置和验证命令见
[`turn/README.md`](turn/README.md)。

原生端现在也会打印候选类型和连接后的选中候选对，例如：

```text
  -> local candidate [relay]
  <- remote candidate [relay]: candidate:... typ relay ...
  [pc 3] selected ICE candidate pair: local=relay remote=prflx
    local  : a=candidate:... typ relay ...
    remote : a=candidate:... typ prflx ...
```

`remote=prflx` 表示 ICE 发现的对端反射候选；判断中继看 `local candidate [relay]`、
`remote candidate [relay]` 或 selected pair 字符串里的 `typ relay`，不要只看 `prflx`。
双方都用 `--force-relay` / `?relay=1` 时，通常能看到 `relay/relay`。

## 实现要点（对照代码看）

| 环节 | 代码位置 | 说明 |
|---|---|---|
| 采集格式协商 | `v4l2_set_format()` | 依次尝试 NV12 → YUYV → YUV420；帧率用 `VIDIOC_S_PARM` |
| 像素转换 | `convert_nv12_to_i420()` / `convert_yuyv_to_i420()` | 纯 C，不依赖 libyuv/FFmpeg |
| 视频编码 | `vpx_encoder_init()` | 实时模式、单 partition、~0.1 bit/pixel、2 秒一个自动关键帧 |
| 关键帧请求 | `on_pli()` | 浏览器发 PLI 时置标志，下一帧带 `VPX_EFLAG_FORCE_KF` |
| RTP 打包 | `rtcSetVP8Packetizer()` | 库负责 VP8 payload 描述符与分片 |
| 时间戳 | `rtcSetTrackRtpTimestamp()` | 视频 90 kHz 用采集时刻；音频 48 kHz 严格按采样数递增 |
| A/V 同步 | `rtcChainRtcpSrReporter()` | 让浏览器能通过 RTCP SR 对齐音视频 |
| 丢包重传 | `rtcChainRtcpNackResponder()` | 缓存已发 RTP，响应 NACK |
| 音频编码 | `audio_capture_thread()` | 48 kHz 单声道 20 ms/帧，32 kbps，开 FEC |
| ICE / TURN | `ice_config.c` / `web/ice.js` | 两端统一生成 ICE 配置，支持 TURN 与强制 relay |

## 排障

| 现象 | 检查 |
|---|---|
| 浏览器 `WebSocket connection failed` | `pc_media` 是否在跑；8000 端口是否被防火墙拦；页面是 https 时不能连 ws:// |
| 一直 `checking` | 两台机器是否互通；UDP 是否被过滤；需要用 TURN 时先运行 `./turn/start-turnserver.sh`，再试 `--force-relay` / `?relay=1` |
| 有画面没声音 | `--no-audio` 是否误传；ALSA 设备名；容器里是否有 `/dev/snd`；浏览器是否静音 |
| 黑屏但 `connected` | 首次关键帧是否发出（日志 `(keyframe)`）；`/dev/video0` 是否被别的进程占用；编码器是否初始化失败 |
| 画面卡顿/花屏 | 网络丢包；码率过高（`--width/--height` 调小）；虚拟机 USB 摄像头带宽不足 |
| `VIDIOC_REQBUFS 失败` | 摄像头被占用（`fuser -v /dev/video0`）；权限（`video` 组） |
| `snd_pcm_set_params 失败` | 设备不支持 48 kHz 单声道；用 `arecord -l` 查设备名，或加 `--audio plughw:0,0` |
| 只有声音/画面任一路 | 对应设备探测失败，日志里有 `[probe]` 提示 |
| 第二个标签页连不上 | demo 是单会话的（`pc_media` 只服务一个浏览器） |

## 局限与下一步

`pc_media.c` 刻意保持最小：

- **没有 AEC（回声消除）**：这是"自备媒体管线"路线的固有成本。要双向通话，建议用
  GStreamer（`webrtcdsp`+`webrtcechoprobe`）或 Google libwebrtc（AEC3）。
- **没有带宽自适应**：固定码率，弱网会卡。生产要做 GCC/TWCC 或至少按丢包降码率。
- **没有接收方向**：只演示推送。接收见指南 4.5（depacketizer + `rtcSetFrameCallback` + 解码器）。
- **编码器可替换**：换成 H.264 时把 libvpx 换成 OpenH264/x264，packetizer 换 `rtcSetH264Packetizer()`，
  注意 SPS/PPS 与 profile-level-id（指南 4.4）。

> 注意：两个示例的 C 代码按 libdatachannel 官方 `rtc/rtc.h` 与 `DOC.md` 的 API 编写，
> 当前开发环境为 Windows，未在 Linux 上实际编译。如有编译问题，请以你安装版本的
> `include/rtc/rtc.h` 为准；官方 `examples/` 目录里也有完整的 client/streamer 参考实现。
