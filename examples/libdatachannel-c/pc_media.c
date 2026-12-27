/*
 * pc_media.c —— libdatachannel + 自建采集/编码管线：Linux 应用向浏览器推送音视频
 *
 * 与 pc_server.c（只走 DataChannel）的区别：
 *   pc_server.c 只演示信令 + 数据通道；
 *   本文件演示"真正的音视频链路"——Linux 端自己完成：
 *
 *     V4L2 采集(NV12/YUYV) → I420 → libvpx(VP8) 编码 ─┐
 *                                                       ├─ RTP 打包（libdatachannel）
 *     ALSA 采集(S16/48k) → libopus(Opus) 编码 ─────────┘        ↓
 *                                                       SRTP/DTLS/ICE → 浏览器 <video> 播放
 *
 * 方向：本程序是 offerer（它持有媒体），浏览器是 answerer。
 *      （与 pc_server.c 相反——谁有媒体谁发起协商更自然。）
 *
 * 依赖（Debian/Ubuntu）：
 *   libdatachannel（源码编译，见 README）、libjson-c-dev、libvpx-dev、
 *   libopus-dev、libasound2-dev、build-essential、cmake
 *
 * 编译：见同目录 CMakeLists.txt
 * 运行：
 *   ./pc_media                          # 640x480@30，/dev/video0，ALSA default，信令端口 8000
 *   ./pc_media --width 1280 --height 720 --fps 30 --video /dev/video0 --audio default --port 8000
 *   ./pc_media --no-video               # 只推音频
 *   ./pc_media --no-audio               # 只推视频
 *
 * 浏览器：打开 examples/libdatachannel-c/web/media.html（用 python3 -m http.server 提供）
 *
 * ⚠️ 说明：
 *   1. 这是"自备媒体管线"路线的最小实现：没有 AEC、没有码率自适应、没有抖动缓冲。
 *      要做双向通话/会议，请换 GStreamer webrtcbin（含 webrtcdsp）或 Google libwebrtc。
 *   2. 编码器用 VP8（libvpx）：浏览器兼容性最好、无 SPS/PPS 与 profile 的坑；
 *      要 H.264 把编码器换成 OpenH264/x264 + rtcSetH264Packetizer 即可（见指南 4.4）。
 *   3. 本文件按 libdatachannel 官方 rtc.h / DOC.md 的 API 编写，未在 Linux 上实际编译；
 *      编译问题请以你安装版本的 include/rtc/rtc.h 为准。
 */

#define _POSIX_C_SOURCE 200809L

#include <alsa/asoundlib.h>
#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <linux/videodev2.h>
#include <opus/opus.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <vpx/vp8cx.h>
#include <vpx/vpx_encoder.h>

#include <rtc/rtc.h>

#include "ice_config.h"

/* ========================================================================== *
 * 常量与全局状态
 * ========================================================================== */

#define VIDEO_PAYLOAD_TYPE 96
#define AUDIO_PAYLOAD_TYPE 111
#define VIDEO_SSRC 0x11223344u
#define AUDIO_SSRC 0x55667788u
#define VIDEO_CLOCK_RATE 90000
#define AUDIO_CLOCK_RATE 48000
#define AUDIO_FRAME_SAMPLES 960 /* 20 ms @ 48 kHz */

#define MAX_V4L2_BUFFERS 8
#define MAX_OPUS_PACKET 1500

/* 单会话 demo：一个进程同时只服务一个浏览器 */
static int g_ws_server = -1;
static int g_pc = -1;
static int g_ws = -1;
static int g_video_track = -1;
static int g_audio_track = -1;

static volatile sig_atomic_t g_running = 1;
static volatile int g_streaming = 0; /* pc 已 connected，允许发送 */
static volatile int g_stop = 0;      /* 让采集线程退出 */
static volatile int g_force_keyframe = 0;

static pthread_t g_video_thread;
static pthread_t g_audio_thread;
static int g_video_thread_started = 0;
static int g_audio_thread_started = 0;

static int g_width = 640, g_height = 480, g_fps = 30;
static const char *g_video_dev = "/dev/video0";
static const char *g_audio_dev = "default";
static int g_have_video = 0, g_have_audio = 0;
static IceConfig g_ice;
static volatile int g_selected_pair_logged = 0;

static struct timespec g_t0;

/* ========================================================================== *
 * 工具函数
 * ========================================================================== */

static void on_sigint(int sig) {
    (void)sig;
    g_running = 0;
}

static void clock_init(void) { clock_gettime(CLOCK_MONOTONIC, &g_t0); }

/* 相对会话开始的单调时间（秒），视频/音频共用同一条时间轴 */
static double now_seconds(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)(ts.tv_sec - g_t0.tv_sec) + (double)(ts.tv_nsec - g_t0.tv_nsec) / 1e9;
}

/* 从 "candidate:... typ relay ..." 中取出候选类型。 */
static const char *candidate_type(const char *candidate, char *buffer, size_t buffer_size) {
    if (!candidate || buffer_size == 0) return "?";
    const char *p = strstr(candidate, "typ ");
    if (!p) return "?";
    p += 4;
    size_t len = 0;
    while (p[len] && p[len] != ' ' && len + 1 < buffer_size) len++;
    memcpy(buffer, p, len);
    buffer[len] = '\0';
    return buffer;
}

