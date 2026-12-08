/*
 * PreInvocation 原生 C 守卫（零第三方依赖，仅链接 libSystem）。
 * 精准拦截 Antigravity 重启后对旧会话的自动唤醒，并通过 DeleteAgentMessage 清理待处理系统消息防止死循环。
 *
 * 编译命令：
 *   clang -O2 -Wall -Wextra -Werror -isysroot /Library/Developer/CommandLineTools/SDKs/MacOSX.sdk guard.c -o guard
 */

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

#define TAIL_READ_BYTES 16384
#define MAX_LOG_BYTES (200 * 1024)
#define MAX_WAKEUP_IDS 32

static const char *RESTART_PHRASE_A = "All your background tasks have been stopped due to";
static const char *RESTART_PHRASE_B = "Interrupted subagents are being resumed automatically";
static const char *TERMINATE_JSON =
    "{\"injectSteps\":[{\"errorMessage\":{\"userMessage\":"
    "\"已拦截服务重启触发的后台任务自动唤醒（Restart Wakeup Guard，未消耗配额）。\"}}],"
    "\"terminationBehavior\":\"terminate\"}";

/* ---------------- 动态字符串缓冲 ---------------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} buf_t;

static void buf_init(buf_t *b) {
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void buf_free(buf_t *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static bool buf_reserve(buf_t *b, size_t need) {
    if (need <= b->cap) return true;
    size_t ncap = b->cap ? b->cap * 2 : 1024;
    while (ncap < need) ncap *= 2;
    char *p = (char *)realloc(b->data, ncap);
    if (!p) return false;
    b->data = p;
    b->cap = ncap;
    return true;
}

static bool buf_append(buf_t *b, const char *s, size_t n) {
    if (!buf_reserve(b, b->len + n + 1)) return false;
    if (n > 0) memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
    return true;
}

static bool buf_append_char(buf_t *b, char c) {
    return buf_append(b, &c, 1);
}

static bool buf_append_json_str(buf_t *b, const char *s) {
    if (!buf_append_char(b, '"')) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        unsigned char c = *p;
        if (c == '"') {
            if (!buf_append(b, "\\\"", 2)) return false;
        } else if (c == '\\') {
            if (!buf_append(b, "\\\\", 2)) return false;
        } else if (c == '\b') {
            if (!buf_append(b, "\\b", 2)) return false;
        } else if (c == '\f') {
            if (!buf_append(b, "\\f", 2)) return false;
        } else if (c == '\n') {
            if (!buf_append(b, "\\n", 2)) return false;
        } else if (c == '\r') {
            if (!buf_append(b, "\\r", 2)) return false;
        } else if (c == '\t') {
            if (!buf_append(b, "\\t", 2)) return false;
        } else if (c < 0x20) {
            char esc[7];
            snprintf(esc, sizeof(esc), "\\u%04x", c);
            if (!buf_append(b, esc, 6)) return false;
        } else {
            if (!buf_append_char(b, (char)c)) return false;
        }
    }
    return buf_append_char(b, '"');
}

/* ---------------- 轻量严格 JSON 解析器 ---------------- */

typedef struct {
    const char *p;
    const char *end;
} jcur_t;

static void jskip_ws(jcur_t *c) {
    while (c->p < c->end) {
        char ch = *c->p;
        if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') {
            c->p++;
        } else {
            break;
        }
    }
}

