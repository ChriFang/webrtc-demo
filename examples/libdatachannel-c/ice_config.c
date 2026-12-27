#define _POSIX_C_SOURCE 200809L

#include "ice_config.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define DEFAULT_STUN_URL "stun:stun.l.google.com:19302"
#define DEFAULT_TURN_HOST "127.0.0.1"
#define DEFAULT_TURN_PORT 3478
#define DEFAULT_TURN_USER "webrtc"
#define DEFAULT_TURN_PASSWORD "webrtc-turn-demo"

static int parse_bool(const char *value, int *out) {
    if (!value) return 0;
    if (strcasecmp(value, "1") == 0 || strcasecmp(value, "true") == 0 ||
        strcasecmp(value, "yes") == 0 || strcasecmp(value, "on") == 0) {
        *out = 1;
        return 1;
    }
    if (strcasecmp(value, "0") == 0 || strcasecmp(value, "false") == 0 ||
        strcasecmp(value, "no") == 0 || strcasecmp(value, "off") == 0) {
        *out = 0;
        return 1;
    }
    return 0;
}

static int parse_port(const char *text, unsigned short *out) {
    if (!text || !text[0]) return 0;
    errno = 0;
    char *end = NULL;
    long value = strtol(text, &end, 10);
    if (errno || !end || *end != '\0' || value <= 0 || value > 65535) return 0;
    *out = (unsigned short)value;
    return 1;
}

static void copy_env(char *dst, size_t dst_size, const char *name) {
    const char *value = getenv(name);
    if (!value || !value[0]) return;
    if (strlen(value) >= dst_size) {
        fprintf(stderr, "[ice] 环境变量 %s 太长，已忽略\n", name);
        return;
    }
    memcpy(dst, value, strlen(value) + 1);
}

/* 把参数复制到定长缓冲区；太长时报错。 */
static int copy_arg(char *dst, size_t dst_size, const char *value, const char *option) {
    if (strlen(value) >= dst_size) {
        fprintf(stderr, "[ice] %s 的值太长（最多 %zu 字节）\n", option, dst_size - 1);
        return -1;
    }
    memcpy(dst, value, strlen(value) + 1);
    return 0;
}

void ice_config_init(IceConfig *cfg) {
    if (!cfg) return;
    memset(cfg, 0, sizeof *cfg);
    snprintf(cfg->stun_url, sizeof cfg->stun_url, "%s", DEFAULT_STUN_URL);
    snprintf(cfg->turn_host, sizeof cfg->turn_host, "%s", DEFAULT_TURN_HOST);
    cfg->turn_port = DEFAULT_TURN_PORT;
    snprintf(cfg->turn_user, sizeof cfg->turn_user, "%s", DEFAULT_TURN_USER);
    snprintf(cfg->turn_password, sizeof cfg->turn_password, "%s", DEFAULT_TURN_PASSWORD);
    cfg->turn_enabled = 1;
    cfg->force_relay = 0;

    /* 环境变量优先于内置默认值，命令行参数又优先于环境变量。 */
    copy_env(cfg->stun_url, sizeof cfg->stun_url, "STUN_URL");
    copy_env(cfg->turn_host, sizeof cfg->turn_host, "TURN_HOST");
    copy_env(cfg->turn_user, sizeof cfg->turn_user, "TURN_USER");
    copy_env(cfg->turn_password, sizeof cfg->turn_password, "TURN_PASSWORD");

    const char *value = getenv("TURN_PORT");
    unsigned short port = 0;
    if (value && value[0]) {
        if (parse_port(value, &port))
            cfg->turn_port = port;
        else
            fprintf(stderr, "[ice] TURN_PORT=%s 无效，使用 %u\n", value, cfg->turn_port);
    }

    value = getenv("TURN_ENABLED");
    if (value && value[0]) {
        int enabled = cfg->turn_enabled;
        if (parse_bool(value, &enabled))
            cfg->turn_enabled = enabled;
        else
            fprintf(stderr, "[ice] TURN_ENABLED=%s 无效，保持启用\n", value);
    }

    value = getenv("FORCE_RELAY");
    if (value && value[0]) {
        int relay = cfg->force_relay;
        if (parse_bool(value, &relay))
            cfg->force_relay = relay;
        else
            fprintf(stderr, "[ice] FORCE_RELAY=%s 无效，保持不使用\n", value);
    }
}

int ice_config_parse_arg(IceConfig *cfg, int argc, char **argv, int *index) {
    if (!cfg || !argv || !index || *index < 0 || *index >= argc) return 0;
    const char *arg = argv[*index];

    if (strcmp(arg, "--no-turn") == 0) {
        cfg->turn_enabled = 0;
        return 1;
    }
    if (strcmp(arg, "--turn") == 0) {
        cfg->turn_enabled = 1;
        return 1;
    }
    if (strcmp(arg, "--force-relay") == 0) {
        cfg->force_relay = 1;
        return 1;
    }

    const char *option = NULL;
    char *dst = NULL;
    size_t dst_size = 0;
    if (strcmp(arg, "--stun") == 0) {
        option = arg;
        dst = cfg->stun_url;
        dst_size = sizeof cfg->stun_url;
    } else if (strcmp(arg, "--turn-host") == 0) {
        option = arg;
        dst = cfg->turn_host;
        dst_size = sizeof cfg->turn_host;
    } else if (strcmp(arg, "--turn-user") == 0) {
        option = arg;
        dst = cfg->turn_user;
        dst_size = sizeof cfg->turn_user;
    } else if (strcmp(arg, "--turn-password") == 0) {
        option = arg;
        dst = cfg->turn_password;
        dst_size = sizeof cfg->turn_password;
    } else if (strcmp(arg, "--turn-port") == 0) {
        if (*index + 1 >= argc) {
            fprintf(stderr, "[ice] %s 需要一个端口号\n", arg);
            return -1;
        }
        const char *value = argv[++(*index)];
        unsigned short port = 0;
        if (!parse_port(value, &port)) {
            fprintf(stderr, "[ice] %s 的端口值无效: %s\n", arg, value);
            return -1;
        }
        cfg->turn_port = port;
        return 1;
    } else {
        return 0;
    }

    if (*index + 1 >= argc) {
        fprintf(stderr, "[ice] %s 需要一个参数\n", option);
        return -1;
    }
    const char *value = argv[++(*index)];
    if (copy_arg(dst, dst_size, value, option) < 0) return -1;
    return 1;
}