/* 连接建立后打印实际选中的 ICE 候选对；relay 时字符串里会包含 "typ relay"。 */
static void log_selected_candidate_pair(int pc) {
    if (g_selected_pair_logged) return;
    char local[512];
    char remote[512];
    if (rtcGetSelectedCandidatePair(pc, local, (int)sizeof local, remote,
                                    (int)sizeof remote) < 0)
        return;
    char local_type[16];
    char remote_type[16];
    printf("  [pc %d] selected ICE candidate pair: local=%s remote=%s\n", pc,
           candidate_type(local, local_type, sizeof local_type),
           candidate_type(remote, remote_type, sizeof remote_type));
    printf("    local  : %s\n", local);
    printf("    remote : %s\n", remote);
    g_selected_pair_logged = 1;
}

static void ws_send_json(int ws, struct json_object *obj) {
    const char *text = json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN);
    if (!text) return;
    if (rtcSendMessage(ws, text, -1) < 0)
        fprintf(stderr, "[warn] rtcSendMessage(ws=%d) failed\n", ws);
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

/* ========================================================================== *
 * V4L2 采集：打开设备、设置格式(NV12/YUYV/YUV420)、mmap 环形缓冲、出队/入队
 * ========================================================================== */

typedef struct {
    int fd;
    int width, height;
    uint32_t pixelformat;
    void *buffers[MAX_V4L2_BUFFERS];
    size_t lengths[MAX_V4L2_BUFFERS];
    int buffer_count;
    int last_index; /* 当前已出队、待归还的 buffer 下标 */
} V4L2Device;

static int v4l2_set_format(int fd, int *w, int *h, int fps, uint32_t *pixfmt) {
    static const uint32_t candidates[] = {V4L2_PIX_FMT_NV12, V4L2_PIX_FMT_YUYV,
                                          V4L2_PIX_FMT_YUV420};
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        struct v4l2_format fmt;
        memset(&fmt, 0, sizeof fmt);
        fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        fmt.fmt.pix.width = (uint32_t)*w;
        fmt.fmt.pix.height = (uint32_t)*h;
        fmt.fmt.pix.pixelformat = candidates[i];
        fmt.fmt.pix.field = V4L2_FIELD_NONE;
        if (ioctl(fd, VIDIOC_S_FMT, &fmt) < 0) continue;
        if (fmt.fmt.pix.pixelformat != candidates[i]) continue;

        *w = (int)fmt.fmt.pix.width;
        *h = (int)fmt.fmt.pix.height;
        *pixfmt = candidates[i];

        /* 帧率（部分 UVC 摄像头不支持，失败也不影响） */
        struct v4l2_streamparm parm;
        memset(&parm, 0, sizeof parm);
        parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        parm.parm.capture.timeperframe.numerator = 1;
        parm.parm.capture.timeperframe.denominator = (uint32_t)fps;
        ioctl(fd, VIDIOC_S_PARM, &parm);
        return 0;
    }
    return -1;
}

static int v4l2_open(V4L2Device *v, const char *dev, int w, int h, int fps) {
    memset(v, 0, sizeof *v);
    v->fd = open(dev, O_RDWR | O_NONBLOCK);
    if (v->fd < 0) {
        fprintf(stderr, "[video] open %s: %s\n", dev, strerror(errno));
        return -1;
    }

    struct v4l2_capability cap;
    memset(&cap, 0, sizeof cap);
    if (ioctl(v->fd, VIDIOC_QUERYCAP, &cap) < 0 ||
        !(cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) ||
        !(cap.capabilities & V4L2_CAP_STREAMING)) {
        fprintf(stderr, "[video] %s 不支持 VIDEO_CAPTURE/STREAMING\n", dev);
        goto fail;
    }

    if (v4l2_set_format(v->fd, &w, &h, fps, &v->pixelformat) < 0) {
        fprintf(stderr, "[video] 没有可用的像素格式（尝试 NV12/YUYV/YUV420）\n");
        goto fail;
    }
    v->width = w;
    v->height = h;

    struct v4l2_requestbuffers req;
    memset(&req, 0, sizeof req);
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(v->fd, VIDIOC_REQBUFS, &req) < 0 || req.count < 2) {
        fprintf(stderr, "[video] VIDIOC_REQBUFS 失败\n");
        goto fail;
    }
    v->buffer_count = (int)req.count;
    if (v->buffer_count > MAX_V4L2_BUFFERS) v->buffer_count = MAX_V4L2_BUFFERS;

    for (int i = 0; i < v->buffer_count; i++) {
        struct v4l2_buffer buf;
        memset(&buf, 0, sizeof buf);
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = (uint32_t)i;
        if (ioctl(v->fd, VIDIOC_QUERYBUF, &buf) < 0) goto fail;

        v->lengths[i] = buf.length;
        v->buffers[i] = mmap(NULL, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, v->fd,
                             buf.m.offset);
        if (v->buffers[i] == MAP_FAILED) {
            v->buffers[i] = NULL;
            goto fail;
        }
        if (ioctl(v->fd, VIDIOC_QBUF, &buf) < 0) goto fail;
    }

    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(v->fd, VIDIOC_STREAMON, &type) < 0) {
        fprintf(stderr, "[video] VIDIOC_STREAMON 失败\n");
        goto fail;
    }

    printf("[video] %s: %dx%d %s\n", dev, v->width, v->height,
           v->pixelformat == V4L2_PIX_FMT_NV12   ? "NV12"
           : v->pixelformat == V4L2_PIX_FMT_YUYV ? "YUYV"
                                                 : "YUV420");
    return 0;

