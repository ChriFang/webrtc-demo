/*
 * pc_server.c —— libdatachannel C API 最小可运行示例
 *
 * 角色：
 *   本程序 = 原生端（Linux C/C++ 应用）+ 信令服务器（内置 WebSocket Server）
 *   浏览器 = WebRTC 发起方（offerer）
 *
 * 流程：
 *   1. 浏览器打开页面，通过 WebSocket 连到 ws://<本机IP>:8000/
 *   2. 浏览器 createOffer，把 {type:"offer", sdp:...} 发给本程序
 *   3. 本程序设置远端描述，libdatachannel 自动生成 answer（auto negotiation）
 *   4. 双方 trickle ICE：候选通过 WebSocket 互相转发
 *   5. 浏览器创建的 DataChannel 建立后，双方互发文本消息（本程序回 echo）
 *
 * 编译：见同目录 CMakeLists.txt
 *   cmake -S . -B build && cmake --build build -j
 *   ./build/pc_server            # 默认监听 8000
 *   ./build/pc_server 9000       # 指定端口
 *
 * 依赖：libdatachannel >= 0.22（含 media/websocket C API）
 *       json-c（Ubuntu: sudo apt install libjson-c-dev）
 *
 * 说明：为了保持示例短小，这里每个 WebSocket 连接对应一个 PeerConnection，
 *      一个进程可以同时服务多个浏览器标签页；生产代码请自行加鉴权、房间管理、限流。
 */

#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <json-c/json.h>
#include <rtc/rtc.h>

#include "ice_config.h"

typedef struct Conn {
    int ws;
    int pc;
    int dc;
} Conn;

static int g_ws_server = -1;
static IceConfig g_ice;
static volatile sig_atomic_t g_running = 1;

static void on_sigint(int sig) {
    (void)sig;
    g_running = 0;
}

/* ----------------------------------------------------------------------------
 * 发送辅助：把 JSON 对象序列化后通过 WebSocket 发给浏览器
 * ------------------------------------------------------------------------- */
static void ws_send_json(int ws, struct json_object *obj) {
    const char *text = json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN);
    if (!text) return;
    if (rtcSendMessage(ws, text, -1) < 0)
        fprintf(stderr, "  [warn] rtcSendMessage(ws=%d) failed\n", ws);
}

static void ws_send_description(int ws, const char *sdp, const char *type) {
    struct json_object *o = json_object_new_object();
    json_object_object_add(o, "type", json_object_new_string(type));
    json_object_object_add(o, "sdp", json_object_new_string(sdp));
    ws_send_json(ws, o);
    json_object_put(o);
    printf("  -> sent %s (%zu bytes)\n", type, strlen(sdp));
}

static void ws_send_candidate(int ws, const char *cand, const char *mid) {
    struct json_object *o = json_object_new_object();
    json_object_object_add(o, "type", json_object_new_string("candidate"));
    json_object_object_add(o, "candidate", json_object_new_string(cand ? cand : ""));
    json_object_object_add(o, "mid", json_object_new_string(mid ? mid : ""));
    ws_send_json(ws, o);
    json_object_put(o);
}

/* ----------------------------------------------------------------------------
 * PeerConnection 回调（运行在 libdatachannel 内部线程，禁止阻塞）
 * ------------------------------------------------------------------------- */

/* 本地描述生成完毕（offer 或 answer）→ 通过信令发给浏览器 */
static void on_local_description(int pc, const char *sdp, const char *type, void *ptr) {
    Conn *c = (Conn *)ptr;
    (void)pc;
    if (!c || c->ws <= 0) return;
    ws_send_description(c->ws, sdp, type);
}

/* 本地 ICE 候选 → trickle 给浏览器 */
static void on_local_candidate(int pc, const char *cand, const char *mid, void *ptr) {
    Conn *c = (Conn *)ptr;
    (void)pc;
    if (!c || c->ws <= 0) return;
    ws_send_candidate(c->ws, cand, mid);
}

