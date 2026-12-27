/*
 * ice_config.h —— STUN/TURN 配置辅助
 *
 * pc_server.c 和 pc_media.c 共用：
 *   - 默认 ICE 配置（STUN + 本机 coturn 演示账号）
 *   - 环境变量覆盖（TURN_HOST / TURN_USER / TURN_PASSWORD ...）
 *   - 命令行参数解析（--turn-host / --force-relay ...）
 *   - 生成 libdatachannel C API 需要的 iceServers URL 数组
 *
 * 注意：libdatachannel 的 C API 只接受字符串形式的 ICE server URL，
 *       例如 "turn:webrtc:secret@127.0.0.1:3478?transport=udp"。
 */

#ifndef LIBDATACHANNEL_C_ICE_CONFIG_H
#define LIBDATACHANNEL_C_ICE_CONFIG_H

/* 一个 STUN + 最多一个 TURN，留出余量 */
#define ICE_CONFIG_MAX_SERVERS 4

typedef struct IceConfig {
    char stun_url[256];
    char turn_host[256];
    unsigned short turn_port;
    char turn_user[128];
    char turn_password[256];
    int turn_enabled; /* 1 = 把 TURN 加入 iceServers */
    int force_relay;  /* 1 = iceTransportPolicy=relay，只收集中继候选 */
} IceConfig;

/* 填入默认值，并应用环境变量覆盖。 */
void ice_config_init(IceConfig *cfg);

/*
 * 尝试解析 argv[*index] 这个 ICE 相关选项。
 * 返回 1：已消费该选项（必要时会推进 *index）
 * 返回 0：不是 ICE 选项
 * 返回 -1：参数错误（已打印错误信息）
 */
int ice_config_parse_arg(IceConfig *cfg, int argc, char **argv, int *index);

/* 校验最终配置。返回 0 成功，-1 失败（已打印错误信息）。 */
int ice_config_validate(const IceConfig *cfg);

/*
 * 组装 rtcConfiguration.iceServers。
 * 成功返回服务器数量；*turn_url_owner 必须由调用方 free()（不能传 NULL）。
 * 失败返回 -1（已打印错误信息）。
 */
int ice_config_make_servers(const IceConfig *cfg, const char **servers, int max_servers,
                            char **turn_url_owner);

/* 打印当前 ICE 配置（不打印密码）。 */
void ice_config_print(const IceConfig *cfg, const char *prefix);

#endif /* LIBDATACHANNEL_C_ICE_CONFIG_H */