fail:
    close(v->fd);
    v->fd = -1;
    return -1;
}

/* 出队一帧；成功返回 0 并设置 data/size（数据在下一次 v4l2_release 前有效） */
static int v4l2_grab(V4L2Device *v, const uint8_t **data, size_t *size, int timeout_ms) {
    struct pollfd pfd;
    pfd.fd = v->fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int pr = poll(&pfd, 1, timeout_ms);
    if (pr <= 0) return -1; /* 超时或被信号打断 */

    struct v4l2_buffer buf;
    memset(&buf, 0, sizeof buf);
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    if (ioctl(v->fd, VIDIOC_DQBUF, &buf) < 0) return -1;

    v->last_index = (int)buf.index;
    *data = (const uint8_t *)v->buffers[buf.index];
    *size = buf.bytesused;
    return 0;
}

static void v4l2_release(V4L2Device *v) {
    struct v4l2_buffer buf;
    memset(&buf, 0, sizeof buf);
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    buf.index = (uint32_t)v->last_index;
    ioctl(v->fd, VIDIOC_QBUF, &buf);
}

static void v4l2_close(V4L2Device *v) {
    if (v->fd < 0) return;
    enum v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    ioctl(v->fd, VIDIOC_STREAMOFF, &type);
    for (int i = 0; i < v->buffer_count; i++) {
        if (v->buffers[i]) munmap(v->buffers[i], v->lengths[i]);
    }
    close(v->fd);
    v->fd = -1;
}

/* ========================================================================== *
 * 像素格式 → I420（Y 平面 + U 平面 + V 平面，连续存放）
 * ========================================================================== */

static void convert_nv12_to_i420(const uint8_t *src, int w, int h, uint8_t *dst) {
    const uint8_t *sy = src;
    const uint8_t *suv = src + (size_t)w * h;
    uint8_t *dy = dst;
    uint8_t *du = dst + (size_t)w * h;
    uint8_t *dv = du + (size_t)w * h / 4;

    memcpy(dy, sy, (size_t)w * h);
    for (int j = 0; j < h / 2; j++) {
        for (int i = 0; i < w / 2; i++) {
            du[j * (w / 2) + i] = suv[j * w + i * 2];
            dv[j * (w / 2) + i] = suv[j * w + i * 2 + 1];
        }
    }
}

static void convert_yuyv_to_i420(const uint8_t *src, int w, int h, uint8_t *dst) {
    uint8_t *dy = dst;
    uint8_t *du = dst + (size_t)w * h;
    uint8_t *dv = du + (size_t)w * h / 4;

    for (int y = 0; y < h; y += 2) {
        const uint8_t *row0 = src + (size_t)y * w * 2;
        const uint8_t *row1 = src + (size_t)(y + 1) * w * 2;
        for (int x = 0; x < w; x += 2) {
            /* YUYV: Y0 U Y1 V */
            dy[(size_t)y * w + x] = row0[x * 2];
            dy[(size_t)y * w + x + 1] = row0[x * 2 + 2];
            dy[(size_t)(y + 1) * w + x] = row1[x * 2];
            dy[(size_t)(y + 1) * w + x + 1] = row1[x * 2 + 2];
            du[(size_t)(y / 2) * (w / 2) + x / 2] = (row0[x * 2 + 1] + row1[x * 2 + 1]) / 2;
            dv[(size_t)(y / 2) * (w / 2) + x / 2] = (row0[x * 2 + 3] + row1[x * 2 + 3]) / 2;
        }
    }
}

/* ========================================================================== *
 * VP8 编码（libvpx），实时模式
 * ========================================================================== */

typedef struct {
    vpx_codec_ctx_t codec;
    vpx_image_t image;
    uint8_t *i420;
    int inited;
} VpxEncoder;