static void on_pc_state(int pc, rtcState state, void *ptr) {
    (void)ptr;
    const char *name = "?";
    switch (state) {
        case RTC_NEW: name = "new"; break;
        case RTC_CONNECTING: name = "connecting"; break;
        case RTC_CONNECTED: name = "connected"; break;
        case RTC_DISCONNECTED: name = "disconnected"; break;
        case RTC_FAILED: name = "failed"; break;
        case RTC_CLOSED: name = "closed"; break;
    }
    printf("  [pc %d] state = %s\n", pc, name);
}

static void on_ice_state(int pc, rtcIceState state, void *ptr) {
    (void)ptr;
    const char *name = "?";
    switch (state) {
        case RTC_ICE_NEW: name = "new"; break;
        case RTC_ICE_CHECKING: name = "checking"; break;
        case RTC_ICE_CONNECTED: name = "connected"; break;
        case RTC_ICE_COMPLETED: name = "completed"; break;
        case RTC_ICE_FAILED: name = "failed"; break;
        case RTC_ICE_DISCONNECTED: name = "disconnected"; break;
        case RTC_ICE_CLOSED: name = "closed"; break;
    }
    printf("  [pc %d] ice = %s\n", pc, name);
}

/* DataChannel 回调 ---------------------------------------------------------- */

static void on_dc_open(int dc, void *ptr) {
    Conn *c = (Conn *)ptr;
    printf("  [dc %d] open\n", dc);
    if (c) c->dc = dc;
    rtcSendMessage(dc, "你好，这里是 Linux 原生端（libdatachannel C API）", -1);
}

static void on_dc_closed(int dc, void *ptr) {
    Conn *c = (Conn *)ptr;
    printf("  [dc %d] closed\n", dc);
    if (c && c->dc == dc) c->dc = 0;
}

static void on_dc_message(int dc, const char *message, int size, void *ptr) {
    (void)ptr;
    if (!message) {
        printf("  [dc %d] binary message (%d bytes)，请用 rtcReceiveMessage 读取\n", dc, size);
        return;
    }
    /* size < 0 表示以 '\0' 结尾的文本消息 */
    printf("  [dc %d] recv: %.*s\n", dc, size > 0 ? size : (int)strlen(message), message);
    rtcSendMessage(dc, message, size); /* echo 回去 */
}

/* 浏览器在 offer 里带了 DataChannel 时，这里被调用 */
static void on_data_channel(int pc, int dc, void *ptr) {
    Conn *c = (Conn *)ptr;
    (void)pc;
    printf("  [pc] remote data channel %d\n", dc);
    if (c) c->dc = dc;
    /* 注意：dc 的 user pointer 默认继承自 pc，因此回调里的 ptr 就是 Conn* */
    rtcSetOpenCallback(dc, on_dc_open);
    rtcSetMessageCallback(dc, on_dc_message);
    rtcSetClosedCallback(dc, on_dc_closed);
}

/* 收到远端媒体轨（本示例不发媒体，仅打印；完整用法见指南 4.5） */
static void on_track(int pc, int tr, void *ptr) {
    (void)pc; (void)tr; (void)ptr;
    printf("  [pc] remote track %d（如需收媒体：rtcSetH264Depacketizer + rtcSetFrameCallback）\n", tr);
}

/* ----------------------------------------------------------------------------
 * WebSocket 信令处理
 * ------------------------------------------------------------------------- */

