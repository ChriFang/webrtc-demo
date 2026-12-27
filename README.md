# WebRTC × Linux C/C++ 集成

回答一个问题：**在自己写的 Linux C/C++ 应用里，如何集成 WebRTC？**
（与浏览器或其他终端做实时音视频 / 低延迟数据通道）

## 先看结论

| 你的场景 | 推荐路线 | 成本 |
|---|---|---|
| 只要数据通道（控制、遥测、文件） | **libdatachannel**（C API） | ⭐ 半天 |
| 已有 GStreamer 管线 | **GStreamer webrtcbin** | ⭐⭐ 1~3 天 |
| 要浏览器级音视频体验（AEC、带宽自适应） | **Google libwebrtc**（C++） | ⭐⭐⭐⭐ 1~2 周 |
| 多方 / 录制 / 转推 | **MediaMTX / SRS / Janus** + WHIP/WHEP，别写 P2P | ⭐⭐ 依赖选型 |

## 交付物

| 路径 | 内容 |
|---|---|
| [`docs/webrtc-linux-cpp-integration.md`](docs/webrtc-linux-cpp-integration.md) | **主指南**：选型、三条路线（含代码）、信令设计、V4L2/ALSA 采集、编码器、STUN/TURN 部署、排障、生产 checklist |
| [`examples/libdatachannel-c/`](examples/libdatachannel-c/) | 可运行的最小示例（两套）：① 数据通道；② 音视频（V4L2 + ALSA 采集，VP8 + Opus 编码，libdatachannel 传输） |
| [`examples/libdatachannel-c/pc_server.c`](examples/libdatachannel-c/pc_server.c) | 用 libdatachannel C API 写的完整流程（PeerConnection 回调 / trickle ICE / DataChannel / 清理） |
| [`examples/libdatachannel-c/pc_media.c`](examples/libdatachannel-c/pc_media.c) | 音视频链路：V4L2→I420→libvpx(VP8) 与 ALSA→libopus(Opus)，经 SRTP/ICE 推给浏览器 |
| [`examples/libdatachannel-c/web/index.html`](examples/libdatachannel-c/web/index.html) | 浏览器端（offerer）测试页 |
| [`examples/libdatachannel-c/ice_config.c`](examples/libdatachannel-c/ice_config.c) | 原生端 STUN/TURN 配置：环境变量、命令行参数、TURN URL 生成 |
| [`examples/libdatachannel-c/turn/`](examples/libdatachannel-c/turn/) | 本地 coturn TURN/STUN 中继服务：启动脚本、配置与验证说明 |

## 五分钟跑通（需要一台 Linux 机器）

```bash
# 1) 依赖（Debian/Ubuntu 官方源没有 libdatachannel，需要先源码编译一次）
sudo apt install libjson-c-dev cmake build-essential
git clone --recurse-submodules https://github.com/paullouisageneau/libdatachannel.git
cmake -S libdatachannel -B libdatachannel/build -DCMAKE_BUILD_TYPE=Release -DUSE_GNUTLS=0 -DUSE_NICE=0
cmake --build libdatachannel/build -j"$(nproc)"
sudo cmake --install libdatachannel/build && sudo ldconfig

# 2) 编译示例
cd examples/libdatachannel-c
cmake -S . -B build && cmake --build build -j

# 3) 起原生端（信令 + PeerConnection）
./build/pc_server                       # ws://0.0.0.0:8000

# 4) 另开终端起网页
cd web && python3 -m http.server 8100

# 5) 浏览器打开 http://<Linux 机器IP>:8100/index.html
```

> 也可以用 vcpkg / conan 装 libdatachannel，见示例目录 README。
>
> 示例默认已带上本机 TURN 配置。需要中继（跨网 / 对称 NAT / 验证 relay）时，先安装并启动
> `sudo apt install coturn`，然后在 `examples/libdatachannel-c/` 下运行
> `./turn/start-turnserver.sh`（若系统 `coturn.service` 已自动运行，先
> `sudo systemctl disable --now coturn` 避免 3478 端口冲突），再用 `--force-relay` 或页面参数
> `?relay=1` 强制走中继。详见 [`turn/README.md`](examples/libdatachannel-c/turn/README.md)。
>
> Firefox 154+ 会忽略 `localhost`/`127.0.0.1` 上的 TURN：浏览器请用
> `http://<本机LAN IP>:8100/media.html?relay=1` 打开，或加 `&turnHost=<本机LAN IP>`。

音视频版本（需要摄像头/麦克风，额外依赖 `libvpx-dev libopus-dev libasound2-dev`）：

```bash
./build/pc_media --width 1280 --height 720     # V4L2+ALSA 采集，VP8/Opus 编码
# 浏览器打开 http://<Linux 机器IP>:8100/media.html，点“连接并播放”
```

## 核心要点（详见主指南）

1. **信令要自己写**：WebSocket 交换 SDP + ICE candidate；trickle ICE 能让建连快一个数量级。
2. **libdatachannel 不编码**：它给你 ICE/DTLS/SRTP/SCTP + RTP 打包/解包；编码器、解码器、AEC、抖动缓冲自己接
   （`pc_media.c` 演示了 V4L2+libvpx 和 ALSA+libopus 的自建管线）。
3. **libwebrtc 没有稳定 ABI**：固定 commit，包一层稳定 C 接口或放独立进程。
4. **生产必须有 TURN**：没有 relay，对称 NAT / 企业网 / 4G 场景连不上。本项目的
   `examples/libdatachannel-c/turn/` 提供了可直接启动的 coturn 配置。
5. **先用 WHIP 试水**：如果目标只是"Linux 推流给浏览器看"，GStreamer `whipclientsink` → MediaMTX 是最短路径，不需要自建信令。

## 备注

- 文档中的代码按各库官方 API 编写；当前开发环境是 Windows，未在 Linux 上实际编译。
  编译问题请以你安装版本的 `rtc/rtc.h`（libdatachannel）、GStreamer 文档为准。
- 示例目录 README 里列出了常见编译/运行错误的排查方法。