static int vpx_encoder_init(VpxEncoder *e, int w, int h, int fps) {
    memset(e, 0, sizeof *e);

    vpx_codec_iface_t *iface = vpx_codec_vp8_cx();
    vpx_codec_enc_cfg_t cfg;
    if (vpx_codec_enc_config_default(iface, &cfg, 0) != VPX_CODEC_OK) return -1;

    /* 目标码率 ≈ 0.1 bit/pixel，限制在 300~4000 kbps */
    int kbps = (int)((int64_t)w * h * fps / 10000);
    if (kbps < 300) kbps = 300;
    if (kbps > 4000) kbps = 4000;

    cfg.g_w = (unsigned)w;
    cfg.g_h = (unsigned)h;
    cfg.g_timebase.num = 1;
    cfg.g_timebase.den = fps;
    cfg.rc_target_bitrate = (unsigned)kbps;
    cfg.g_threads = 2;
    cfg.g_error_resilient = 1;
    cfg.kf_mode = VPX_KF_AUTO;
    cfg.kf_max_dist = (unsigned)(fps * 2); /* 约 2 秒一个自动关键帧 */

    if (vpx_codec_enc_init(&e->codec, iface, &cfg, 0) != VPX_CODEC_OK) {
        fprintf(stderr, "[video] vpx_codec_enc_init: %s\n", vpx_codec_error(&e->codec));
        return -1;
    }
    e->inited = 1;

    /* 实时低延迟配置 */
    vpx_codec_control(&e->codec, VP8E_SET_CPUUSED, 8);
    vpx_codec_control(&e->codec, VP8E_SET_ENABLEAUTOALTREF, 0);
    vpx_codec_control(&e->codec, VP8E_SET_NOISE_SENSITIVITY, 0);
    vpx_codec_control(&e->codec, VP8E_SET_STATIC_THRESHOLD, 1);
    vpx_codec_control(&e->codec, VP8E_SET_TOKEN_PARTITIONS, 0); /* 单 partition */

    e->i420 = (uint8_t *)malloc((size_t)w * h * 3 / 2);
    if (!e->i420) return -1;
    if (!vpx_img_wrap(&e->image, VPX_IMG_FMT_I420, (unsigned)w, (unsigned)h, 1, e->i420)) {
        fprintf(stderr, "[video] vpx_img_wrap 失败\n");
        return -1;
    }
    printf("[video] VP8 编码: %dx%d @%dfps, %d kbps\n", w, h, fps, kbps);
    return 0;
}

static void vpx_encoder_destroy(VpxEncoder *e) {
    if (e->inited) vpx_codec_destroy(&e->codec);
    free(e->i420);
    memset(e, 0, sizeof *e);
}

/* 编码一帧并逐包通过 track 发出（VP8 RTP 打包由 libdatachannel 完成） */
static void vpx_encode_and_send(VpxEncoder *e, uint64_t frame_index, int force_key,
                                uint32_t rtp_timestamp) {
    int flags = 0;
    if (force_key) flags |= VPX_EFLAG_FORCE_KF;

    if (vpx_codec_encode(&e->codec, &e->image, (vpx_codec_pts_t)frame_index, 1, flags,
                         VPX_DL_REALTIME) != VPX_CODEC_OK) {
        fprintf(stderr, "[video] vpx_codec_encode: %s\n", vpx_codec_error(&e->codec));
        return;
    }

    vpx_codec_iter_t iter = NULL;
    const vpx_codec_cx_pkt_t *pkt;
    while ((pkt = vpx_codec_get_cx_data(&e->codec, &iter)) != NULL) {
        if (pkt->kind != VPX_CODEC_CX_FRAME_PKT) continue;
        if (!g_streaming || g_video_track < 0) continue;

        rtcSetTrackRtpTimestamp(g_video_track, rtp_timestamp);
        if (rtcSendMessage(g_video_track, (const char *)pkt->data.frame.buf,
                           (int)pkt->data.frame.sz) < 0) {
            fprintf(stderr, "[video] rtcSendMessage 失败\n");
        } else {
            static int counter = 0;
            if (++counter % 60 == 1) {
                printf("[video] 发送第 %d 帧, %zu bytes%s\n", counter, pkt->data.frame.sz,
                       (pkt->data.frame.flags & VPX_FRAME_IS_KEY) ? " (keyframe)" : "");
            }
        }
    }
}

/* ========================================================================== *
 * 采集线程：视频（V4L2 → I420 → VP8 → RTP）
 * ========================================================================== */

static void *video_capture_thread(void *arg) {
    (void)arg;
    V4L2Device v4l2;
    VpxEncoder encoder;
    memset(&v4l2, 0, sizeof v4l2);
    v4l2.fd = -1;

    if (v4l2_open(&v4l2, g_video_dev, g_width, g_height, g_fps) < 0) return NULL;
    if (vpx_encoder_init(&encoder, v4l2.width, v4l2.height, g_fps) < 0) {
        v4l2_close(&v4l2);
        return NULL;
    }

    uint64_t frame_index = 0;

    while (!g_stop) {
        const uint8_t *data = NULL;
        size_t size = 0;
        if (v4l2_grab(&v4l2, &data, &size, 200) != 0 || !data) continue;

        /* 暂停状态：只把帧从 V4L2 队列取出再归还，避免驱动缓冲积压 */
        if (!g_streaming) {
            v4l2_release(&v4l2);
            continue;
        }

        if (v4l2.pixelformat == V4L2_PIX_FMT_NV12)
            convert_nv12_to_i420(data, v4l2.width, v4l2.height, encoder.i420);
        else if (v4l2.pixelformat == V4L2_PIX_FMT_YUYV)
            convert_yuyv_to_i420(data, v4l2.width, v4l2.height, encoder.i420);
        else /* V4L2_PIX_FMT_YUV420 已经是 I420 布局 */
            memcpy(encoder.i420, data, (size_t)v4l2.width * v4l2.height * 3 / 2);
        v4l2_release(&v4l2);

        double t = now_seconds();
        uint32_t rtp_ts = (uint32_t)(t * VIDEO_CLOCK_RATE);

        int force_key = g_force_keyframe;
        if (force_key) g_force_keyframe = 0;

        vpx_encode_and_send(&encoder, frame_index++, force_key, rtp_ts);
    }

    vpx_encoder_destroy(&encoder);
    v4l2_close(&v4l2);
    printf("[video] 采集线程退出\n");
    return NULL;
}