static void on_ws_message(int ws, const char *message, int size, void *ptr) {
    Conn *c = (Conn *)ptr;
    if (!c || !message) return;

    /* 回调消息可能是非 null 结尾的二进制，统一拷贝成 C 字符串再解析 */
    char *text = strndup(message, size > 0 ? (size_t)size : strlen(message));
    if (!text) return;

    struct json_object *root = json_tokener_parse(text);
    if (!root) {
        fprintf(stderr, "  [warn] bad json: %.120s\n", text);
        free(text);
        return;
    }

    struct json_object *jtype = NULL;
    if (!json_object_object_get_ex(root, "type", &jtype)) {
        json_object_put(root);
        free(text);
        return;
    }
    const char *type = json_object_get_string(jtype);

    if (strcmp(type, "offer") == 0 || strcmp(type, "answer") == 0) {
        struct json_object *jsdp = NULL;
        if (json_object_object_get_ex(root, "sdp", &jsdp)) {
            const char *sdp = json_object_get_string(jsdp);
            if (sdp && sdp[0]) {
                printf("  <- recv %s (%zu bytes)\n", type, strlen(sdp));
                /* 设置远端描述后，libdatachannel 会自动生成 answer 并触发
                   on_local_description（auto negotiation 默认开启） */
                if (rtcSetRemoteDescription(c->pc, sdp, type) < 0)
                    fprintf(stderr, "  [warn] rtcSetRemoteDescription failed\n");
            }
        }
    } else if (strcmp(type, "candidate") == 0) {
        struct json_object *jc = NULL, *jm = NULL;
        const char *cand = NULL, *mid = NULL;
        if (json_object_object_get_ex(root, "candidate", &jc))
            cand = json_object_get_string(jc);
        if (json_object_object_get_ex(root, "mid", &jm))
            mid = json_object_get_string(jm);
        if (cand && cand[0]) {
            if (rtcAddRemoteCandidate(c->pc, cand, mid) < 0)
                fprintf(stderr, "  [warn] rtcAddRemoteCandidate failed\n");
            else
                printf("  <- remote candidate: %.60s\n", cand);
        }
    } else {
        printf("  <- unknown message type: %s\n", type);
    }

    json_object_put(root);
    free(text);
    (void)ws;
}

static void on_ws_closed(int ws, void *ptr) {
    Conn *c = (Conn *)ptr;
    printf("[ws %d] closed, cleaning up\n", ws);

    if (c) {
        if (c->pc > 0) {
            rtcDeletePeerConnection(c->pc); /* 会阻塞到该 pc 的所有回调返回 */
            c->pc = 0;
        }
        free(c);
    }
    /* 在“closed”回调里删除自己是允许的：库保证不会再有新的回调进来 */
    rtcDeleteWebSocket(ws);
}

/* 新的 WebSocket 客户端连接（浏览器连上来） */
static void on_ws_client(int wsserver, int ws, void *ptr) {
    (void)wsserver; (void)ptr;

    Conn *c = (Conn *)calloc(1, sizeof(Conn));
    if (!c) return;
    c->ws = ws;
    rtcSetUserPointer(ws, c);
    rtcSetMessageCallback(ws, on_ws_message);
    rtcSetClosedCallback(ws, on_ws_closed);

    /* 为这个连接创建一个 PeerConnection */
    rtcConfiguration cfg;
    memset(&cfg, 0, sizeof cfg);
    const char *ice_servers[ICE_CONFIG_MAX_SERVERS];
    char *turn_url = NULL;
    int ice_count = ice_config_make_servers(&g_ice, ice_servers, ICE_CONFIG_MAX_SERVERS,
                                            &turn_url);
    if (ice_count < 0) {
        rtcSetMessageCallback(ws, NULL);
        rtcSetClosedCallback(ws, NULL);
        rtcDeleteWebSocket(ws);
        free(c);
        return;
    }
    cfg.iceServers = ice_servers;
    cfg.iceServersCount = ice_count;
    cfg.iceTransportPolicy =
        g_ice.force_relay ? RTC_TRANSPORT_POLICY_RELAY : RTC_TRANSPORT_POLICY_ALL;
    cfg.disableAutoNegotiation = false; /* 由库自动生成 offer/answer */

    c->pc = rtcCreatePeerConnection(&cfg);
    free(turn_url);
    if (c->pc < 0) {
        fprintf(stderr, "[err] rtcCreatePeerConnection failed: %d\n", c->pc);
        /* 先摘掉回调，避免下面删除 ws 时又回调到已释放的 c */
        rtcSetMessageCallback(ws, NULL);
        rtcSetClosedCallback(ws, NULL);
        rtcDeleteWebSocket(ws);
        free(c);
        return;
    }

    rtcSetUserPointer(c->pc, c);
    rtcSetLocalDescriptionCallback(c->pc, on_local_description);
    rtcSetLocalCandidateCallback(c->pc, on_local_candidate);
    rtcSetStateChangeCallback(c->pc, on_pc_state);
    rtcSetIceStateChangeCallback(c->pc, on_ice_state);
    rtcSetDataChannelCallback(c->pc, on_data_channel);
    rtcSetTrackCallback(c->pc, on_track);

    printf("[ws %d] new client -> pc %d\n", ws, c->pc);
}