int ice_config_validate(const IceConfig *cfg) {
    if (!cfg) return -1;
    if (cfg->turn_enabled && !cfg->turn_host[0]) {
        fprintf(stderr, "[ice] TURN 主机不能为空\n");
        return -1;
    }
    if (!cfg->stun_url[0] && !cfg->turn_enabled) {
        fprintf(stderr, "[ice] --stun 为空且 TURN 已禁用，没有任何 ICE 服务器\n");
        return -1;
    }
    if (cfg->force_relay && !cfg->turn_enabled) {
        fprintf(stderr, "[ice] --force-relay 必须与 TURN 一起使用\n");
        return -1;
    }
    return 0;
}

/* RFC 3986 百分号编码，避免用户名/密码里的 @ : ? 破坏 URL。 */
static int url_encode(const char *src, char *dst, size_t dst_size) {
    static const char hex[] = "0123456789ABCDEF";
    size_t used = 0;
    for (const unsigned char *p = (const unsigned char *)src; *p; ++p) {
        int plain = isalnum(*p) || *p == '-' || *p == '.' || *p == '_' || *p == '~';
        size_t need = plain ? 1u : 3u;
        if (used + need >= dst_size) return -1;
        if (plain) {
            dst[used++] = (char)*p;
        } else {
            dst[used++] = '%';
            dst[used++] = hex[*p >> 4];
            dst[used++] = hex[*p & 0x0f];
        }
    }
    if (used >= dst_size) return -1;
    dst[used] = '\0';
    return 0;
}

int ice_config_make_servers(const IceConfig *cfg, const char **servers, int max_servers,
                            char **turn_url_owner) {
    if (!turn_url_owner) {
        fprintf(stderr, "[ice] ice_config_make_servers 需要 turn_url_owner 来释放 TURN URL\n");
        return -1;
    }
    *turn_url_owner = NULL;
    if (!cfg || !servers || max_servers <= 0) return -1;

    int count = 0;
    if (cfg->stun_url[0]) {
        if (count >= max_servers) {
            fprintf(stderr, "[ice] iceServers 数组太小\n");
            return -1;
        }
        servers[count++] = cfg->stun_url;
    }

    if (!cfg->turn_enabled) return count;

    if (count >= max_servers) {
        fprintf(stderr, "[ice] iceServers 数组太小，放不下 TURN\n");
        return -1;
    }

    char user[sizeof cfg->turn_user * 3 + 1];
    char password[sizeof cfg->turn_password * 3 + 1];
    if (url_encode(cfg->turn_user, user, sizeof user) < 0 ||
        url_encode(cfg->turn_password, password, sizeof password) < 0) {
        fprintf(stderr, "[ice] TURN 用户名或密码编码失败\n");
        return -1;
    }

    char host[sizeof cfg->turn_host + 2];
    if (strchr(cfg->turn_host, ':') && cfg->turn_host[0] != '[')
        snprintf(host, sizeof host, "[%s]", cfg->turn_host);
    else
        snprintf(host, sizeof host, "%s", cfg->turn_host);

    size_t capacity = strlen(user) + strlen(password) + strlen(host) + 96;
    char *url = malloc(capacity);
    if (!url) {
        fprintf(stderr, "[ice] 分配 TURN URL 失败\n");
        return -1;
    }
    int written = snprintf(url, capacity, "turn:%s:%s@%s:%u?transport=udp", user, password,
                           host, (unsigned)cfg->turn_port);
    if (written < 0 || (size_t)written >= capacity) {
        fprintf(stderr, "[ice] 组装 TURN URL 失败\n");
        free(url);
        return -1;
    }

    servers[count++] = url;
    *turn_url_owner = url;
    return count;
}

void ice_config_print(const IceConfig *cfg, const char *prefix) {
    if (!cfg) return;
    if (!prefix) prefix = "";
    if (!cfg->turn_enabled) {
        printf("%sICE: STUN=%s, TURN=off, policy=%s\n", prefix,
               cfg->stun_url[0] ? cfg->stun_url : "(none)",
               cfg->force_relay ? "relay" : "all");
        return;
    }
    printf("%sICE: STUN=%s, TURN=turn:%s@%s:%u?transport=udp, policy=%s\n", prefix,
           cfg->stun_url[0] ? cfg->stun_url : "(none)", cfg->turn_user, cfg->turn_host,
           (unsigned)cfg->turn_port, cfg->force_relay ? "relay" : "all");
}