/* ========================================================================== *
 * 采集线程：音频（ALSA → Opus → RTP）
 * ========================================================================== */

static void *audio_capture_thread(void *arg) {
    (void)arg;
    snd_pcm_t *pcm = NULL;
    OpusEncoder *enc = NULL;
    int16_t pcm_buf[AUDIO_FRAME_SAMPLES];
    uint8_t opus_buf[MAX_OPUS_PACKET];

    if (snd_pcm_open(&pcm, g_audio_dev, SND_PCM_STREAM_CAPTURE, 0) < 0) {
        fprintf(stderr, "[audio] 打开 ALSA 设备 %s 失败\n", g_audio_dev);
        return NULL;
    }
    /* 48 kHz / 单声道 / S16_LE，100 ms 缓冲 */
    if (snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 1,
                           AUDIO_CLOCK_RATE, 1, 100000) < 0) {
        fprintf(stderr, "[audio] snd_pcm_set_params 失败\n");
        snd_pcm_close(pcm);
        return NULL;
    }

    int err = 0;
    enc = opus_encoder_create(AUDIO_CLOCK_RATE, 1, OPUS_APPLICATION_VOIP, &err);
    if (!enc || err != OPUS_OK) {
        fprintf(stderr, "[audio] opus_encoder_create 失败: %d\n", err);
        if (enc) opus_encoder_destroy(enc);
        snd_pcm_close(pcm);
        return NULL;
    }
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(32000));
    opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(10));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5));

    uint64_t samples_sent = 0;
    printf("[audio] Opus 编码: 48 kHz 单声道 20 ms/帧 (32 kbps)\n");

    while (!g_stop) {
        int got = 0;
        while (got < AUDIO_FRAME_SAMPLES) {
            int r = snd_pcm_readi(pcm, pcm_buf + got,
                                  (snd_pcm_uframes_t)(AUDIO_FRAME_SAMPLES - got));
            if (r < 0) {
                int rec = snd_pcm_recover(pcm, r, 1);
                if (rec < 0) {
                    fprintf(stderr, "[audio] snd_pcm_readi: %s\n", snd_strerror(r));
                    goto out;
                }
                continue;
            }
            got += r;
        }

        /* 暂停状态：继续消费 ALSA 缓冲，但不编码/发送 */
        if (!g_streaming) continue;

        int n = opus_encode(enc, pcm_buf, AUDIO_FRAME_SAMPLES, opus_buf, MAX_OPUS_PACKET);
        if (n <= 0) {
            fprintf(stderr, "[audio] opus_encode: %d\n", n);
            continue;
        }
        if (g_streaming && g_audio_track >= 0) {
            /* 音频 RTP 时间戳必须严格按采样数递增（抖动会让浏览器重采样） */
            uint32_t rtp_ts = (uint32_t)samples_sent;
            rtcSetTrackRtpTimestamp(g_audio_track, rtp_ts);
            if (rtcSendMessage(g_audio_track, (const char *)opus_buf, n) < 0)
                fprintf(stderr, "[audio] rtcSendMessage 失败\n");
        }
        samples_sent += AUDIO_FRAME_SAMPLES;
    }

out:
    opus_encoder_destroy(enc);
    snd_pcm_close(pcm);
    printf("[audio] 采集线程退出\n");
    return NULL;
}

/* ========================================================================== *
 * 媒体线程启停（连接建立后开，断开后关）
 * ========================================================================== */

/* 首次 connected 时创建采集线程；之后只靠 g_streaming 控制"是否发送"。
   采集线程常驻：断线重连时只改标志，不需要重建线程/重新打开设备。 */
static void start_media_threads(void) {
    g_streaming = 1;
    if (g_have_video && !g_video_thread_started) {
        if (pthread_create(&g_video_thread, NULL, video_capture_thread, NULL) == 0)
            g_video_thread_started = 1;
    }
    if (g_have_audio && !g_audio_thread_started) {
        if (pthread_create(&g_audio_thread, NULL, audio_capture_thread, NULL) == 0)
            g_audio_thread_started = 1;
    }
}

/* 断开时暂停发送（线程继续空转、丢弃采集帧），重连后自动恢复 */
static void pause_media(void) { g_streaming = 0; }

/* 进程退出时真正结束线程 */
static void join_media_threads(void) {
    g_stop = 1;
    if (g_video_thread_started) {
        pthread_join(g_video_thread, NULL);
        g_video_thread_started = 0;
    }
    if (g_audio_thread_started) {
        pthread_join(g_audio_thread, NULL);
        g_audio_thread_started = 0;
    }
}

/* ========================================================================== *
 * PeerConnection 回调
 * ========================================================================== */

static void on_local_description(int pc, const char *sdp, const char *type, void *ptr) {
    (void)pc;
    (void)ptr;
    if (g_ws > 0) ws_send_description(g_ws, sdp, type);
}

static void on_local_candidate(int pc, const char *cand, const char *mid, void *ptr) {
    (void)pc;
    (void)ptr;
    if (g_ws > 0) {
        char type[16];
        printf("  -> local candidate [%s]\n", candidate_type(cand, type, sizeof type));
        ws_send_candidate(g_ws, cand, mid);
    }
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

    if (state == RTC_CONNECTED) {
        start_media_threads();
        log_selected_candidate_pair(pc);
    } else if (state == RTC_DISCONNECTED || state == RTC_FAILED || state == RTC_CLOSED) {
        /* 只暂停发送；采集线程常驻，重连后自动恢复 */
        g_selected_pair_logged = 0;
        pause_media();
    }
}

