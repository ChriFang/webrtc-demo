# 本地 TURN 中继服务（coturn）

本目录给示例提供 STUN/TURN 服务。TURN 协议栈直接用成熟的 **coturn**，不自己实现
RFC 5766/8656——中继服务需要处理分配、权限、ChannelData、UDP/TCP/TLS、长期凭证等，
复用 coturn 更可靠。

默认拓扑：

```text
浏览器 ──ICE/DTLS/SRTP──┐
                        ├── TURN relay(UDP) ── coturn :3478 ── 中继的媒体/UDP
pc_media / pc_server ───┘
```

## 1. 安装并启动

```bash
sudo apt install coturn

cd examples/libdatachannel-c
./turn/start-turnserver.sh       # 前台运行，Ctrl-C 停止
```

脚本会探测本机非回环 IPv4，生成 `turn/.runtime/turnserver.conf`，然后启动 coturn。
默认值：

| 项 | 默认值 |
|---|---|
| 监听端口 | `3478`（UDP/TCP） |
| 用户名 / 密码 | `webrtc` / `webrtc-turn-demo` |
| realm | `webrtc.local` |
| relay 端口 | `49160-49200/udp` |
| TURN_IP | 自动探测到的本机 IPv4 |

> 这些是**演示用静态凭证**，不要直接暴露到公网。生产环境的临时凭证/鉴权方式见第 5 节。

如果需要持久化或覆盖默认值，复制 `turn.env.example` 为 `turn.env` 并修改；也可以直接传
环境变量（优先级高于 `turn.env`）：

```bash
TURN_PORT=3480 TURN_PASSWORD='change-me' ./turn/start-turnserver.sh

# 云主机/NAT 场景：本机私网 IP + 公网映射 IP（同时要做端口映射）
TURN_IP=10.0.0.10 TURN_EXTERNAL_IP=203.0.113.10 ./turn/start-turnserver.sh
```

Ubuntu/Debian 安装 coturn 后，系统自带的 `coturn.service` 可能已经被启用（`systemctl is-enabled coturn`）。
它会占用 3478，而本项目脚本会再启动一个 coturn，两者不能同时运行。启动脚本前先停用系统服务：

```bash
sudo systemctl disable --now coturn
```

如果看到类似下面的错误，就是这个原因：

```text
Trying to bind TLS/TCP listener socket to addr 127.0.0.1:3478, again...
Cannot bind local socket to addr: Address already in use
```

脚本现在会提前检测端口并给出提示。确认端口是否仍被占用：

```bash
sudo ss -lntup | grep ':3478'
```

如果不想用项目脚本，而是想复用系统服务：把 `turn.env` 对应的配置（账号、端口、
`relay-ip`、relay 端口段等）写入 `/etc/turnserver.conf`，然后
`sudo systemctl enable --now coturn`，此时不要再运行 `start-turnserver.sh`。

需要后台运行时：

```bash
mkdir -p turn/.runtime
nohup ./turn/start-turnserver.sh > turn/.runtime/turnserver.log 2>&1 &
tail -f turn/.runtime/turnserver.log
```

长期部署建议使用 systemd（可参考发行版自带的 coturn unit）管理，而不是长期依赖 `nohup`。

## 2. 客户端配置

本项目两端默认已经带上本地 TURN：

- 原生端（`pc_media` / `pc_server`）：默认连接 `turn:127.0.0.1:3478`；
- 浏览器：默认连接 `turn:<页面 host>:3478`；用 `localhost` 打开页面时见下面的 Firefox 说明。

所以 coturn 和原生端在同一台机器时，直接启动即可。TURN 在另一台机器时：

```bash
./build/pc_media --turn-host 192.168.42.128 --turn-user webrtc --turn-password webrtc-turn-demo
./build/pc_server --turn-host 192.168.42.128
```

可用选项：

```text
--stun URL            STUN 服务器
--turn-host HOST      TURN 服务器地址（默认 127.0.0.1）
--turn-port N         TURN 端口（默认 3478）
--turn-user USER      TURN 用户名
--turn-password P     TURN 密码
--turn / --no-turn    启用/关闭 TURN（默认启用）
--force-relay         只使用 relay 候选
```

对应环境变量：`STUN_URL`、`TURN_HOST`、`TURN_PORT`、`TURN_USER`、
`TURN_PASSWORD`、`TURN_ENABLED`、`FORCE_RELAY`。