static void append_utf8(buf_t *out, uint32_t cp) {
    char tmp[4];
    if (cp <= 0x7F) {
        tmp[0] = (char)cp;
        buf_append(out, tmp, 1);
    } else if (cp <= 0x7FF) {
        tmp[0] = (char)(0xC0 | (cp >> 6));
        tmp[1] = (char)(0x80 | (cp & 0x3F));
        buf_append(out, tmp, 2);
    } else if (cp <= 0xFFFF) {
        tmp[0] = (char)(0xE0 | (cp >> 12));
        tmp[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[2] = (char)(0x80 | (cp & 0x3F));
        buf_append(out, tmp, 3);
    } else if (cp <= 0x10FFFF) {
        tmp[0] = (char)(0xF0 | (cp >> 18));
        tmp[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        tmp[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        tmp[3] = (char)(0x80 | (cp & 0x3F));
        buf_append(out, tmp, 4);
    }
}

static bool parse_hex4(const char *p, uint32_t *out) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        unsigned char c = (unsigned char)p[i];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (uint32_t)(c - 'A' + 10);
        else return false;
    }
    *out = v;
    return true;
}

static bool jparse_string(jcur_t *c, buf_t *out) {
    jskip_ws(c);
    if (c->p >= c->end || *c->p != '"') return false;
    c->p++;
    if (out) out->len = 0;
    while (c->p < c->end) {
        char ch = *c->p++;
        if (ch == '"') {
            if (out && !out->data) buf_append(out, "", 0);
            return true;
        }
        if ((unsigned char)ch < 0x20) return false;
        if (ch == '\\') {
            if (c->p >= c->end) return false;
            char esc = *c->p++;
            char rep = 0;
            switch (esc) {
                case '"': rep = '"'; break;
                case '\\': rep = '\\'; break;
                case '/': rep = '/'; break;
                case 'b': rep = '\b'; break;
                case 'f': rep = '\f'; break;
                case 'n': rep = '\n'; break;
                case 'r': rep = '\r'; break;
                case 't': rep = '\t'; break;
                case 'u': {
                    if (c->end - c->p < 4) return false;
                    uint32_t cp = 0;
                    if (!parse_hex4(c->p, &cp)) return false;
                    c->p += 4;
                    if (cp >= 0xD800 && cp <= 0xDBFF && c->end - c->p >= 6 &&
                        c->p[0] == '\\' && c->p[1] == 'u') {
                        uint32_t lo = 0;
                        if (parse_hex4(c->p + 2, &lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                            cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                            c->p += 6;
                        }
                    }
                    if (out) append_utf8(out, cp);
                    continue;
                }
                default:
                    return false;
            }
            if (out && !buf_append_char(out, rep)) return false;
        } else {
            if (out && !buf_append_char(out, ch)) return false;
        }
    }
    return false;
}

static bool jparse_int(jcur_t *c, long long *out) {
    jskip_ws(c);
    if (c->p >= c->end) return false;
    const char *start = c->p;
    if (*c->p == '-') c->p++;
    if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return false;
    while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
    if (c->p < c->end && (*c->p == '.' || *c->p == 'e' || *c->p == 'E')) {
        return false;
    }
    char tmp[32];
    size_t n = (size_t)(c->p - start);
    if (n >= sizeof(tmp)) return false;
    memcpy(tmp, start, n);
    tmp[n] = '\0';
    *out = strtoll(tmp, NULL, 10);
    return true;
}

static bool jskip_value(jcur_t *c) {
    jskip_ws(c);
    if (c->p >= c->end) return false;
    char ch = *c->p;
    if (ch == '"') {
        return jparse_string(c, NULL);
    }
    if (ch == '{') {
        c->p++;
        jskip_ws(c);
        if (c->p < c->end && *c->p == '}') {
            c->p++;
            return true;
        }
        buf_t k;
        buf_init(&k);
        while (1) {
            if (!jparse_string(c, &k)) {
                buf_free(&k);
                return false;
            }
            jskip_ws(c);
            if (c->p >= c->end || *c->p != ':') {
                buf_free(&k);
                return false;
            }
            c->p++;
            if (!jskip_value(c)) {
                buf_free(&k);
                return false;
            }
            jskip_ws(c);
            if (c->p >= c->end) {
                buf_free(&k);
                return false;
            }
            if (*c->p == '}') {
                c->p++;
                buf_free(&k);
                return true;
            }
            if (*c->p != ',') {
                buf_free(&k);
                return false;
            }
            c->p++;
        }
    }
    if (ch == '[') {
        c->p++;
        jskip_ws(c);
        if (c->p < c->end && *c->p == ']') {
            c->p++;
            return true;
        }
        while (1) {
            if (!jskip_value(c)) return false;
            jskip_ws(c);
            if (c->p >= c->end) return false;
            if (*c->p == ']') {
                c->p++;
                return true;
            }
            if (*c->p != ',') return false;
            c->p++;
        }
    }
    if (c->end - c->p >= 4 && memcmp(c->p, "true", 4) == 0) {
        c->p += 4;
        return true;
    }
    if (c->end - c->p >= 5 && memcmp(c->p, "false", 5) == 0) {
        c->p += 5;
        return true;
    }
    if (c->end - c->p >= 4 && memcmp(c->p, "null", 4) == 0) {
        c->p += 4;
        return true;
    }
    if (ch == '-' || isdigit((unsigned char)ch)) {
        if (*c->p == '-') c->p++;
        if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return false;
        while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
        if (c->p < c->end && *c->p == '.') {
            c->p++;
            if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return false;
            while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
        }
        if (c->p < c->end && (*c->p == 'e' || *c->p == 'E')) {
            c->p++;
            if (c->p < c->end && (*c->p == '+' || *c->p == '-')) c->p++;
            if (c->p >= c->end || !isdigit((unsigned char)*c->p)) return false;
            while (c->p < c->end && isdigit((unsigned char)*c->p)) c->p++;
        }
        return true;
    }
    return false;
}

typedef bool (*jobj_cb_t)(const char *key, jcur_t *val, void *ctx);

static bool jwalk_object(jcur_t *c, jobj_cb_t cb, void *ctx) {
    jskip_ws(c);
    if (c->p >= c->end || *c->p != '{') return false;
    c->p++;
    jskip_ws(c);
    if (c->p < c->end && *c->p == '}') {
        c->p++;
        return true;
    }
    buf_t key;
    buf_init(&key);
    while (1) {
        if (!jparse_string(c, &key)) {
            buf_free(&key);
            return false;
        }
        jskip_ws(c);
        if (c->p >= c->end || *c->p != ':') {
            buf_free(&key);
            return false;
        }
        c->p++;
        jskip_ws(c);
        const char *val_before = c->p;
        if (!cb(key.data ? key.data : "", c, ctx)) {
            buf_free(&key);
            return false;
        }
        if (c->p == val_before) {
            if (!jskip_value(c)) {
                buf_free(&key);
                return false;
            }
        }
        jskip_ws(c);
        if (c->p >= c->end) {
            buf_free(&key);
            return false;
        }
        if (*c->p == '}') {
            c->p++;
            buf_free(&key);
            return true;
        }
        if (*c->p != ',') {
            buf_free(&key);
            return false;
        }
        c->p++;
    }
}

typedef bool (*jarr_cb_t)(jcur_t *elem, void *ctx);

static bool jwalk_array(jcur_t *c, jarr_cb_t cb, void *ctx) {
    jskip_ws(c);
    if (c->p >= c->end || *c->p != '[') return false;
    c->p++;
    jskip_ws(c);
    if (c->p < c->end && *c->p == ']') {
        c->p++;
        return true;
    }
    while (1) {
        jskip_ws(c);
        const char *before = c->p;
        if (!cb(c, ctx)) return false;
        if (c->p == before) {
            if (!jskip_value(c)) return false;
        }
        jskip_ws(c);
        if (c->p >= c->end) return false;
        if (*c->p == ']') {
            c->p++;
            return true;
        }
        if (*c->p != ',') return false;
        c->p++;
    }
}

/* ---------------- 工具函数：路径、日志、数据解析 ---------------- */

static void expand_home(const char *path, char *out, size_t out_sz) {
    if (!path || !path[0]) {
        out[0] = '\0';
        return;
    }
    if (path[0] == '~' && (path[1] == '/' || path[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home) {
            snprintf(out, out_sz, "%s%s", home, path + 1);
            return;
        }
    }
    snprintf(out, out_sz, "%s", path);
}

static void mkdir_p(const char *dir) {
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", dir);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static const char *resolve_log_path(char *buf, size_t sz) {
    const char *override = getenv("RESTART_WAKEUP_GUARD_LOG");
    if (override && override[0]) {
        expand_home(override, buf, sz);
    } else {
        expand_home("~/.gemini/antigravity/plugin_data/restart-wakeup-guard/guard.log", buf, sz);
    }
    return buf;
}

static void append_log_line(const char *cid, long long steps, const char *hit,
                            const char *action, const char *detail) {
    char log_path[1024];
    resolve_log_path(log_path, sizeof(log_path));
    char dir[1024];
    snprintf(dir, sizeof(dir), "%s", log_path);
    char *slash = strrchr(dir, '/');
    if (slash) {
        *slash = '\0';
        mkdir_p(dir);
    }

    struct stat st;
    if (stat(log_path, &st) == 0 && st.st_size > MAX_LOG_BYTES) {
        char old_path[1040];
        snprintf(old_path, sizeof(old_path), "%s.old", log_path);
        rename(log_path, old_path);
    }

    FILE *fp = fopen(log_path, "a");
    if (!fp) return;

    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char ts[32];
    strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%S", &tmv);

    char cid8[9];
    snprintf(cid8, sizeof(cid8), "%.8s", cid ? cid : "");

    buf_t line;
    buf_init(&line);
    buf_append(&line, "{\"ts\":", 6);
    buf_append_json_str(&line, ts);
    buf_append(&line, ",\"cid\":", 7);
    buf_append_json_str(&line, cid8);
    char sbuf[48];
    snprintf(sbuf, sizeof(sbuf), ",\"steps\":%lld,\"hit\":", steps);
    buf_append(&line, sbuf, strlen(sbuf));
    buf_append_json_str(&line, hit);
    buf_append(&line, ",\"action\":", 10);
    buf_append_json_str(&line, action);
    if (detail && detail[0]) {
        buf_append(&line, ",\"detail\":", 10);
        buf_append_json_str(&line, detail);
    }
    buf_append(&line, "}\n", 2);
    if (line.data) fwrite(line.data, 1, line.len, fp);
    buf_free(&line);
    fclose(fp);
}

/* ---------------- Stdin Payload 解析 ---------------- */

typedef struct {
    long long invocation_num;
    long long initial_num_steps;
    buf_t conversation_id;
    buf_t transcript_path;
} stdin_payload_t;

static bool on_stdin_field(const char *key, jcur_t *val, void *ctx) {
    stdin_payload_t *sp = (stdin_payload_t *)ctx;
    if (strcmp(key, "invocationNum") == 0) {
        return jparse_int(val, &sp->invocation_num);
    }
    if (strcmp(key, "initialNumSteps") == 0) {
        return jparse_int(val, &sp->initial_num_steps);
    }
    if (strcmp(key, "conversationId") == 0) {
        return jparse_string(val, &sp->conversation_id);
    }
    if (strcmp(key, "transcriptPath") == 0) {
        return jparse_string(val, &sp->transcript_path);
    }
    return jskip_value(val);
}

/* ---------------- Transcript 末尾读取 ---------------- */

typedef struct {
    buf_t type;
    buf_t source;
    buf_t content;
} transcript_rec_t;

static bool on_transcript_field(const char *key, jcur_t *val, void *ctx) {
    transcript_rec_t *tr = (transcript_rec_t *)ctx;
    if (strcmp(key, "type") == 0) {
        return jparse_string(val, &tr->type);
    }
    if (strcmp(key, "source") == 0) {
        return jparse_string(val, &tr->source);
    }
    if (strcmp(key, "content") == 0) {
        return jparse_string(val, &tr->content);
    }
    return jskip_value(val);
}

static bool read_last_transcript_record(const char *raw_path, transcript_rec_t *out) {
    if (!raw_path || !raw_path[0]) return false;
    char path[1024];
    expand_home(raw_path, path, sizeof(path));

    FILE *fp = fopen(path, "rb");
    if (!fp) return false;

    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || st.st_size <= 0) {
        fclose(fp);
        return false;
    }

    off_t offset = st.st_size > TAIL_READ_BYTES ? (st.st_size - TAIL_READ_BYTES) : 0;
    if (offset > 0 && fseeko(fp, offset, SEEK_SET) != 0) {
        fclose(fp);
        return false;
    }

    size_t to_read = (size_t)(st.st_size - offset);
    char *raw = (char *)malloc(to_read + 1);
    if (!raw) {
        fclose(fp);
        return false;
    }
    size_t nread = fread(raw, 1, to_read, fp);
    fclose(fp);
    raw[nread] = '\0';

    /* 收集行边界 */
    size_t cap = 64, nlines = 0;
    const char **starts = (const char **)malloc(cap * sizeof(char *));
    size_t *lens = (size_t *)malloc(cap * sizeof(size_t));
    if (!starts || !lens) {
        free(starts);
        free(lens);
        free(raw);
        return false;
    }

    size_t pos = 0;
    while (pos < nread) {
        size_t nl = pos;
        while (nl < nread && raw[nl] != '\n') nl++;
        size_t s = pos, e = nl;
        while (s < e && (raw[s] == ' ' || raw[s] == '\t' || raw[s] == '\r')) s++;
        while (e > s && (raw[e - 1] == ' ' || raw[e - 1] == '\t' || raw[e - 1] == '\r')) e--;
        if (e > s) {
            if (nlines == cap) {
                cap *= 2;
                const char **ns = (const char **)realloc((void *)starts, cap * sizeof(char *));
                size_t *nlens = (size_t *)realloc(lens, cap * sizeof(size_t));
                if (!ns || !nlens) {
                    free(ns ? (void *)ns : (void *)starts);
                    free(nlens ? nlens : lens);
                    free(raw);
                    return false;
                }
                starts = ns;
                lens = nlens;
            }
            starts[nlines] = raw + s;
            lens[nlines] = e - s;
            nlines++;
        }
        pos = nl + 1;
    }

    size_t first_valid = (offset > 0 && nlines > 1) ? 1 : 0;
    bool found = false;
    for (size_t i = nlines; i > first_valid; i--) {
        size_t idx = i - 1;
        jcur_t cur = {starts[idx], starts[idx] + lens[idx]};
        out->type.len = 0;
        out->source.len = 0;
        out->content.len = 0;
        if (jwalk_object(&cur, on_transcript_field, out)) {
            jskip_ws(&cur);
            if (cur.p == cur.end) {
                found = true;
                break;
            }
        }
    }

    free((void *)starts);
    free(lens);
    free(raw);
    return found;
}

/* ---------------- Hub 发现 ---------------- */

typedef struct {
    long long http_port;
    buf_t csrf_token;
} hub_cfg_t;

static bool on_hub_field(const char *key, jcur_t *val, void *ctx) {
    hub_cfg_t *h = (hub_cfg_t *)ctx;
    if (strcmp(key, "httpPort") == 0) {
        return jparse_int(val, &h->http_port);
    }
    if (strcmp(key, "csrfToken") == 0) {
        return jparse_string(val, &h->csrf_token);
    }
    return jskip_value(val);
}

static bool load_hub_connection(int *port_out, buf_t *csrf_out) {
    char dir_path[1024];
    const char *override_dir = getenv("RESTART_WAKEUP_GUARD_DAEMON_DIR");
    if (override_dir && override_dir[0]) {
        expand_home(override_dir, dir_path, sizeof(dir_path));
    } else {
        expand_home("~/.gemini/antigravity/daemon", dir_path, sizeof(dir_path));
    }

    DIR *d = opendir(dir_path);
    if (!d) return false;

    char newest_path[1024] = {0};
    double newest_mtime = -1.0;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        size_t n = strlen(ent->d_name);
        if (strncmp(ent->d_name, "hub_", 4) != 0) continue;
        if (n < 9 || strcmp(ent->d_name + n - 5, ".json") != 0) continue;

        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", dir_path, ent->d_name);
        struct stat st;
        if (stat(full, &st) == 0 && S_ISREG(st.st_mode)) {
            double mt = (double)st.st_mtimespec.tv_sec +
                        (double)st.st_mtimespec.tv_nsec * 1e-9;
            if (mt > newest_mtime) {
                newest_mtime = mt;
                snprintf(newest_path, sizeof(newest_path), "%s", full);
            }
        }
    }
    closedir(d);

    if (!newest_path[0]) return false;

    FILE *fp = fopen(newest_path, "rb");
    if (!fp) return false;
    char buf[8192];
    size_t nr = fread(buf, 1, sizeof(buf) - 1, fp);
    fclose(fp);
    buf[nr] = '\0';

    hub_cfg_t cfg = {0};
    buf_init(&cfg.csrf_token);
    jcur_t cur = {buf, buf + nr};
    bool ok = jwalk_object(&cur, on_hub_field, &cfg) &&
              cfg.http_port > 0 && cfg.http_port <= 65535 &&
              cfg.csrf_token.data && cfg.csrf_token.len > 0;
    if (ok) {
        *port_out = (int)cfg.http_port;
        buf_append(csrf_out, cfg.csrf_token.data, cfg.csrf_token.len);
    }
    buf_free(&cfg.csrf_token);
    return ok;
}

/* ---------------- HTTP/1.1 本地 Socket 客户端（支持 chunked + Connect frame） ---------------- */

static int connect_local(int port, int timeout_ms) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;

    struct timeval tv;
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool send_all(int fd, const char *data, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(fd, data + sent, len - sent, 0);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

typedef struct {
    int fd;
    buf_t raw;
    size_t rpos;
    bool chunked;
    long long content_len;
    bool eof;
    /* chunked decoder state */
    size_t chunk_rem;
    bool chunk_eof;
} http_stream_t;

static void hs_init(http_stream_t *hs, int fd) {
    hs->fd = fd;
    buf_init(&hs->raw);
    hs->rpos = 0;
    hs->chunked = false;
    hs->content_len = -1;
    hs->eof = false;
    hs->chunk_rem = 0;
    hs->chunk_eof = false;
}

static void hs_free(http_stream_t *hs) {
    if (hs->fd >= 0) close(hs->fd);
    hs->fd = -1;
    buf_free(&hs->raw);
}

static bool hs_fill(http_stream_t *hs) {
    if (hs->eof) return false;
    if (hs->rpos > 0) {
        size_t rem = hs->raw.len - hs->rpos;
        if (rem > 0) memmove(hs->raw.data, hs->raw.data + hs->rpos, rem);
        hs->raw.len = rem;
        hs->rpos = 0;
    }
    char tmp[4096];
    ssize_t n = recv(hs->fd, tmp, sizeof(tmp), 0);
    if (n <= 0) {
        if (n < 0 && errno == EINTR) return hs_fill(hs);
        hs->eof = true;
        return false;
    }
    return buf_append(&hs->raw, tmp, (size_t)n);
}

static bool hs_read_headers(http_stream_t *hs, int *status_out) {
    while (1) {
        if (hs->raw.data && hs->raw.len >= 4) {
            for (size_t i = 0; i + 3 < hs->raw.len; i++) {
                if (hs->raw.data[i] == '\r' && hs->raw.data[i + 1] == '\n' &&
                    hs->raw.data[i + 2] == '\r' && hs->raw.data[i + 3] == '\n') {
                    size_t hdr_end = i;
                    hs->raw.data[hdr_end] = '\0';
                    const char *sp = strchr(hs->raw.data, ' ');
                    *status_out = sp ? atoi(sp + 1) : 0;

                    /* 解析关键头字段 */
                    const char *ln = hs->raw.data;
                    while (ln && *ln) {
                        const char *next = strstr(ln, "\r\n");
                        size_t lglen = next ? (size_t)(next - ln) : strlen(ln);
                        if (lglen >= 18 && strncasecmp(ln, "Transfer-Encoding:", 18) == 0) {
                            if (strcasestr(ln, "chunked") != NULL &&
                                (!next || strcasestr(ln, "chunked") < next)) {
                                hs->chunked = true;
                            }
                        } else if (lglen >= 15 && strncasecmp(ln, "Content-Length:", 15) == 0) {
                            hs->content_len = strtoll(ln + 15, NULL, 10);
                        }
                        ln = next ? next + 2 : NULL;
                    }
                    hs->rpos = hdr_end + 4;
                    return *status_out > 0;
                }
            }
        }
        if (!hs_fill(hs)) return false;
        if (hs->raw.len > 65536) return false;
    }
}

static bool hs_read_exact_raw(http_stream_t *hs, char *dst, size_t n) {
    size_t got = 0;
    while (got < n) {
        size_t avail = hs->raw.len - hs->rpos;
        if (avail > 0) {
            size_t take = (n - got) < avail ? (n - got) : avail;
            if (dst) memcpy(dst + got, hs->raw.data + hs->rpos, take);
            hs->rpos += take;
            got += take;
        } else {
            if (!hs_fill(hs)) return false;
        }
    }
    return true;
}

static bool hs_read_line_raw(http_stream_t *hs, buf_t *line) {
    line->len = 0;
    while (1) {
        for (size_t i = hs->rpos; i + 1 < hs->raw.len; i++) {
            if (hs->raw.data[i] == '\r' && hs->raw.data[i + 1] == '\n') {
                buf_append(line, hs->raw.data + hs->rpos, i - hs->rpos);
                hs->rpos = i + 2;
                return true;
            }
        }
        if (!hs_fill(hs)) return false;
        if (hs->raw.len > 65536) return false;
    }
}

static bool hs_read_decoded(http_stream_t *hs, char *dst, size_t n) {
    if (!hs->chunked) {
        return hs_read_exact_raw(hs, dst, n);
    }
    size_t got = 0;
    buf_t line;
    buf_init(&line);
    while (got < n) {
        if (hs->chunk_eof) {
            buf_free(&line);
            return false;
        }
        if (hs->chunk_rem == 0) {
            if (!hs_read_line_raw(hs, &line)) {
                buf_free(&line);
                return false;
            }
            unsigned long clen = strtoul(line.data ? line.data : "0", NULL, 16);
            if (clen == 0) {
                hs->chunk_eof = true;
                buf_free(&line);
                return false;
            }
            hs->chunk_rem = (size_t)clen;
        }
        size_t take = (n - got) < hs->chunk_rem ? (n - got) : hs->chunk_rem;
        if (!hs_read_exact_raw(hs, dst + got, take)) {
            buf_free(&line);
            return false;
        }
        got += take;
        hs->chunk_rem -= take;
        if (hs->chunk_rem == 0) {
            char crlf[2];
            if (!hs_read_exact_raw(hs, crlf, 2)) {
                buf_free(&line);
                return false;
            }
        }
    }
    buf_free(&line);
    return true;
}

static bool hs_read_all_body(http_stream_t *hs, buf_t *out) {
    if (!hs->chunked && hs->content_len >= 0) {
        if (!buf_reserve(out, (size_t)hs->content_len + 1)) return false;
        if (!hs_read_exact_raw(hs, out->data, (size_t)hs->content_len)) return false;
        out->len = (size_t)hs->content_len;
        out->data[out->len] = '\0';
        return true;
    }
    if (!hs->chunked) {
        /* 读到 EOF */
        while (hs->raw.len > hs->rpos || hs_fill(hs)) {
            size_t avail = hs->raw.len - hs->rpos;
            if (avail > 0) {
                if (!buf_append(out, hs->raw.data + hs->rpos, avail)) return false;
                hs->rpos += avail;
            }
        }
        return true;
    }
    buf_t line;
    buf_init(&line);
    while (1) {
        if (!hs_read_line_raw(hs, &line)) {
            buf_free(&line);
            return false;
        }
        unsigned long clen = strtoul(line.data ? line.data : "0", NULL, 16);
        if (clen == 0) break;
        if (!buf_reserve(out, out->len + clen + 1)) {
            buf_free(&line);
            return false;
        }
        if (!hs_read_exact_raw(hs, out->data + out->len, clen)) {
            buf_free(&line);
            return false;
        }
        out->len += clen;
        out->data[out->len] = '\0';
        char crlf[2];
        if (!hs_read_exact_raw(hs, crlf, 2)) {
            buf_free(&line);
            return false;
        }
    }
    buf_free(&line);
    return true;
}

static bool ls_post_unary(int port, const char *csrf, const char *path,
                          const char *body, size_t body_len,
                          int timeout_ms, int *status_out, buf_t *resp_out) {
    int fd = connect_local(port, timeout_ms);
    if (fd < 0) return false;

    buf_t req;
    buf_init(&req);
    char hdr[1024];
    int hlen = snprintf(
        hdr, sizeof(hdr),
        "POST %s HTTP/1.1\r\n"
        "Host: 127.0.0.1:%d\r\n"
        "Connection: close\r\n"
        "Content-Type: application/json\r\n"
        "Connect-Protocol-Version: 1\r\n"
        "x-codeium-csrf-token: %s\r\n"
        "Content-Length: %zu\r\n\r\n",
        path, port, csrf, body_len);
    if (hlen <= 0 || !buf_append(&req, hdr, (size_t)hlen) ||
        !buf_append(&req, body, body_len) ||
        !send_all(fd, req.data, req.len)) {
        buf_free(&req);
        close(fd);
        return false;
    }
    buf_free(&req);

    http_stream_t hs;
    hs_init(&hs, fd);
    bool ok = hs_read_headers(&hs, status_out) && hs_read_all_body(&hs, resp_out);
    hs_free(&hs);
    return ok;
}

static bool ls_stream_first_frame(int port, const char *csrf, const char *path,
                                  const char *json_body, size_t json_len,
                                  int timeout_ms, buf_t *frame_out) {
    int fd = connect_local(port, timeout_ms);
    if (fd < 0) return false;

    uint8_t envelope[5];
    envelope[0] = 0;
    uint32_t blen = (uint32_t)json_len;
    envelope[1] = (uint8_t)((blen >> 24) & 0xFF);
    envelope[2] = (uint8_t)((blen >> 16) & 0xFF);
    envelope[3] = (uint8_t)((blen >> 8) & 0xFF);
    envelope[4] = (uint8_t)(blen & 0xFF);

    buf_t req;
    buf_init(&req);
    char hdr[1024];
    int hlen = snprintf(
        hdr, sizeof(hdr),
        "POST %s HTTP/1.1\r\n"
        "Host: 127.0.0.1:%d\r\n"
        "Content-Type: application/connect+json\r\n"
        "Connect-Protocol-Version: 1\r\n"
        "x-codeium-csrf-token: %s\r\n"
        "Content-Length: %zu\r\n\r\n",
        path, port, csrf, 5 + json_len);
    if (hlen <= 0 || !buf_append(&req, hdr, (size_t)hlen) ||
        !buf_append(&req, (const char *)envelope, 5) ||
        !buf_append(&req, json_body, json_len) ||
        !send_all(fd, req.data, req.len)) {
        buf_free(&req);
        close(fd);
        return false;
    }
    buf_free(&req);

    http_stream_t hs;
    hs_init(&hs, fd);
    int status = 0;
    bool ok = false;
    if (hs_read_headers(&hs, &status) && status >= 200 && status < 300) {
        uint8_t fh[5];
        if (hs_read_decoded(&hs, (char *)fh, 5)) {
            uint32_t flen = ((uint32_t)fh[1] << 24) | ((uint32_t)fh[2] << 16) |
                            ((uint32_t)fh[3] << 8) | (uint32_t)fh[4];
            if (fh[0] == 0 && flen > 0 && flen <= 16 * 1024 * 1024 &&
                buf_reserve(frame_out, flen + 1) &&
                hs_read_decoded(&hs, frame_out->data, flen)) {
                frame_out->len = flen;
                frame_out->data[flen] = '\0';
                ok = true;
            }
        }
    }
    hs_free(&hs);
    return ok;
}

/* ---------------- LS Steps 解析 ---------------- */

typedef struct {
    bool has_last;
    buf_t last_type;
    bool last_sys_matches;
} steps_scan_t;

typedef struct {
    bool found;
    buf_t msg;
} sysmsg_scan_t;

static bool on_sysmsg_field(const char *key, jcur_t *val, void *ctx) {
    sysmsg_scan_t *s = (sysmsg_scan_t *)ctx;
    if (strcmp(key, "message") == 0 || strcmp(key, "systemMessage") == 0) {
        buf_t tmp;
        buf_init(&tmp);
        bool ok = jparse_string(val, &tmp);
        if (ok && tmp.data && strstr(tmp.data, RESTART_PHRASE_A) &&
            strstr(tmp.data, RESTART_PHRASE_B)) {
            s->found = true;
        }
        buf_free(&tmp);
        return ok;
    }
    if (strcmp(key, "agentMessage") == 0) {
        return jwalk_object(val, on_sysmsg_field, ctx);
    }
    if (strcmp(key, "content") == 0) {
        buf_t tmp;
        buf_init(&tmp);
        bool ok = jparse_string(val, &tmp);
        if (ok && tmp.data && strstr(tmp.data, RESTART_PHRASE_A) &&
            strstr(tmp.data, RESTART_PHRASE_B)) {
            s->found = true;
        }
        buf_free(&tmp);
        return ok;
    }
    return jskip_value(val);
}

static bool on_step_field(const char *key, jcur_t *val, void *ctx) {
    steps_scan_t *sc = (steps_scan_t *)ctx;
    if (strcmp(key, "type") == 0) {
        return jparse_string(val, &sc->last_type);
    }
    if (strcmp(key, "systemMessage") == 0) {
        sysmsg_scan_t sm = {false};
        buf_init(&sm.msg);
        bool ok = jwalk_object(val, on_sysmsg_field, &sm);
        if (sm.found) sc->last_sys_matches = true;
        buf_free(&sm.msg);
        return ok;
    }
    return jskip_value(val);
}

static bool on_step_elem(jcur_t *elem, void *ctx) {
    steps_scan_t *sc = (steps_scan_t *)ctx;
    sc->has_last = true;
    sc->last_type.len = 0;
    sc->last_sys_matches = false;
    return jwalk_object(elem, on_step_field, sc);
}

static bool on_steps_resp_field(const char *key, jcur_t *val, void *ctx) {
    if (strcmp(key, "steps") == 0) {
        return jwalk_array(val, on_step_elem, ctx);
    }
    return jskip_value(val);
}

static void check_ls_tail_steps(int port, const char *csrf, const char *conv_id,
                                long long init_steps, steps_scan_t *out) {
    long long offset = init_steps > 0 ? (init_steps - 1) : 0;
    buf_t body;
    buf_init(&body);
    buf_append(&body, "{\"cascadeId\":", 13);
    buf_append_json_str(&body, conv_id);
    char obuf[64];
    snprintf(obuf, sizeof(obuf), ",\"stepOffset\":%lld}", offset);
    buf_append(&body, obuf, strlen(obuf));

    int status = 0;
    buf_t resp;
    buf_init(&resp);
    if (ls_post_unary(port, csrf,
                      "/exa.language_server_pb.LanguageServerService/GetCascadeTrajectorySteps",
                      body.data, body.len, 800, &status, &resp) &&
        status >= 200 && status < 300 && resp.data) {
        jcur_t cur = {resp.data, resp.data + resp.len};
        jwalk_object(&cur, on_steps_resp_field, out);
    }
    buf_free(&resp);
    buf_free(&body);
}

/* ---------------- pendingAgentMessages 解析与删除 ---------------- */

typedef struct {
    int total_pending;
    int wakeup_count;
    char *wakeup_ids[MAX_WAKEUP_IDS];
} pending_scan_t;

typedef struct {
    buf_t id;
    buf_t sender;
    buf_t content;
} agent_msg_t;

static bool on_agent_msg_field(const char *key, jcur_t *val, void *ctx) {
    agent_msg_t *m = (agent_msg_t *)ctx;
    if (strcmp(key, "id") == 0) return jparse_string(val, &m->id);
    if (strcmp(key, "sender") == 0) return jparse_string(val, &m->sender);
    if (strcmp(key, "content") == 0) return jparse_string(val, &m->content);
    return jskip_value(val);
}

static bool on_agent_msg_elem(jcur_t *elem, void *ctx) {
    pending_scan_t *ps = (pending_scan_t *)ctx;
    ps->total_pending++;
    agent_msg_t m;
    buf_init(&m.id);
    buf_init(&m.sender);
    buf_init(&m.content);
    bool ok = jwalk_object(elem, on_agent_msg_field, &m);
    if (ok && m.sender.data && strcmp(m.sender.data, "system") == 0 &&
        m.content.data && strstr(m.content.data, RESTART_PHRASE_A) &&
        strstr(m.content.data, RESTART_PHRASE_B)) {
        if (ps->wakeup_count < MAX_WAKEUP_IDS) {
            const char *id_str = (m.id.data && m.id.len > 0) ? m.id.data : "";
            ps->wakeup_ids[ps->wakeup_count++] = strdup(id_str);
        }
    }
    buf_free(&m.id);
    buf_free(&m.sender);
    buf_free(&m.content);
    return ok;
}

static bool on_pending_upd_field(const char *key, jcur_t *val, void *ctx) {
    if (strcmp(key, "pendingAgentMessages") == 0) {
        return jwalk_array(val, on_agent_msg_elem, ctx);
    }
    return jskip_value(val);
}

static bool on_update_field(const char *key, jcur_t *val, void *ctx) {
    if (strcmp(key, "pendingAgentMessagesUpdate") == 0) {
        return jwalk_object(val, on_pending_upd_field, ctx);
    }
    return jskip_value(val);
}

static bool on_stream_root_field(const char *key, jcur_t *val, void *ctx) {
    if (strcmp(key, "update") == 0) {
        return jwalk_object(val, on_update_field, ctx);
    }
    return jskip_value(val);
}

static void fetch_pending_wakeup_msgs(int port, const char *csrf, const char *conv_id,
                                      pending_scan_t *out) {
    buf_t body;
    buf_init(&body);
    buf_append(&body, "{\"conversationId\":", 18);
    buf_append_json_str(&body, conv_id);
    char sub[128];
    snprintf(sub, sizeof(sub), "restart-wakeup-guard-%d", (int)getpid());
    buf_append(&body, ",\"subscriberId\":", 16);
    buf_append_json_str(&body, sub);
    const char *rest =
        ",\"trajectoryVerbosity\":\"CLIENT_TRAJECTORY_VERBOSITY_PROD_UI\","
        "\"initialStepsPageBounds\":{\"startIndex\":0,\"endIndexExclusive\":0},"
        "\"initialGeneratorMetadatasPageBounds\":{\"startIndex\":0,\"endIndexExclusive\":0},"
        "\"initialExecutorMetadatasPageBounds\":{\"startIndex\":0,\"endIndexExclusive\":0}}";
    buf_append(&body, rest, strlen(rest));

    buf_t frame;
    buf_init(&frame);
    if (ls_stream_first_frame(
            port, csrf,
            "/exa.language_server_pb.LanguageServerService/StreamAgentStateUpdates",
            body.data, body.len, 1500, &frame) &&
        frame.data) {
        jcur_t cur = {frame.data, frame.data + frame.len};
        jwalk_object(&cur, on_stream_root_field, out);
    }
    buf_free(&frame);
    buf_free(&body);
}

static bool delete_agent_message(int port, const char *csrf, const char *conv_id,
                                 const char *msg_id) {
    if (!msg_id || !msg_id[0]) return false;
    buf_t body;
    buf_init(&body);
    buf_append(&body, "{\"recipient\":", 13);
    buf_append_json_str(&body, conv_id);
    buf_append(&body, ",\"messageId\":", 13);
    buf_append_json_str(&body, msg_id);
    buf_append_char(&body, '}');

    int status = 0;
    buf_t resp;
    buf_init(&resp);
    bool ok = ls_post_unary(
                  port, csrf,
                  "/exa.language_server_pb.LanguageServerService/DeleteAgentMessage",
                  body.data, body.len, 1000, &status, &resp) &&
              status >= 200 && status < 300;
    buf_free(&resp);
    buf_free(&body);
    return ok;
}

/* ---------------- 主流程 ---------------- */

int main(void) {
    char stack_in[16384];
    buf_t heap_in;
    buf_init(&heap_in);

    size_t n = fread(stack_in, 1, sizeof(stack_in) - 1, stdin);
    const char *in_ptr = stack_in;
    size_t in_len = n;
    if (n == sizeof(stack_in) - 1) {
        buf_append(&heap_in, stack_in, n);
        char chunk[8192];
        size_t m;
        while ((m = fread(chunk, 1, sizeof(chunk), stdin)) > 0) {
            buf_append(&heap_in, chunk, m);
        }
        in_ptr = heap_in.data;
        in_len = heap_in.len;
    }

    if (in_len == 0) {
        puts("{}");
        buf_free(&heap_in);
        return 0;
    }

    stdin_payload_t sp;
    sp.invocation_num = -1;
    sp.initial_num_steps = -1;
    buf_init(&sp.conversation_id);
    buf_init(&sp.transcript_path);

    jcur_t scur = {in_ptr, in_ptr + in_len};
    if (!jwalk_object(&scur, on_stdin_field, &sp) || sp.invocation_num != 0) {
        puts("{}");
        buf_free(&sp.conversation_id);
        buf_free(&sp.transcript_path);
        buf_free(&heap_in);
        return 0;
    }
    buf_free(&heap_in);

    /* 快路 2：正常用户发言直接放行，零网络、零日志写入 */
    transcript_rec_t last_rec;
    buf_init(&last_rec.type);
    buf_init(&last_rec.source);
    buf_init(&last_rec.content);
    bool has_rec = read_last_transcript_record(
        sp.transcript_path.data ? sp.transcript_path.data : "", &last_rec);

    if (has_rec && last_rec.type.data && strcmp(last_rec.type.data, "USER_INPUT") == 0) {
        puts("{}");
        buf_free(&last_rec.type);
        buf_free(&last_rec.source);
        buf_free(&last_rec.content);
        buf_free(&sp.conversation_id);
        buf_free(&sp.transcript_path);
        return 0;
    }

    int port = 0;
    buf_t csrf;
    buf_init(&csrf);
    const char *conv_id = sp.conversation_id.data ? sp.conversation_id.data : "";

    steps_scan_t ls_tail;
    ls_tail.has_last = false;
    buf_init(&ls_tail.last_type);
    ls_tail.last_sys_matches = false;

    if (load_hub_connection(&port, &csrf) && conv_id[0]) {
        check_ls_tail_steps(port, csrf.data, conv_id, sp.initial_num_steps, &ls_tail);
        if (ls_tail.has_last && ls_tail.last_type.data &&
            strcmp(ls_tail.last_type.data, "CORTEX_STEP_TYPE_USER_INPUT") == 0) {
            puts("{}");
            buf_free(&ls_tail.last_type);
            buf_free(&csrf);
            buf_free(&last_rec.type);
            buf_free(&last_rec.source);
            buf_free(&last_rec.content);
            buf_free(&sp.conversation_id);
            buf_free(&sp.transcript_path);
            return 0;
        }

        pending_scan_t ps = {0};
        fetch_pending_wakeup_msgs(port, csrf.data, conv_id, &ps);
        if (ps.wakeup_count > 0) {
            bool all_deleted = true;
            for (int i = 0; i < ps.wakeup_count; i++) {
                if (!delete_agent_message(port, csrf.data, conv_id, ps.wakeup_ids[i])) {
                    all_deleted = false;
                }
            }
            const char *first_id = ps.wakeup_ids[0] ? ps.wakeup_ids[0] : "";
            append_log_line(
                conv_id, sp.initial_num_steps, "pending_restart_wakeup",
                all_deleted ? "terminate" : "fail_open_delete_failed", first_id);
            for (int i = 0; i < ps.wakeup_count; i++) free(ps.wakeup_ids[i]);
            puts(all_deleted ? TERMINATE_JSON : "{}");

            buf_free(&ls_tail.last_type);
            buf_free(&csrf);
            buf_free(&last_rec.type);
            buf_free(&last_rec.source);
            buf_free(&last_rec.content);
            buf_free(&sp.conversation_id);
            buf_free(&sp.transcript_path);
            return 0;
        }
    }

    bool hit_explicit =
        (has_rec && last_rec.source.data && strcmp(last_rec.source.data, "SYSTEM") == 0 &&
         last_rec.type.data && strcmp(last_rec.type.data, "SYSTEM_MESSAGE") == 0 &&
         last_rec.content.data && strstr(last_rec.content.data, RESTART_PHRASE_A) &&
         strstr(last_rec.content.data, RESTART_PHRASE_B)) ||
        (ls_tail.has_last && ls_tail.last_type.data &&
         strcmp(ls_tail.last_type.data, "CORTEX_STEP_TYPE_SYSTEM_MESSAGE") == 0 &&
         ls_tail.last_sys_matches);

    if (hit_explicit) {
        append_log_line(conv_id, sp.initial_num_steps, "explicit_notice", "terminate", NULL);
        puts(TERMINATE_JSON);
    } else {
        puts("{}");
    }

    buf_free(&ls_tail.last_type);
    buf_free(&csrf);
    buf_free(&last_rec.type);
    buf_free(&last_rec.source);
    buf_free(&last_rec.content);
    buf_free(&sp.conversation_id);
    buf_free(&sp.transcript_path);
    return 0;
}