static void on_ice_state(int pc, rtcIceState state, void *ptr) {
    (void)ptr;
    static const char *names[] = {"new", "checking", "connected", "completed",
                                  "failed", "disconnected", "closed"};
    const char *n = (state >= 0 && state <= 6) ? names[state] : "?";
    printf("  [pc %d] ice = %s\n", pc, n);
    if (state == RTC_ICE_CONNECTED || state == RTC_ICE_COMPLETED) {
        log_selected_candidate_pair(pc);
    } else if (state == RTC_ICE_DISCONNECTED || state == RTC_ICE_FAILED ||
               state == RTC_ICE_CLOSED) {
        g_selected_pair_logged = 0;
    }
}

/* 浏览器发来 PLI（丢包/需要关键帧）→ 下一帧强制关键帧 */
static void on_pli(int tr, void *ptr) {
    (void)tr;
    (void)ptr;
    g_force_keyframe = 1;
}

/* ========================================================================== *
 * 创建 PeerConnection + 媒体轨 + 发起 offer
 * ========================================================================== */

static int setup_peer_connection(void) {
    rtcConfiguration cfg;
    memset(&cfg, 0, sizeof cfg);
    const char *ice_servers[ICE_CONFIG_MAX_SERVERS];
    char *turn_url = NULL;
    int ice_count =
        ice_config_make_servers(&g_ice, ice_servers, ICE_CONFIG_MAX_SERVERS, &turn_url);
    if (ice_count < 0) return -1;
    cfg.iceServers = ice_servers;
    cfg.iceServersCount = ice_count;
    cfg.iceTransportPolicy =
        g_ice.force_relay ? RTC_TRANSPORT_POLICY_RELAY : RTC_TRANSPORT_POLICY_ALL;
    cfg.disableAutoNegotiation = false;

    g_pc = rtcCreatePeerConnection(&cfg);
    free(turn_url);
    if (g_pc < 0) {
        fprintf(stderr, "[err] rtcCreatePeerConnection: %d\n", g_pc);
        g_pc = -1;
        return -1;
    }
    g_selected_pair_logged = 0;

    rtcSetLocalDescriptionCallback(g_pc, on_local_description);
    rtcSetLocalCandidateCallback(g_pc, on_local_candidate);
    rtcSetStateChangeCallback(g_pc, on_pc_state);
    rtcSetIceStateChangeCallback(g_pc, on_ice_state);

    /* --- 视频轨：VP8 --- */
    if (g_have_video) {
        rtcTrackInit vi;
        memset(&vi, 0, sizeof vi);
        vi.direction = RTC_DIRECTION_SENDONLY;
        vi.codec = RTC_CODEC_VP8;
        vi.payloadType = VIDEO_PAYLOAD_TYPE;
        vi.ssrc = VIDEO_SSRC;
        vi.mid = "video";
        vi.name = "video";
        vi.msid = "stream1";
        vi.trackId = "video1";

        g_video_track = rtcAddTrackEx(g_pc, &vi);
        if (g_video_track < 0) {
            fprintf(stderr, "[err] rtcAddTrackEx(video): %d\n", g_video_track);
            g_video_track = -1;
        } else {
            rtcPacketizerInit vp;
            memset(&vp, 0, sizeof vp);
            vp.ssrc = VIDEO_SSRC;
            vp.cname = "video";
            vp.payloadType = VIDEO_PAYLOAD_TYPE;
            vp.clockRate = VIDEO_CLOCK_RATE;
            rtcSetVP8Packetizer(g_video_track, &vp);
            rtcChainRtcpSrReporter(g_video_track);         /* A/V 同步 */
            rtcChainRtcpNackResponder(g_video_track, 512); /* 丢包重传 */
            rtcChainPliHandler(g_video_track, on_pli);     /* 对端请求关键帧 */
            printf("[pc] video track = %d (VP8, pt=%d, ssrc=0x%x)\n", g_video_track,
                   VIDEO_PAYLOAD_TYPE, VIDEO_SSRC);
        }
    }

    /* --- 音频轨：Opus --- */
    if (g_have_audio) {
        rtcTrackInit ai;
        memset(&ai, 0, sizeof ai);
        ai.direction = RTC_DIRECTION_SENDONLY;
        ai.codec = RTC_CODEC_OPUS;
        ai.payloadType = AUDIO_PAYLOAD_TYPE;
        ai.ssrc = AUDIO_SSRC;
        ai.mid = "audio";
        ai.name = "audio";
        ai.msid = "stream1";
        ai.trackId = "audio1";

        g_audio_track = rtcAddTrackEx(g_pc, &ai);
        if (g_audio_track < 0) {
            fprintf(stderr, "[err] rtcAddTrackEx(audio): %d\n", g_audio_track);
            g_audio_track = -1;
        } else {
            rtcPacketizerInit ap;
            memset(&ap, 0, sizeof ap);
            ap.ssrc = AUDIO_SSRC;
            ap.cname = "audio";
            ap.payloadType = AUDIO_PAYLOAD_TYPE;
            ap.clockRate = AUDIO_CLOCK_RATE;
            rtcSetOpusPacketizer(g_audio_track, &ap);
            rtcChainRtcpSrReporter(g_audio_track);
            rtcChainRtcpNackResponder(g_audio_track, 256);
            printf("[pc] audio track = %d (Opus, pt=%d, ssrc=0x%x)\n", g_audio_track,
                   AUDIO_PAYLOAD_TYPE, AUDIO_SSRC);
        }
    }

    if (g_video_track < 0 && g_audio_track < 0) {
        fprintf(stderr, "[err] 没有可用的音视频轨道（检查 --no-video/--no-audio 与设备）\n");
        rtcDeletePeerConnection(g_pc);
        g_pc = -1;
        return -1;
    }

    /* 我们持有媒体 → 由我们发起协商。
       注意：rtcAddTrackEx 不会自动触发 offer，需要显式 setLocalDescription。 */
    if (rtcSetLocalDescription(g_pc, NULL) < 0) {
        fprintf(stderr, "[err] rtcSetLocalDescription 失败\n");
        rtcDeletePeerConnection(g_pc);
        g_pc = -1;
        g_video_track = -1;
        g_audio_track = -1;
        return -1;
    }
    return 0;
}