/* ------------------------------------------------------------------------- */

static void usage(const char *prog) {
    printf("用法: %s [选项] [端口]\n", prog);
    printf("  --port N            信令 WebSocket 端口 (默认 8000)\n");
    printf("  --stun URL          STUN 服务器 (默认 stun:stun.l.google.com:19302)\n");
    printf("  --turn-host HOST    TURN 服务器地址 (默认 127.0.0.1)\n");
    printf("  --turn-port N       TURN 端口 (默认 3478)\n");
    printf("  --turn-user USER    TURN 用户名 (默认 webrtc)\n");
    printf("  --turn-password P   TURN 密码 (默认 webrtc-turn-demo)\n");
    printf("  --turn              启用 TURN (默认启用)\n");
    printf("  --no-turn           不把 TURN 加入 ICE 服务器\n");
    printf("  --force-relay       强制使用 TURN relay (iceTransportPolicy=relay)\n");
    printf("  -h, --help          显示帮助\n");
    printf("环境变量: STUN_URL TURN_HOST TURN_PORT TURN_USER TURN_PASSWORD TURN_ENABLED FORCE_RELAY\n");
}

int main(int argc, char **argv) {
    unsigned short port = 8000;
    ice_config_init(&g_ice);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        }
        if (strcmp(argv[i], "--port") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "参数 --port 需要一个端口号\n");
                return 1;
            }
            int p = atoi(argv[++i]);
            if (p <= 0 || p >= 65536) {
                fprintf(stderr, "无效端口: %s\n", argv[i]);
                return 1;
            }
            port = (unsigned short)p;
            continue;
        }
        if (argv[i][0] != '-') {
            int p = atoi(argv[i]);
            if (p <= 0 || p >= 65536) {
                fprintf(stderr, "无效端口: %s\n", argv[i]);
                usage(argv[0]);
                return 1;
            }
            port = (unsigned short)p;
            continue;
        }
        int rc = ice_config_parse_arg(&g_ice, argc, argv, &i);
        if (rc < 0) return 1;
        if (rc == 0) {
            fprintf(stderr, "未知参数: %s\n", argv[i]);
            usage(argv[0]);
            return 1;
        }
    }
    if (ice_config_validate(&g_ice) < 0) return 1;

    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);

    /* NULL 表示日志打到 stdout；调试时可用 RTC_LOG_DEBUG / RTC_LOG_VERBOSE */
    rtcInitLogger(RTC_LOG_WARNING, NULL);
    ice_config_print(&g_ice, "[ice] ");

    rtcWsServerConfiguration wscfg;
    memset(&wscfg, 0, sizeof wscfg);
    wscfg.port = port;
    wscfg.enableTls = false;

    g_ws_server = rtcCreateWebSocketServer(&wscfg, on_ws_client);
    if (g_ws_server < 0) {
        fprintf(stderr, "rtcCreateWebSocketServer failed: %d\n", g_ws_server);
        return 1;
    }

    printf("signaling server listening on ws://0.0.0.0:%d\n",
           rtcGetWebSocketServerPort(g_ws_server));
    printf("browser:  python3 -m http.server 8100  然后打开 http://<ip>:8100/index.html\n");
    printf("Ctrl-C to quit\n");

    while (g_running) {
        sleep(1);
    }

    printf("\nshutting down...\n");
    rtcDeleteWebSocketServer(g_ws_server);
    rtcCleanup();
    return 0;
}