浏览器端用查询参数覆盖：

```text
?turn=0                 关闭 TURN
?turnHost=192.168.42.128
?turnPort=3478
?turnUser=webrtc
?turnPassword=webrtc-turn-demo
?stun=stun:stun.l.google.com:19302
?relay=1                强制只使用 relay 候选
```

> **Firefox 注意（很重要）**：Firefox 154+ 默认会忽略 loopback 地址上的 STUN/TURN 服务
> （`localhost`/`127.0.0.1`，见 Mozilla Bug 1973521）。因此如果在虚拟机内用
> `http://localhost:8100/media.html?relay=1` 打开页面，`ice.js` 默认会生成
> `turn:localhost:3478`，浏览器报 `ICE candidate error: 701`，强制 relay 时没有候选，
> 连接必然失败。解决方式：
>
> - 用本机 LAN IP 打开页面：`http://<本机LAN IP>:8100/media.html?relay=1`；或
> - 保留 localhost 页面，显式指定 TURN 主机：
>   `http://localhost:8100/media.html?relay=1&turnHost=<本机LAN IP>`。
>
> 原生端不受此限制，libdatachannel 可以正常使用 `turn:127.0.0.1:3478`。

例如，同时强制原生端和浏览器走中继：

```bash
./build/pc_media --force-relay      # 注意：--force-relay 需要 TURN 已启用且可达
# 浏览器打开 http://<本机IP>:8100/media.html?relay=1
```

`pc_server` + `index.html` 的数据通道测试同理：

```bash
./build/pc_server --force-relay
# http://<本机IP>:8100/index.html?relay=1
```

**只要 `--force-relay` / `?relay=1` 下仍然能连上并出画面，媒体就一定经过了 TURN 中继**
（此时 ICE 只有 relay 候选）。浏览器日志里也能看到 `typ relay` 的本地候选。

## 3. 防火墙与网络

本机/VM 防火墙需要放行：

```bash
sudo ufw allow 3478/udp
sudo ufw allow 3478/tcp       # 浏览器可走 TCP TURN；原生端 libjuice 只用 UDP
sudo ufw allow 49160:49200/udp
```

云服务器还要在安全组放行同样端口。relay 端口是给对端/中继数据使用的，**必须从
`TURN_MIN_PORT` 到 `TURN_MAX_PORT` 整段放行**；并发会话多时把端口范围调大。

如果服务在 NAT 后：`TURN_IP` 填本机网卡私网地址，`TURN_EXTERNAL_IP` 填公网地址，
并将公网 `3478/udp`、`3478/tcp` 和 relay UDP 端口段映射到本机。

## 4. 验证

1. 确认端口：

   ```bash
   ss -lunp | grep 3478
   ```

2. 可选：用 coturn 自带的测试客户端验证凭证/分配：

   ```bash
   turnutils_uclient -v -y -n 1 -u webrtc -w webrtc-turn-demo 127.0.0.1
   ```

   更完整的验证是上面的 `--force-relay` + `?relay=1`：在 `media.html` 日志里应看到
   `typ relay`，并且音视频能正常播放。

3. 调试时打开 coturn 详细日志：

   ```bash
   TURN_VERBOSE=1 ./turn/start-turnserver.sh
   ```

   或抓包看 TURN 分配：

   ```bash
   sudo tcpdump -i any -n udp port 3478
   ```

## 5. 生产化注意

- **不要用静态密码暴露公网**。用 TURN REST 临时凭证（`use-auth-secret` +
  `static-auth-secret`，用户名带过期时间，密码为 HMAC），由信令服务器按需下发客户端。
  参见 `docs/webrtc-linux-cpp-integration.md` 的 8.6 节。
- 本项目原生端使用的 libdatachannel 以 **libjuice** 为 ICE 后端，只支持 TURN over UDP；
  TURN TCP/TLS 只对浏览器等支持方可用。如果原生端必须在“只放行 443”的网络里工作，需要把
  libdatachannel 换到 libnice 后端，或改用支持 TURN over TLS 的客户端。
- TURN 中继会消耗服务器带宽（每路媒体 ≈ 码率 × 2），生产上要设置限额、并发数和监控。
- 只放行所需来源 IP，限制 `realm`，启用 TLS 时配置证书并使用 `turns:443`。
- 当前脚本禁用了 TLS/DTLS（`--no-tls --no-dtls`），只用于本地/内网演示。