/* ========================================================================== *
 * WebSocket 信令（与 pc_server.c 同一套 JSON 格式，方向相反）
 * ========================================================================== */

static void on_ws_message(int ws, const char *message, int size, void *ptr) {
    (void)ws;
    (void)ptr;
    if (!message) return;

    char *text = strndup(message, size > 0 ? (size_t)size : strlen(message));
    if (!text) return;

    struct json_object *root = json_tokener_parse(text);
    if (!root) {
        fprintf(stderr, "[warn] bad json: %.120s\n", text);
        free(text);
        return;
    }

    struct json_object *jtype = NULL;
    if (!json_object_object_get_ex(root, "type", &jtype)) goto done;
    const char *type = json_object_get_string(jtype);

    if (strcmp(type, "answer") == 0 || strcmp(type, "offer") == 0) {
        struct json_object *jsdp = NULL;
        if (json_object_object_get_ex(root, "sdp", &jsdp)) {
            const char *sdp = json_object_get_string(jsdp);
            if (sdp && sdp[0] && g_pc >= 0) {
                printf("  <- recv %s (%zu bytes)\n", type, strlen(sdp));
                if (rtcSetRemoteDescription(g_pc, sdp, type) < 0)
                    fprintf(stderr, "  [warn] rtcSetRemoteDescription failed\n");
            }
        }
    } else if (strcmp(type, "candidate") == 0) {
        struct json_object *jc = NULL, *jm = NULL;
        const char *cand = NULL, *mid = NULL;
        if (json_object_object_get_ex(root, "candidate", &jc)) cand = json_object_get_string(jc);
        if (json_object_object_get_ex(root, "mid", &jm)) mid = json_object_get_string(jm);
        if (cand && cand[0] && g_pc >= 0) {
            char type[16];
            printf("  <- remote candidate [%s]: %s\n",
                   candidate_type(cand, type, sizeof type), cand);
            if (rtcAddRemoteCandidate(g_pc, cand, mid) < 0)
                fprintf(stderr, "  [warn] rtcAddRemoteCandidate failed\n");
        }
    }

done:
    json_object_put(root);
    free(text);
}

static void on_ws_closed(int ws, void *ptr) {
    (void)ptr;
    printf("[ws %d] closed\n", ws);
    if (ws != g_ws) return;

    /* 暂停发送，再删除 PeerConnection（采集线程在进程退出时 join）。
       等一小会儿让采集线程越过当前帧，避免删除 pc 时仍有 send 在途。 */
    pause_media();
    struct timespec settle = {0, 250 * 1000 * 1000};
    nanosleep(&settle, NULL);

    if (g_pc >= 0) {
        rtcDeletePeerConnection(g_pc);
        g_pc = -1;
    }
    g_video_track = -1;
    g_audio_track = -1;
    g_ws = -1;

    rtcDeleteWebSocket(ws);
}

static void on_ws_client(int wsserver, int ws, void *ptr) {
    (void)wsserver;
    (void)ptr;

    if (g_pc >= 0) {
        printf("[ws %d] 已有会话在运行，拒绝新连接\n", ws);
        rtcDeleteWebSocket(ws);
        return;
    }

    g_ws = ws;
    rtcSetMessageCallback(ws, on_ws_message);
    rtcSetClosedCallback(ws, on_ws_closed);

    printf("[ws %d] new client\n", ws);
    if (setup_peer_connection() < 0) {
        /* 先摘掉回调再删 ws，避免 closed 回调里重复删除 */
        rtcSetMessageCallback(ws, NULL);
        rtcSetClosedCallback(ws, NULL);
        g_ws = -1;
        rtcDeleteWebSocket(ws);
    }
}

/* ========================================================================== *
 * 设备探测
 * ========================================================================== */

static int probe_video(void) {
    int fd = open(g_video_dev, O_RDWR);
    if (fd < 0) return 0;
    struct v4l2_capability cap;
    memset(&cap, 0, sizeof cap);
    int ok = (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) &&
             (cap.capabilities & V4L2_CAP_VIDEO_CAPTURE) &&
             (cap.capabilities & V4L2_CAP_STREAMING);
    close(fd);
    return ok ? 1 : 0;
}

static int probe_audio(void) {
    snd_pcm_t *pcm = NULL;
    if (snd_pcm_open(&pcm, g_audio_dev, SND_PCM_STREAM_CAPTURE, 0) < 0) return 0;
    snd_pcm_close(pcm);
    return 1;
}

/* ========================================================================== *
 * main
 * ========================================================================== */

static void usage(const char *prog) {
    printf("用法: %s [选项]\n", prog);
    printf("  --width N        视频宽度 (默认 640)\n");
    printf("  --height N       视频高度 (默认 480)\n");
    printf("  --fps N          帧率 (默认 30)\n");
    printf("  --video DEV      摄像头设备 (默认 /dev/video0)\n");
    printf("  --audio DEV      ALSA 采集设备 (默认 default)\n");
    printf("  --port N         信令 WebSocket 端口 (默认 8000)\n");
    printf("  --no-video       不发送视频\n");
    printf("  --no-audio       不发送音频\n");
    printf("  --stun URL       STUN 服务器 (默认 stun:stun.l.google.com:19302)\n");
    printf("  --turn-host HOST TURN 服务器地址 (默认 127.0.0.1)\n");
    printf("  --turn-port N    TURN 端口 (默认 3478)\n");
    printf("  --turn-user USER TURN 用户名 (默认 webrtc)\n");
    printf("  --turn-password P TURN 密码 (默认 webrtc-turn-demo)\n");
    printf("  --turn           启用 TURN (默认启用)\n");
    printf("  --no-turn        不把 TURN 加入 ICE 服务器\n");
    printf("  --force-relay    强制使用 TURN relay (iceTransportPolicy=relay)\n");
    printf("  -h, --help       显示帮助\n");
    printf("环境变量: STUN_URL TURN_HOST TURN_PORT TURN_USER TURN_PASSWORD TURN_ENABLED FORCE_RELAY\n");
}

int main(int argc, char **argv) {
    unsigned short port = 8000;
    int want_video = 1, want_audio = 1;
    ice_config_init(&g_ice);

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--width") == 0 && i + 1 < argc) {
            g_width = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--height") == 0 && i + 1 < argc) {
            g_height = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--fps") == 0 && i + 1 < argc) {
            g_fps = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--video") == 0 && i + 1 < argc) {
            g_video_dev = argv[++i];
        } else if (strcmp(argv[i], "--audio") == 0 && i + 1 < argc) {
            g_audio_dev = argv[++i];
        } else if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            int p = atoi(argv[++i]);
            if (p > 0 && p < 65536) port = (unsigned short)p;
        } else if (strcmp(argv[i], "--no-video") == 0) {
            want_video = 0;
        } else if (strcmp(argv[i], "--no-audio") == 0) {
            want_audio = 0;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            int rc = ice_config_parse_arg(&g_ice, argc, argv, &i);
            if (rc < 0) return 1;
            if (rc == 0) {
                fprintf(stderr, "未知参数: %s\n", argv[i]);
                usage(argv[0]);
                return 1;
            }
        }
    }

    if (g_width <= 0 || g_height <= 0 || g_fps <= 0) {
        fprintf(stderr, "宽度/高度/帧率必须为正数\n");
        return 1;
    }
    if (ice_config_validate(&g_ice) < 0) return 1;

    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);
    clock_init();

    rtcInitLogger(RTC_LOG_WARNING, NULL);
    ice_config_print(&g_ice, "[ice] ");

    g_have_video = want_video && probe_video();
    g_have_audio = want_audio && probe_audio();
    if (!g_have_video)
        printf("[probe] 没有可用的视频设备（%s）：%s\n", g_video_dev,
               want_video ? "将只发送音频" : "已通过 --no-video 禁用");
    if (!g_have_audio)
        printf("[probe] 没有可用的音频设备（%s）：%s\n", g_audio_dev,
               want_audio ? "将只发送视频" : "已通过 --no-audio 禁用");
    if (!g_have_video && !g_have_audio) {
        fprintf(stderr, "没有音视频设备可用，退出\n");
        return 1;
    }

    rtcWsServerConfiguration wscfg;
    memset(&wscfg, 0, sizeof wscfg);
    wscfg.port = port;
    wscfg.enableTls = false;

    g_ws_server = rtcCreateWebSocketServer(&wscfg, on_ws_client);
    if (g_ws_server < 0) {
        fprintf(stderr, "rtcCreateWebSocketServer failed: %d\n", g_ws_server);
        return 1;
    }

    printf("信令服务器: ws://0.0.0.0:%d\n", rtcGetWebSocketServerPort(g_ws_server));
    printf("浏览器打开 media.html 后开始接收音视频\n");
    printf("Ctrl-C 退出\n");

    while (g_running) sleep(1);

    printf("\nshutting down...\n");
    join_media_threads();
    if (g_pc >= 0) rtcDeletePeerConnection(g_pc);
    /* 置空，避免下面删除 WebSocket Server 时 closed 回调再次引用已删除的 pc */
    g_pc = -1;
    g_video_track = -1;
    g_audio_track = -1;
    g_ws = -1;
    rtcDeleteWebSocketServer(g_ws_server);
    rtcCleanup();
    return 0;
}
