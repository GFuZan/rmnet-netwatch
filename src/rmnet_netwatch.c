/*
 * rmnet_netwatch.c —— rmnet-netwatch v2 的唯一实现（C）
 *
 * 策略（三条，由配置决定：内置默认值 + 配置文件(KEY=VAL) + 环境变量覆盖）：
 *   1) 在「目标表」（TABLE_VEH）维护唯一一条 default，dev 取「受管 APN」（APN_VEH）的 ifname；
 *   2) 在线判定 = 受管 APN 的接口真实存在且已配置 IPv4 地址（与 net.lte.<apn>.state/real_state
 *      属性无关）；接口消失 / 地址被清 / ifname 为空都立即撤掉自己的 default；
 *   3) WIFI_YIELD=1（默认）时，WiFi 有上游就让位、断开再补回；
 *      WIFI_YIELD=0 时不参与 WiFi 让位（删也只删自己写的那条）。
 *
 * 事件源（常态零轮询）：
 *   - NETLINK_ROUTE：路由/链路/地址事件，按「目标表 / WiFi 网口 / APN 网口」过滤
 *     （地址事件只看 IPv4，IPv6 隐私地址轮换不唤醒）；
 *     APN 上下线（接口配 IP / 清 IP）必然伴随地址事件（RTM_NEWADDR/RTM_DELADDR），
 *     无需监听 net.lte.<apn>.{state,real_state} 属性，也无需短复查补偿；
 *   - 兜底：ENOBUFS 强制重扫、netlink 不可用时退化轮询。
 */

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/netlink.h>
#include <linux/rtnetlink.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#ifndef RTA_TABLE
#define RTA_TABLE 15
#endif
#ifndef RTA_SPACE
#define RTA_SPACE(len) RTA_ALIGN(RTA_LENGTH(len))
#endif
#ifndef RTPROT_STATIC
#define RTPROT_STATIC 4
#endif

/* iproute2 内置表号（与 rt_tables 约定一致） */
#define TABLE_MAIN    254
#define TABLE_LOCAL   255
#define TABLE_DEFAULT 253

/* ---------------- 配置 ---------------- */

typedef struct {
    int table_veh;
    int watch_tables[8];   /* WATCH_TABLES：额外监听的路由表号列表 */
    int watch_tables_n;    /* 列表长度（0 = 不额外监听） */
    char apn[32];
    char wifi_if[32];
    int poll_interval;
    int set_mode;          /* SET_MODE：0=replace(替换) 1=add(追加) */
    int wifi_yield;        /* WIFI_YIELD：1=WiFi 有上游时让位(默认) 0=不让位 */
    int force_del;         /* FORCE_DEL：SET_MODE=replace 时 1=撤销不检查认领(强制) 0=检查(默认) */
    int hotspot_nat;       /* HOTSPOT_NAT：1=热点兜底(NAT/DNS) 0=关闭(默认) */
    int hotspot_rule;      /* HOTSPOT_RULE：1=补 ip rule iif <热点口> lookup <表>(默认) */
    int hotspot_route;     /* HOTSPOT_ROUTE：1=补热点网段回程路由(默认) 0=不补 */
    char hotspot_if[32];   /* HOTSPOT_IF：热点（AP）接口名 */
    char hotspot_dns[64];  /* HOTSPOT_DNS：DNS 劫持目标；空 = 自动取 net.<APN口>.dns1 */
    char iptables_bin[64]; /* IPTABLES_BIN：热点兜底调用的 iptables 路径 */
    char ip_bin[64];       /* IP_BIN：热点兜底调用的 ip 路径 */
    int hotspot_rule_pref; /* HOTSPOT_RULE_PREF：iif 规则的优先级 */
    int hotspot_recheck_sec;   /* HOTSPOT_RECHECK_SEC：复核间隔（秒） */
    int hotspot_recheck_times; /* HOTSPOT_RECHECK_TIMES：每次下发/修补后复核几次 */
    int debounce_ms;       /* DEBOUNCE_MS：突发事件合并窗口（毫秒） */
    char log_path[256];
    char lock_dir[256];
    char own_file[256];
    int dry;
} cfg_t;

static cfg_t C = {
    .table_veh = 20,
    .apn = "apn3",
    .wifi_if = "wlan0",
    .poll_interval = 5,
    .set_mode = 0,
    .wifi_yield = 1,
    .force_del = 0,
    .hotspot_nat = 0,
    .hotspot_rule = 1,
    .hotspot_route = 1,
    .hotspot_if = "softap0",
    .hotspot_dns = "",
    .iptables_bin = "/system/bin/iptables",
    .ip_bin = "/system/bin/ip",
    .hotspot_rule_pref = 15000,
    .hotspot_recheck_sec = 30,
    .hotspot_recheck_times = 3,
    .debounce_ms = 150,
    .log_path = "/data/local/tmp/rmnet-netwatch.log",
    .lock_dir = "/dev/rmnet-netwatch.lock.d",
    .own_file = "/data/local/tmp/rmnet-netwatch.own",
    .dry = 0,
};

static int g_echo = 0;     /* status 时同步打印到 stdout */
static char g_last_msg[1024];   /* 上一条已打印的日志正文（不含时间戳）：相邻去重 */

/* ---- 统一日志去重（唯一实现） ----
 * 两层：
 *   1) 相邻正文完全相同 → 丢弃（g_last_msg，自动、对所有日志生效）；
 *   2) 带 key 的日志 → 同一个 key 只记一次，直到该 key 被清除
 *      （如 KEEP 状态消失时 log_key_clear("keep|")）。
 * 热点段的"只警告一次"也走 key，不再单独维护布尔标志。 */
#define LOG_KEY_SLOTS 8        /* 同时记住的去重键数量 */
static char g_log_keys[LOG_KEY_SLOTS][96];

static long long now_ms(void);   /* 前向声明：日志轮转复用其 CLOCK_MONOTONIC 毫秒 */

/* ---------------- 日志 ---------------- */

/* 日志大小控制：启动时超阈值截断 + 运行满一周清空一次，防止日志无限增长。 */
#define LOG_MAX_BYTES (1024 * 1024)      /* 启动时超过此大小才截断 */
#define LOG_WEEK_SECS  (7 * 24 * 3600)   /* 一周的秒数 */

static time_t g_log_anchor = 0;   /* 上次清空日志的 MONOTONIC 秒；0 = 未初始化 */

static void log_key_clear(const char *prefix);   /* 前置声明 */

/* 清空日志文件（truncate 到 0）。参数：无；返回：无 */
static void log_clear(void)
{
    FILE *f = fopen(C.log_path, "w");
    if (f)
        fclose(f);
    g_last_msg[0] = 0;   /* 清空后允许同样的正文再写一次 */
    log_key_clear(NULL); /* 键也一并复位 */
}

/* 每次写日志前调用：运行满一周清空一次（并重置锚点）。
 * 参数：无；返回：无 */
static void log_weekly_check(void)
{
    time_t now = (time_t)(now_ms() / 1000);
    if (g_log_anchor == 0) {      /* 首次（如 status 一次性诊断）只设锚点，不清空 */
        g_log_anchor = now;
        return;
    }
    if (now - g_log_anchor >= LOG_WEEK_SECS) {
        log_clear();
        g_log_anchor = now;
    }
}

/* daemon 启动时调用：设锚点，日志超阈值则截断。
 * 参数：无；返回：无 */
static void log_init_rotate(void)
{
    g_log_anchor = (time_t)(now_ms() / 1000);
    struct stat st;
    if (stat(C.log_path, &st) == 0 && st.st_size > LOG_MAX_BYTES)
        log_clear();
}

/* 判断某个去重键是否已经记过。
 * 参数：key - 去重键；返回：1 = 已记过 */
static int log_key_seen(const char *key)
{
    for (int i = 0; i < LOG_KEY_SLOTS; i++)
        if (g_log_keys[i][0] && !strcmp(g_log_keys[i], key))
            return 1;
    return 0;
}

/* 记住一个去重键（优先空槽，满了就覆盖第一个最久没动的，足够本场景用）。
 * 参数：key - 去重键；返回：无 */
static void log_key_store(const char *key)
{
    int slot = -1;
    for (int i = 0; i < LOG_KEY_SLOTS; i++) {
        if (!g_log_keys[i][0]) {
            slot = i;
            break;
        }
    }
    if (slot < 0)
        slot = 0;   /* 槽满了：覆盖第一个（本场景键很少，实际到不了） */
    snprintf(g_log_keys[slot], sizeof(g_log_keys[slot]), "%s", key);
}

/* 清除以 prefix 开头的去重键（prefix 为空 = 全清）。
 * 参数：prefix - 键前缀；返回：无 */
static void log_key_clear(const char *prefix)
{
    size_t n = prefix ? strlen(prefix) : 0;
    for (int i = 0; i < LOG_KEY_SLOTS; i++)
        if (g_log_keys[i][0] && (n == 0 || !strncmp(g_log_keys[i], prefix, n)))
            g_log_keys[i][0] = 0;
}

/* 写一条带时间戳的日志（去重见上方说明；key 为 NULL 表示不按键去重）。
 * 参数：key - 去重键（可 NULL）；fmt, ap - printf 风格格式串与参数
 * 返回：无 */
static void log_write(const char *key, const char *fmt, va_list ap)
{
    char line[1024];
    char tbuf[32];
    time_t now = time(NULL);
    struct tm tmv;

    if (key && log_key_seen(key))
        return;   /* 同一个键已经记过 */

    localtime_r(&now, &tmv);
    strftime(tbuf, sizeof(tbuf), "%Y-%m-%d %H:%M:%S", &tmv);

    vsnprintf(line, sizeof(line), fmt, ap);

    if (!strcmp(line, g_last_msg))
        return;   /* 与上一条相同：不重复打印 */

    int written = 0;
    if (g_echo) {
        printf("%s %s\n", tbuf, line);
        written = 1;
    }

    log_weekly_check();   /* 运行满一周则先清空再写，防止日志无限增长 */

    FILE *f = fopen(C.log_path, "a");
    if (f) {
        fprintf(f, "%s %s\n", tbuf, line);
        fclose(f);
        written = 1;
    }

    /* 写成功才记住：日志打不开（目录被删等）时，恢复后同样的消息还能再落一次 */
    if (written) {
        snprintf(g_last_msg, sizeof(g_last_msg), "%s", line);
        if (key)
            log_key_store(key);
    }
}

/* 普通日志（只做相邻去重）。参数：fmt, ... - printf 风格；返回：无 */
static void logmsg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_write(NULL, fmt, ap);
    va_end(ap);
}

/* 带键日志（同键只记一次，键被清除后可再记）。参数：key - 去重键；fmt, ... - printf 风格；返回：无 */
static void logmsg_key(const char *key, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    log_write(key, fmt, ap);
    va_end(ap);
}

/* ---------------- 配置读取 ---------------- */

/* 去掉字符串首尾空白（空格/制表/回车/换行），原地修改。
 * 参数：s - 待处理的字符串（原地修改）
 * 返回：指向去空白后字符串首地址的指针 */
static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t')
        s++;
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n'))
        e--;
    *e = 0;
    return s;
}

static int resolve_table(const char *s);

/* 解析 WATCH_TABLES 配置（逗号分隔的表号/表名列表，如 "10,30,main"）写入 C.watch_tables。
 * 参数：v - 配置值；返回：无 */
static void parse_watch_tables(const char *v)
{
    C.watch_tables_n = 0;
    if (!v || !*v)
        return;

    char buf[256];
    snprintf(buf, sizeof(buf), "%s", v);

    int max = (int)(sizeof(C.watch_tables) / sizeof(C.watch_tables[0]));
    char *p = buf;
    while (p && *p && C.watch_tables_n < max) {
        char *comma = strchr(p, ',');
        if (comma)
            *comma = 0;
        char *tok = trim(p);
        if (*tok) {
            int t = resolve_table(tok);
            if (t > 0)
                C.watch_tables[C.watch_tables_n++] = t;
        }
        p = comma ? comma + 1 : NULL;
    }
}

/* 解析一个 KEY=VALUE 配置项并写入全局配置 C。
 * 参数：k - 键名；v - 值（字符串，数值项用 atoi 转换）
 * 返回：无 */
static void set_kv(const char *k, const char *v)
{
    if (!strcmp(k, "TABLE_VEH")) C.table_veh = resolve_table(v);
    else if (!strcmp(k, "WATCH_TABLES")) parse_watch_tables(v);
    else if (!strcmp(k, "APN_VEH")) snprintf(C.apn, sizeof(C.apn), "%s", v);
    else if (!strcmp(k, "WIFI_IF")) snprintf(C.wifi_if, sizeof(C.wifi_if), "%s", v);
    else if (!strcmp(k, "POLL_INTERVAL")) C.poll_interval = atoi(v);
    else if (!strcmp(k, "SET_MODE")) C.set_mode = (!strcmp(v, "add")) ? 1 : 0;
    else if (!strcmp(k, "WIFI_YIELD")) C.wifi_yield = atoi(v);
    else if (!strcmp(k, "FORCE_DEL")) C.force_del = atoi(v);
    else if (!strcmp(k, "HOTSPOT_NAT")) C.hotspot_nat = atoi(v);
    else if (!strcmp(k, "HOTSPOT_RULE")) C.hotspot_rule = atoi(v);
    else if (!strcmp(k, "HOTSPOT_ROUTE")) C.hotspot_route = atoi(v);
    else if (!strcmp(k, "HOTSPOT_IF")) snprintf(C.hotspot_if, sizeof(C.hotspot_if), "%s", v);
    else if (!strcmp(k, "HOTSPOT_DNS")) snprintf(C.hotspot_dns, sizeof(C.hotspot_dns), "%s", v);
    else if (!strcmp(k, "IPTABLES_BIN")) snprintf(C.iptables_bin, sizeof(C.iptables_bin), "%s", v);
    else if (!strcmp(k, "IP_BIN")) snprintf(C.ip_bin, sizeof(C.ip_bin), "%s", v);
    else if (!strcmp(k, "HOTSPOT_RULE_PREF")) { int n = atoi(v); if (n >= 1 && n <= 32765) C.hotspot_rule_pref = n; }
    else if (!strcmp(k, "HOTSPOT_RECHECK_SEC")) { int n = atoi(v); if (n >= 1 && n <= 3600) C.hotspot_recheck_sec = n; }
    else if (!strcmp(k, "HOTSPOT_RECHECK_TIMES")) { int n = atoi(v); if (n >= 0 && n <= 100) C.hotspot_recheck_times = n; }
    else if (!strcmp(k, "DEBOUNCE_MS")) { int n = atoi(v); if (n >= 0 && n <= 5000) C.debounce_ms = n; }
    else if (!strcmp(k, "LOG")) snprintf(C.log_path, sizeof(C.log_path), "%s", v);
    else if (!strcmp(k, "LOCK_DIR")) snprintf(C.lock_dir, sizeof(C.lock_dir), "%s", v);
    else if (!strcmp(k, "OWN_FILE")) snprintf(C.own_file, sizeof(C.own_file), "%s", v);
    else if (!strcmp(k, "DRY")) C.dry = atoi(v);
}

/* 从 CONF 环境变量指定的配置文件读 KEY=VAL 配置；无 CONF 或文件打不开则跳过。
 * 参数：无
 * 返回：无 */
static void load_conf(void)
{
    const char *path = getenv("CONF");
    if (!path || !*path)
        return;

    FILE *f = fopen(path, "r");
    if (!f) {
        logmsg("WARN: 配置文件 %s 打不开，用内置默认值 + 环境变量", path);
        return;
    }

    char buf[512];
    while (fgets(buf, sizeof(buf), f)) {
        char *s = trim(buf);
        if (!*s || *s == '#')
            continue;

        char *eq = strchr(s, '=');
        if (!eq)
            continue;
        *eq = 0;

        /* 值：先掐掉行内注释（# 之后，KEY=VAL 的值不含 #），再去首尾空白。
         * 避免 `APN_VEH=apn3 # 注释` 把 "apn3 # 注释" 整段当值。 */
        char *val = trim(eq + 1);
        char *hash = strchr(val, '#');
        if (hash) {
            *hash = 0;
            val = trim(val);
        }
        set_kv(trim(s), val);
    }
    fclose(f);
}

/* 从环境变量读配置覆盖全局 C（同名环境变量优先于配置文件）。
 * 参数：无
 * 返回：无 */
static void load_env(void)
{
    const char *v;
#define ENVI(name, field) if ((v = getenv(name)) && *v) { field = atoi(v); }
#define ENVS(name, field) if ((v = getenv(name)) && *v) { snprintf(field, sizeof(field), "%s", v); }
    if ((v = getenv("TABLE_VEH")) && *v)
        C.table_veh = resolve_table(v);   /* 支持 main / 表名 / 数字 */
    if ((v = getenv("WATCH_TABLES")) && *v)
        parse_watch_tables(v);
    ENVS("APN_VEH", C.apn);
    ENVS("WIFI_IF", C.wifi_if);
    ENVI("POLL_INTERVAL", C.poll_interval);
    if ((v = getenv("SET_MODE")) && *v)
        C.set_mode = (!strcmp(v, "add")) ? 1 : 0;
    ENVI("WIFI_YIELD", C.wifi_yield);
    ENVI("FORCE_DEL", C.force_del);
    ENVI("HOTSPOT_NAT", C.hotspot_nat);
    ENVI("HOTSPOT_RULE", C.hotspot_rule);
    ENVI("HOTSPOT_ROUTE", C.hotspot_route);
    ENVS("HOTSPOT_IF", C.hotspot_if);
    ENVS("HOTSPOT_DNS", C.hotspot_dns);
    ENVS("IPTABLES_BIN", C.iptables_bin);
    ENVS("IP_BIN", C.ip_bin);
    if ((v = getenv("HOTSPOT_RULE_PREF")) && *v) {
        int n = atoi(v);
        if (n >= 1 && n <= 32765) C.hotspot_rule_pref = n;
    }
    if ((v = getenv("HOTSPOT_RECHECK_SEC")) && *v) {
        int n = atoi(v);
        if (n >= 1 && n <= 3600) C.hotspot_recheck_sec = n;
    }
    if ((v = getenv("HOTSPOT_RECHECK_TIMES")) && *v) {
        int n = atoi(v);
        if (n >= 0 && n <= 100) C.hotspot_recheck_times = n;
    }
    if ((v = getenv("DEBOUNCE_MS")) && *v) {
        int n = atoi(v);
        if (n >= 0 && n <= 5000) C.debounce_ms = n;
    }
    ENVS("LOG", C.log_path);
    ENVS("LOCK_DIR", C.lock_dir);
    ENVS("OWN_FILE", C.own_file);
    ENVI("DRY", C.dry);
#undef ENVI
#undef ENVS
}

/* ---------------- 属性 ---------------- */

#ifdef __ANDROID__
#define PROP_MAX PROP_VALUE_MAX
/* 读取系统属性 net.lte.* 到 out（Android 用 __system_property_get）。
 * 参数：key - 属性名；out - 输出缓冲；n - out 大小
 * 返回：无 */
static void getprop(const char *key, char *out, size_t n)
{
    char v[PROP_MAX] = {0};
    __system_property_get(key, v);
    snprintf(out, n, "%s", v);
}
#else
/* 主机侧（Linux 测试）用环境变量代替属性：net.lte.apn1.ifname -> PROP_net_lte_apn1_ifname。
 * 参数：key - 属性名；out - 输出缓冲；n - out 大小
 * 返回：无 */
#define PROP_MAX 128
static void getprop(const char *key, char *out, size_t n)
{
    char env[160] = "PROP_";
    size_t j = 5;
    for (const char *p = key; *p && j < sizeof(env) - 1; p++)
        env[j++] = (*p == '.' || *p == '-') ? '_' : *p;
    env[j] = 0;
    const char *v = getenv(env);
    snprintf(out, n, "%s", v ? v : "");
}
#endif

/* 读取受管 APN 的接口名（系统属性 net.lte.<APN_VEH>.ifname）到 out。
 * 参数：out - 输出缓冲（值为空时写空串）；n - out 大小
 * 返回：无 */
static void apn_ifname(char *out, size_t n)
{
    char key[64];
    out[0] = 0;
    snprintf(key, sizeof(key), "net.lte.%s.ifname", C.apn);
    getprop(key, out, n);
}

/* 判断接口是否已配置 IPv4 地址（在线判定的依据：接口有 IP 即在线）。
 * 参数：ifname - 接口名
 * 返回：1 = 已配置 IPv4 地址；0 = 否（接口不存在 / 无地址 / 查询失败） */
static int iface_has_ipv4(const char *ifname)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return 0;

    struct ifreq ifr;
    memset(&ifr, 0, sizeof(ifr));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);

    int ok = (ioctl(fd, SIOCGIFADDR, &ifr) == 0);
    close(fd);
    if (!ok)
        return 0;

    struct sockaddr_in *sin = (struct sockaddr_in *)&ifr.ifr_addr;
    return sin->sin_addr.s_addr != INADDR_ANY;
}

/* ---------------- 表名解析（rt_tables） ---------------- */

/* 把表名解析成表号：数字 / main、local、default 关键字 / rt_tables 里的命名表。
 * 参数：s - 表名或表号字符串
 * 返回：表号（>=0）；解析失败返回 -1 */
static int resolve_table(const char *s)
{
    if (!s || !*s)
        return -1;

    char *end = NULL;
    long n = strtol(s, &end, 10);
    if (end && *end == 0 && n >= 0)
        return (int)n;

    if (!strcmp(s, "main")) return TABLE_MAIN;
    if (!strcmp(s, "local")) return TABLE_LOCAL;
    if (!strcmp(s, "default")) return TABLE_DEFAULT;

    static const char *files[] = {
        "/data/misc/net/rt_tables",
        "/system/etc/iproute2/rt_tables",
        "/etc/iproute2/rt_tables",
    };

    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        FILE *f = fopen(files[i], "r");
        if (!f)
            continue;
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            char name[128];
            int id;
            char *p = trim(line);
            if (!*p || *p == '#')
                continue;
            if (sscanf(p, "%d %127s", &id, name) == 2 && !strcmp(name, s)) {
                fclose(f);
                return id;
            }
        }
        fclose(f);
    }
    return -1;
}

/* ---------------- netlink ---------------- */

static int nl_seq = 1;

/* 创建并绑定 NETLINK_ROUTE socket，订阅指定多播组；收包缓冲调到 1MB 防丢事件。
 * 参数：groups - 要订阅的 rtnetlink 多播组掩码（0 = 只用于请求/应答）
 * 返回：socket fd（>=0）；失败返回 -1 */
static int nl_open(int groups)
{
    int fd = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
    if (fd < 0)
        return -1;

    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof(sa));
    sa.nl_family = AF_NETLINK;
    sa.nl_groups = (unsigned)groups;

    int rcv = 1 << 20;   /* 收包缓冲尽量大，减少 ENOBUFS 丢事件（内核会按 rmem_max 截断） */
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof(rcv));

    /* 请求类 socket（groups==0）设收包超时：内核不回 ACK/DONE 时按失败返回，
     * 避免 nl_talk/dump_routes 永久阻塞导致进程假活、service.sh 重启失效。
     * monitor socket（groups>0）用 MSG_DONTWAIT + poll，不能设此项。 */
    if (groups == 0) {
        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }

    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

/* 发送一条 netlink 请求（自动填充 seq / pid）。
 * 参数：fd - netlink socket；nlh - 要发送的报文头
 * 返回：0 成功；负值 = -errno */
static int nl_send(int fd, struct nlmsghdr *nlh)
{
    struct sockaddr_nl k;
    memset(&k, 0, sizeof(k));
    k.nl_family = AF_NETLINK;

    nlh->nlmsg_seq = (uint32_t)(++nl_seq);
    nlh->nlmsg_pid = 0;

    if (sendto(fd, nlh, nlh->nlmsg_len, 0, (struct sockaddr *)&k, sizeof(k)) < 0)
        return -errno;
    return 0;
}

/* 发送一条 netlink 请求并等待 ACK 应答。
 * 参数：fd - netlink socket；nlh - 请求报文头
 * 返回：0 成功；负值 = -errno（含 NLMSG_ERROR 里内核回的错误码） */
static int nl_talk(int fd, struct nlmsghdr *nlh)
{
    int rc = nl_send(fd, nlh);
    if (rc)
        return rc;

    char buf[8192];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)n);
             h = NLMSG_NEXT(h, n)) {
            if (h->nlmsg_seq != nlh->nlmsg_seq)
                continue;
            if (h->nlmsg_type == NLMSG_ERROR) {
                struct nlmsgerr *e = (struct nlmsgerr *)NLMSG_DATA(h);
                return e->error;   /* 0 = OK，负值 = -errno */
            }
            if (h->nlmsg_type == NLMSG_DONE)
                return 0;
        }
    }
}

/* 向 netlink 报文追加一个 rtattr 属性（超出 maxlen 时丢弃）。
 * 参数：nlh - 报文头；maxlen - 报文总容量；type - 属性类型；data - 属性数据；len - 数据长度
 * 返回：无 */
static void addattr(struct nlmsghdr *nlh, int maxlen, int type, const void *data, int len)
{
    int alen = RTA_LENGTH(len);
    struct rtattr *rta = (struct rtattr *)((char *)nlh + NLMSG_ALIGN(nlh->nlmsg_len));
    if ((int)(NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(alen)) > maxlen)
        return;
    rta->rta_type = (unsigned short)type;
    rta->rta_len = (unsigned short)alen;
    if (len)
        memcpy(RTA_DATA(rta), data, len);
    nlh->nlmsg_len = NLMSG_ALIGN(nlh->nlmsg_len) + RTA_ALIGN(alen);
}

/* ---- 路由 dump ---- */

typedef void (*route_cb)(int table, int oif, int proto, void *arg);

/* 转储内核 IPv4 路由表，对每条 default 路由回调 cb。
 * 参数：cb - 回调（table, oif, proto, arg）；arg - 透传给 cb 的参数
 * 返回：0 成功；负值 = -errno */
static int dump_routes(route_cb cb, void *arg)
{
    struct {
        struct nlmsghdr nlh;
        struct rtmsg rtm;
    } req;

    memset(&req, 0, sizeof(req));
    req.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg));
    req.nlh.nlmsg_type = RTM_GETROUTE;
    req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_DUMP;
    req.rtm.rtm_family = AF_INET;

    int fd = nl_open(0);
    if (fd < 0)
        return -errno;

    int rc = nl_send(fd, &req.nlh);
    if (rc) {
        close(fd);
        return rc;
    }

    char buf[16384];
    for (;;) {
        ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            rc = -errno;
            break;
        }
        ssize_t rem = n;
        for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)rem);
             h = NLMSG_NEXT(h, rem)) {
            if (h->nlmsg_type == NLMSG_DONE) {
                close(fd);
                return 0;
            }
            if (h->nlmsg_type == NLMSG_ERROR) {
                rc = ((struct nlmsgerr *)NLMSG_DATA(h))->error;
                close(fd);
                return rc;
            }
            if (h->nlmsg_type != RTM_NEWROUTE)
                continue;

            struct rtmsg *rtm = (struct rtmsg *)NLMSG_DATA(h);
            if (rtm->rtm_family != AF_INET || rtm->rtm_dst_len != 0)
                continue;

            int table = rtm->rtm_table;
            int oif = 0;
            int alen = RTM_PAYLOAD(h);
            for (struct rtattr *rta = RTM_RTA(rtm); RTA_OK(rta, alen); rta = RTA_NEXT(rta, alen)) {
                if (rta->rta_type == RTA_TABLE)
                    table = (int)*(uint32_t *)RTA_DATA(rta);
                else if (rta->rta_type == RTA_OIF)
                    oif = (int)*(uint32_t *)RTA_DATA(rta);
            }
            cb(table, oif, (int)rtm->rtm_protocol, arg);
        }
    }
    close(fd);
    return rc;
}

/* ---- 写操作 ---- */

/* 通过 netlink 增/删一条 default 路由。
 * 参数：add - 1=添加(RTM_NEWROUTE) 0=删除(RTM_DELROUTE)；table - 目标表号；
 *       oif - 出口接口索引（0 = 不指定）；replace - add 时是否带 NLM_F_REPLACE
 * 返回：0 成功；负值 = -errno */
static int do_route_op(int add, int table, int oif, int replace)
{
    struct {
        struct nlmsghdr nlh;
        struct rtmsg rtm;
        char attrs[64];
    } req;

    memset(&req, 0, sizeof(req));
    req.nlh.nlmsg_len = NLMSG_LENGTH(sizeof(struct rtmsg));
    req.nlh.nlmsg_type = add ? RTM_NEWROUTE : RTM_DELROUTE;
    req.nlh.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    if (add)
        req.nlh.nlmsg_flags |= NLM_F_CREATE | (replace ? NLM_F_REPLACE : 0);
    req.rtm.rtm_family = AF_INET;
    req.rtm.rtm_dst_len = 0;
    req.rtm.rtm_table = (unsigned char)(table > 255 ? RT_TABLE_UNSPEC : table);
    req.rtm.rtm_protocol = RTPROT_STATIC;
    req.rtm.rtm_scope = RT_SCOPE_LINK;
    req.rtm.rtm_type = RTN_UNICAST;

    uint32_t t = (uint32_t)table;
    uint32_t o = (uint32_t)oif;
    addattr(&req.nlh, sizeof(req), RTA_TABLE, &t, sizeof(t));
    if (o > 0)
        addattr(&req.nlh, sizeof(req), RTA_OIF, &o, sizeof(o));

    int fd = nl_open(0);
    if (fd < 0)
        return -errno;
    int rc = nl_talk(fd, &req.nlh);
    close(fd);
    return rc;
}

/* ---------------- 状态扫描 ---------------- */

typedef struct {
    int table_veh;
    int wifi_table;   /* -1 = 未知 */
    int wifi_idx;     /* 0 = 接口不存在 */
    char veh_dev[IFNAMSIZ];
    int veh_proto;    /* 目标表 default 的 rtm_protocol（认领时核对：自己写的是 RTPROT_STATIC） */
    int wifi_has_default;
} scan_t;

/* dump_routes 的回调：记录目标表 default 的 dev/proto，并判断 WiFi 是否有上游 default。
 * 参数：table - 路由所属表；oif - 出口接口索引；proto - rtm_protocol；arg - scan_t*
 * 返回：无 */
static void scan_cb(int table, int oif, int proto, void *arg)
{
    scan_t *s = (scan_t *)arg;

    if (table == s->table_veh) {
        if (oif > 0 && if_indextoname((unsigned)oif, s->veh_dev) == NULL)
            s->veh_dev[0] = 0;
        else if (oif <= 0)
            s->veh_dev[0] = 0;
        s->veh_proto = proto;
    }
    if ((s->wifi_table > 0 && table == s->wifi_table) || (s->wifi_idx > 0 && oif == s->wifi_idx))
        s->wifi_has_default = 1;
}

/* 接口/表名解析缓存：省掉每次运行的 rt_tables 文件读取与多余 syscall */
static int g_wifi_table = -2;   /* -2 = 还没解析过；-1 = 解析失败（最多重试 3 次后认定不是表名） */
static int g_wifi_table_tries;  /* 已尝试解析次数 */
static int g_wifi_idx;

static void refresh_ifaces(void);

/* 扫描一次当前路由状态（刷新接口缓存 + 转储路由）填入 s。
 * 参数：s - 输出：目标表 default 的 dev、WiFi 是否上游
 * 返回：无（dump 失败时打 WARN，s 的 veh_dev/wifi_has_default 保持空） */
static void scan_once(scan_t *s)
{
    refresh_ifaces();
    memset(s, 0, sizeof(*s));
    s->table_veh = C.table_veh;
    s->wifi_table = g_wifi_table;
    s->wifi_idx = g_wifi_idx;
    if (dump_routes(scan_cb, s) != 0)
        logmsg("WARN: dump_routes failed（status 结果可能不完整）");
}

/* ---------------- 维护逻辑 ---------------- */

/* ---------------- 认领（内存缓存 + 惰性落盘） ---------------- */

/* 认领值内存副本：记录「本模块写进目标表的 default 是哪个 dev」。
 * 与认领文件保持同步：启动时读入内存，之后仅在值变化时才落盘，
 * 避免稳态 tick（每次幂等跳过）反复写同一个文件、产生无谓的 flash 写。 */
static char g_own[IFNAMSIZ];

/* 从认领文件读入内存（程序启动时调用一次）。
 * 参数：无
 * 返回：无 */
static void own_load(void)
{
    g_own[0] = 0;
    FILE *f = fopen(C.own_file, "r");
    if (!f)
        return;
    if (fgets(g_own, sizeof(g_own), f)) {
        char *p = g_own + strlen(g_own);
        while (p > g_own && (p[-1] == '\n' || p[-1] == '\r'))
            *--p = 0;
    }
    fclose(f);
}

/* 把认领值写入文件（内部用；dev 为空则删除认领文件）。
 * 参数：dev - 接口名（NULL 或空 = 清除认领）
 * 返回：无 */
static void own_store(const char *dev)
{
    if (!dev || !*dev) {
        unlink(C.own_file);
        return;
    }
    FILE *f = fopen(C.own_file, "w");
    if (!f)
        return;
    fprintf(f, "%s\n", dev);
    fclose(f);
}

/* 设置认领值：更新内存，仅当与内存值不同才落盘（稳态幂等跳过时零写文件）。
 * 参数：dev - 接口名（NULL 或空 = 清除认领）
 * 返回：无 */
static void own_set(const char *dev)
{
    const char *d = dev ? dev : "";
    if (!strcmp(g_own, d))
        return;   /* 值没变，不写文件 */
    snprintf(g_own, sizeof(g_own), "%s", d);
    own_store(d);
}

/* 取当前认领值（内存副本）。
 * 参数：无
 * 返回：指向内存缓冲的指针（调用方应在下次 own_set 前使用完） */
static const char *own_get(void)
{
    return g_own;
}

/* 生成表的日志标签 "ta<N>"。
 * 参数：buf - 输出缓冲；n - buf 大小；table - 表号
 * 返回：指向 buf 的指针 */
static const char *tlabel(char *buf, size_t n, int table)
{
    snprintf(buf, n, "ta%d", table);
    return buf;
}

/* 稳态 KEEP 提示去重：同一条提示（类型 + 表标签 + dev + proto）只在首次出现时记日志，
 * 之后每次 tick 只保留 TICK 行；状态变化（某次 tick 没有 KEEP）或真实改动后重新记，
 * 避免「幂等但不认领」这类长期状态每个事件都刷一遍。 */

/* KEEP 提示类型（决定日志文案） */
enum {
    KEEP_OURS = 1,   /* default 不是本模块写的，不删 */
    KEEP_PROTO,      /* 同 dev 但 proto 非 static，跳过/不认领 */
    KEEP_CLAIM,      /* 已一致但 proto 非 static，不认领 */
    KEEP_GONE,       /* dev 已不存在，无法精确删除 */
    KEEP_ADD         /* add 模式已有 default，不覆盖 */
};

static int g_keep_seen;        /* 本次 tick 是否走到过 KEEP 分支（决定 key 是否失效） */

/* 记录一条 KEEP 提示（同指纹只记一次）。
 * 参数：kind - 提示类型；label - 表标签（如 ta20）；dev - 路由 dev；proto - rtm_protocol
 * 返回：无 */
static void keep_log(int kind, const char *label, const char *dev, int proto)
{
    char key[128];
    char msg[160];

    g_keep_seen = 1;
    snprintf(key, sizeof(key), "keep|%d|%s|%s|%d", kind, label, dev ? dev : "", proto);
    switch (kind) {
    case KEEP_PROTO:
        snprintf(msg, sizeof(msg), "KEEP %s: dev %s proto=%d 非本模块所写，跳过", label, dev, proto);
        break;
    case KEEP_CLAIM:
        snprintf(msg, sizeof(msg), "KEEP %s: 同 dev %s 但 proto=%d 非本模块所写，不认领", label, dev, proto);
        break;
    case KEEP_GONE:
        snprintf(msg, sizeof(msg), "KEEP %s: dev %s 已不存在，无法按 dev 精确删除，跳过", label, dev);
        break;
    case KEEP_ADD:
        snprintf(msg, sizeof(msg), "KEEP %s: 已有 default dev %s，不覆盖（add 模式）", label, dev);
        break;
    case KEEP_OURS:
    default:
        snprintf(msg, sizeof(msg), "KEEP %s: default dev %s 不是本模块写的，不删", label, dev);
        break;
    }
    logmsg_key(key, "%s", msg);   /* 同指纹只记一次，KEEP 状态消失后自动失效 */
}

/* 核心维护：让目标表里的 default 收敛到 want（空 = 撤掉），幂等。
 *   删除前用认领 + proto 核对，只删自己写的（本模块写的一定是 RTPROT_STATIC）；
 *   接口消失时不删（避免不带 oif 全删）。
 *   replace 模式 + FORCE_DEL=1 时强制删（跳过认领/接口检查）。
 * 参数：table - 目标表；want - 期望的 default dev（空 = 应撤掉）；
 *       cur - 当前 default dev（空 = 无）；cur_proto - 当前 default 的 rtm_protocol
 * 返回：1 = 本次有改动；0 = 无改动（已一致 / 跳过 / 失败） */
static int ensure_default(int table, const char *want, const char *cur, int cur_proto)
{
    char lbbuf[32];
    const char *label = tlabel(lbbuf, sizeof(lbbuf), table);

    int cur_oif = (cur && *cur) ? (int)if_nametoindex(cur) : 0;
    int force_del = (C.set_mode == 0 && C.force_del);   /* replace 模式 + FORCE_DEL → 强制删 */

    if (!want || !*want) {
        if (!cur || !*cur)
            return 0;

        if (!force_del) {
            /* 认领：只有 cur 与内存里记的 dev 一致才删（否则是别人写的 default） */
            const char *own = own_get();
            if (!own[0] || strcmp(cur, own)) {
                keep_log(KEEP_OURS, label, cur, 0);
                return 0;
            }

            /* proto 核对：本模块写的一定是 RTPROT_STATIC。proto 不同说明这条已被别人改写
             * （同 dev 也可能），删也删不掉（内核只匹配 static），直接跳过，避免每次 FAIL。 */
            if (cur_proto != RTPROT_STATIC) {
                keep_log(KEEP_PROTO, label, cur, cur_proto);
                return 0;
            }

            /* 接口已消失：无法按 dev 精确删除，跳过（避免不带 oif 的全删误伤同表其它 default） */
            if (cur_oif <= 0) {
                keep_log(KEEP_GONE, label, cur, 0);
                return 0;
            }
        }

        if (C.dry) {
            logmsg("[dry] ip route delete default dev %s table %d", cur, table);
            return 0;
        }
        int rc = do_route_op(0, table, cur_oif, 0);
        if (rc == 0) {
            logmsg("DEL %s (dev %s%s)", label, cur, force_del ? ", force" : "");
            own_set(NULL);
            return 1;
        }
        logmsg("FAIL(%d): ip route delete default dev %s table %d", rc, cur, table);
        return 0;
    }

    if (cur && !strcmp(cur, want)) {
        /* 已一致时也认领，但要求 proto 一致：只有本模块写的（RTPROT_STATIC）才算自己的。
         * 否则（例如原生 proto=boot 的同 dev default）不认领——认领了也删不掉，
         * 掉线/让位时会退化成每次 FAIL。own_set 内部值没变就不落盘，稳态 tick 零写文件。 */
        if (cur_proto == RTPROT_STATIC)
            own_set(want);
        else
            keep_log(KEEP_CLAIM, label, cur, cur_proto);
        return 0;
    }

    /* add 模式：目标表已有 default 就不覆盖（保持单条 default，不追加成多路径） */
    if (C.set_mode && cur && *cur) {
        keep_log(KEEP_ADD, label, cur, 0);
        return 0;
    }

    int oif = (int)if_nametoindex(want);
    if (oif <= 0) {
        logmsg("SKIP %s: dev %s not present, drop stale default", label, want);
        if (!cur || !*cur)
            return 0;

        if (!force_del) {
            /* 认领：只有 cur 与内存里记的 dev 一致才删（否则是别人写的 default） */
            const char *own = own_get();
            if (!own[0] || strcmp(cur, own)) {
                keep_log(KEEP_OURS, label, cur, 0);
                return 0;
            }

            /* proto 核对：同上，只删自己写的 static 路由 */
            if (cur_proto != RTPROT_STATIC) {
                keep_log(KEEP_PROTO, label, cur, cur_proto);
                return 0;
            }

            /* 接口已消失：无法按 dev 精确删除，跳过（避免不带 oif 的全删误伤同表其它 default） */
            if (cur_oif <= 0) {
                keep_log(KEEP_GONE, label, cur, 0);
                return 0;
            }
        }
        if (C.dry) {
            logmsg("[dry] ip route delete default dev %s table %d", cur, table);
            return 0;
        }
        int rc = do_route_op(0, table, cur_oif, 0);
        if (rc == 0) {
            logmsg("DEL %s (stale%s)", label, force_del ? ", force" : "");
            own_set(NULL);
            return 1;
        }
        logmsg("FAIL(%d): drop stale default %s", rc, label);
        return 0;
    }

    if (C.dry) {
        logmsg("[dry] ip route %s default dev %s table %d",
               C.set_mode ? "add" : "replace", want, table);
        return 0;
    }

    /* SET_MODE=add 只 add 不 replace：replace 会把别人写的 default 顶掉 */
    int rc = do_route_op(1, table, oif, C.set_mode ? 0 : 1);
    if (rc == 0) {
        logmsg("SET %s -> %s", label, want);
        own_set(want);
        return 1;
    }
    if (rc == -EEXIST && C.set_mode) {
        keep_log(KEEP_ADD, label, (cur && *cur) ? cur : "?", 0);
        return 0;
    }
    logmsg("FAIL(%d): ip route set default dev %s table %d", rc, want, table);
    return 0;
}

/* ---------------- 热点共享兜底（HOTSPOT_NAT） ---------------- */

/* 背景：原厂的 apn1/2/3 是「影子数据连接」——只写 net.lte.<apn>.* 属性并广播
 * CONNECTIVITY_CHANGE_FUNCTION，没有注册 NetworkAgent。AOSP Tethering 的上游来自
 * ConnectivityService 的默认网络，因此热点永远拿不到上游：不装 MASQUERADE、不设
 * DNS forwarder，客户端能连上却上不了网。设备自身能上网靠的是自建路由表（本模块补
 * 的那条 default），与 ConnectivityService 无关。
 *
 * 这里做最小兜底：热点口有地址、且目标表里的 default 正是本模块为 APN 写的那条时，
 * 用独立链补 SNAT / FORWARD 放行 / DNS 劫持，并（可选）补一条 iif 规则让转发流量
 * 也进目标表。全部用自定义链 rnw_hs_*，netd 刷自己的链时不会连带清掉，退出时整链删除。 */

#define HS_POST "rnw_hs_post"   /* nat POSTROUTING：SNAT */
#define HS_PRE  "rnw_hs_pre"    /* nat PREROUTING：DNS 劫持 */
#define HS_FWD  "rnw_hs_fwd"    /* filter FORWARD：转发放行 */
/* ip rule 优先级、复核间隔/次数、事件合并窗口都由配置项提供：
 * HOTSPOT_RULE_PREF / HOTSPOT_RECHECK_SEC / HOTSPOT_RECHECK_TIMES / DEBOUNCE_MS */

static int g_hs_active;            /* 1 = 当前已下发兜底 */

static int g_hs_verify;            /* 剩余复核次数；0 = 关掉定时唤醒（回到纯事件驱动） */
static int g_hs_repaired;          /* 本轮 apply 是否补过东西（补过就重置复核次数） */
static int g_hs_reverifying;       /* 1 = 本次 apply 来自定时复核（不再续复核预算） */
#define HS_MARK "/dev/rmnet-netwatch.hs"   /* 兜底规则"正在生效"的标记（tmpfs，重启自动消失） */
static char g_hs_dev[IFNAMSIZ];    /* 下发时的上行 dev */
static char g_hs_dns[64];          /* 下发时的 DNS（空 = 未下发 DNS 规则） */
static char g_hs_subnet[32];       /* 下发到目标表的热点回程网段（如 192.168.43.0/24） */
static int g_hs_route_owned;       /* 1 = 回程路由由本模块写入（main 表下避免误删系统直连路由） */

/* 执行外部命令（argv 形式，不经 shell；子进程 stdout/stderr 丢弃）。
 * 参数：argv - NULL 结尾的参数数组，argv[0] 为绝对路径
 * 返回：子进程退出码（0 = 成功）；fork/exec 失败返回 -1 */
static int run_argv(const char *const argv[])
{
    pid_t pid = fork();
    if (pid < 0)
        return -1;
    if (pid == 0) {
        int fd = open("/dev/null", O_WRONLY);
        if (fd >= 0) {
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > STDERR_FILENO)
                close(fd);
        }
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }

    int st = 0;
    while (waitpid(pid, &st, 0) < 0) {
        if (errno != EINTR)
            return -1;
    }
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* 执行一条 iptables 规则操作（自动加 -w / -t <表>）。
 * 参数：tbl - 表名（nat/filter/mangle）；args - NULL 结尾的规则参数
 * 返回：0 = 成功；非 0 = 失败/规则不存在（-C 时 1 表示不存在） */
static int ipt_tbl(const char *tbl, const char *const args[])
{
    const char *argv[20];
    int n = 0;
    argv[n++] = C.iptables_bin;
    argv[n++] = "-w";
    argv[n++] = "-t";
    argv[n++] = tbl;
    for (int i = 0; args[i] && n < 19; i++)
        argv[n++] = args[i];
    argv[n] = NULL;
    return run_argv(argv);
}

#define IPT(tbl, ...) ipt_tbl((tbl), (const char *const[]){__VA_ARGS__, NULL})

/* 判断字符串是否为点分十进制 IPv4（用于过滤属性里的脏值，避免把垃圾当 DNS）。
 * 参数：s - 待校验字符串
 * 返回：1 = 合法；0 = 否 */
static int valid_ipv4(const char *s)
{
    int a, b, c, d;
    char tail = 0;
    if (!s || !*s)
        return 0;
    if (sscanf(s, "%d.%d.%d.%d%c", &a, &b, &c, &d, &tail) != 4)
        return 0;
    return a >= 0 && a < 256 && b >= 0 && b < 256 && c >= 0 && c < 256 && d >= 0 && d < 256;
}

/* 取热点客户端可用的 DNS：HOTSPOT_DNS 显式配置优先，否则读 net.<APN口>.dns1
 * （原生在 apn3 建立时写入），再退 net.dns1。
 * 参数：dev - APN 上行接口名；out - 输出；n - out 大小（取不到时写空串）
 * 返回：无 */
static void hotspot_dns_for(const char *dev, char *out, size_t n)
{
    out[0] = 0;
    if (C.hotspot_dns[0]) {
        snprintf(out, n, "%s", C.hotspot_dns);
        if (valid_ipv4(out))
            return;
        out[0] = 0;
    }

    char key[96];
    snprintf(key, sizeof(key), "net.%s.dns1", dev);
    getprop(key, out, n);
    if (valid_ipv4(out))
        return;

    getprop("net.dns1", out, n);
    if (!valid_ipv4(out))
        out[0] = 0;
}

/* 热点口是否已就绪：接口存在且已配置 IPv4（IpServer 配好地址才算真开热点）。
 * 参数：无
 * 返回：1 = 就绪；0 = 否 */
static int hotspot_iface_ready(void)
{
    if (!C.hotspot_if[0] || if_nametoindex(C.hotspot_if) <= 0)
        return 0;
    return iface_has_ipv4(C.hotspot_if);
}

/* 读取热点口的 IPv4 网段（CIDR），用于把热点客户端的回程路由写进目标表。
 * 参数：ifname - 接口名；out - 输出缓冲（如 "192.168.43.0/24"）；n - out 大小
 * 返回：1 = 成功；0 = 接口无有效 IPv4 / 掩码不可用 */
static int hs_subnet_of(const char *ifname, char *out, size_t n)
{
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0)
        return 0;

    struct ifreq ifr, mask;
    memset(&ifr, 0, sizeof(ifr));
    memset(&mask, 0, sizeof(mask));
    snprintf(ifr.ifr_name, sizeof(ifr.ifr_name), "%s", ifname);
    snprintf(mask.ifr_name, sizeof(mask.ifr_name), "%s", ifname);

    int ok = (ioctl(fd, SIOCGIFADDR, &ifr) == 0 &&
              ioctl(fd, SIOCGIFNETMASK, &mask) == 0);
    close(fd);
    if (!ok)
        return 0;

    uint32_t addr = ((struct sockaddr_in *)&ifr.ifr_addr)->sin_addr.s_addr;
    uint32_t m = ((struct sockaddr_in *)&mask.ifr_netmask)->sin_addr.s_addr;
    uint32_t bits = ntohl(m);
    if (bits == 0 || bits == 0xffffffffu)
        return 0;

    int prefix = 0;
    for (uint32_t b = bits; b & 0x80000000u; b <<= 1)
        prefix++;
    if (prefix > 0 && (bits << prefix) != 0)
        return 0;   /* 非连续掩码 */
    if (prefix > 30)
        return 0;   /* /31、/32 不是热点客户端网段 */

    uint32_t net = addr & m;
    const unsigned char *p = (const unsigned char *)&net;
    snprintf(out, n, "%u.%u.%u.%u/%d", p[0], p[1], p[2], p[3], prefix);
    return 1;
}

/* 检查 ip rule 里是否已有「iif <hs> ... lookup <表>」。
 * 用 fork+pipe 直接读 `ip rule show` 的输出（不经 popen，避免依赖 /bin/sh）。
 * 参数：hs - 热点接口名；tbl - 表号字符串
 * 返回：1 = 已有；0 = 没有；-1 = 查询失败 */
static int hs_rule_present(const char *hs, const char *tbl)
{
    int pfd[2];
    if (pipe(pfd) != 0)
        return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        int nul = open("/dev/null", O_WRONLY);
        if (nul >= 0)
            dup2(nul, STDERR_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        const char *argv[] = { C.ip_bin, "rule", "show", NULL };
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }

    close(pfd[1]);
    FILE *fp = fdopen(pfd[0], "r");
    if (!fp) {
        close(pfd[0]);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        return -1;
    }

    char n_hs[64], n_tbl[32];
    snprintf(n_hs, sizeof(n_hs), "iif %s", hs);
    snprintf(n_tbl, sizeof(n_tbl), "lookup %s", tbl);

    int found = 0;
    char line[256];
    while (!found && fgets(line, sizeof(line), fp)) {
        char *q0 = strstr(line, n_hs);
        if (!q0)
            continue;
        /* 后面必须是空白/行尾，避免 "iif wlan0" 命中 "iif wlan0abc" */
        char after_hs = q0[strlen(n_hs)];
        if (after_hs != 0 && after_hs != ' ' && after_hs != '\t' && after_hs != '\n')
            continue;
        char *q = strstr(line, n_tbl);
        if (!q)
            continue;
        char after = q[strlen(n_tbl)];
        if (after == 0 || after == ' ' || after == '\t' || after == '\n')
            found = 1;
    }
    fclose(fp);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    return found;
}

/* 检查目标表里是否已有「<cidr> dev <hs>」回程路由。
 * 参数：cidr - 热点网段（如 192.168.43.0/24）；hs - 热点接口名；tbl - 表号字符串
 * 返回：1 = 已有；0 = 没有；-1 = 查询失败 */
static int hs_route_present(const char *cidr, const char *hs, const char *tbl)
{
    int pfd[2];
    if (pipe(pfd) != 0)
        return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }
    if (pid == 0) {
        dup2(pfd[1], STDOUT_FILENO);
        int nul = open("/dev/null", O_WRONLY);
        if (nul >= 0)
            dup2(nul, STDERR_FILENO);
        close(pfd[0]);
        close(pfd[1]);
        const char *argv[] = { C.ip_bin, "-4", "route", "show", "table", tbl, NULL };
        execv(argv[0], (char *const *)argv);
        _exit(127);
    }

    close(pfd[1]);
    FILE *fp = fdopen(pfd[0], "r");
    if (!fp) {
        close(pfd[0]);
        while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
        return -1;
    }

    char prefix[64];
    snprintf(prefix, sizeof(prefix), "%s dev %s", cidr, hs);
    size_t plen = strlen(prefix);

    int found = 0;
    char line[256];
    while (!found && fgets(line, sizeof(line), fp)) {
        if (strncmp(line, prefix, plen))
            continue;
        char after = line[plen];
        if (after == 0 || after == ' ' || after == '\t' || after == '\n')
            found = 1;
    }
    fclose(fp);
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    return found;
}

/* 下发/刷新热点兜底规则（幂等：每条先 -C 再按需 -I/-A）。
 * dev/dns 变化时只重建自己那几条链里的规则，不动别人的规则。
 * 参数：dev - 上行（APN）接口名；dns - DNS 劫持目标（空 = 不做 DNS 劫持）
 * 返回：无 */
static void hotspot_apply(const char *dev, const char *dns)
{
    char devb[IFNAMSIZ], dnsb[64];
    snprintf(devb, sizeof(devb), "%s", dev);
    snprintf(dnsb, sizeof(dnsb), "%s", dns);

    const char *hs = C.hotspot_if;
    char tbl[12];
    snprintf(tbl, sizeof(tbl), "%d", C.table_veh);

    char subnet[32];
    subnet[0] = 0;
    if (C.hotspot_route)
        hs_subnet_of(hs, subnet, sizeof(subnet));

    if (C.dry) {
        if (!g_hs_active) {
            logmsg("[dry] hotspot: %s -> %s, dns=%s, rule lookup %s",
                   hs, devb, dnsb[0] ? dnsb : "(none)", tbl);
            if (subnet[0])
                logmsg("[dry] ip -4 route replace %s dev %s table %s", subnet, hs, tbl);
        }
        g_hs_active = 1;
        snprintf(g_hs_dev, sizeof(g_hs_dev), "%s", devb);
        snprintf(g_hs_dns, sizeof(g_hs_dns), "%s", dnsb);
        snprintf(g_hs_subnet, sizeof(g_hs_subnet), "%s", subnet);
        return;
    }

    int dev_changed = strcmp(devb, g_hs_dev) != 0;
    int dns_changed = strcmp(dnsb, g_hs_dns) != 0;

    g_hs_repaired = dev_changed || dns_changed || !g_hs_active;

    /* 建链（已存在返回 1，忽略） */
    IPT("nat", "-N", HS_POST);
    IPT("nat", "-N", HS_PRE);
    IPT("filter", "-N", HS_FWD);

    /* 键变化：链里只有本模块的规则，整链清空后重建 */
    if (dev_changed) {
        IPT("nat", "-F", HS_POST);
        IPT("filter", "-F", HS_FWD);
    }
    if (dns_changed)
        IPT("nat", "-F", HS_PRE);

    /* 挂到内建链（netd 刷表后下一轮自动补回） */
    if (IPT("nat", "-C", "POSTROUTING", "-j", HS_POST)) {
        if (IPT("nat", "-I", "POSTROUTING", "1", "-j", HS_POST) != 0) {
            logmsg_key("hs|ipt-fail",
                       "WARN: hotspot: iptables 插入跳转失败（iptables 不可用或被 SELinux 拦？）");
        } else {
            g_hs_repaired = 1;
        }
    }
    if (IPT("nat", "-C", "PREROUTING", "-i", hs, "-j", HS_PRE)) {
        IPT("nat", "-I", "PREROUTING", "1", "-i", hs, "-j", HS_PRE);
        g_hs_repaired = 1;
    }
    if (IPT("filter", "-C", "FORWARD", "-j", HS_FWD)) {
        IPT("filter", "-I", "FORWARD", "1", "-j", HS_FWD);
        g_hs_repaired = 1;
    }

    /* SNAT：客户端私网地址换成 APN 口地址 */
    if (IPT("nat", "-C", HS_POST, "-o", devb, "-j", "MASQUERADE")) {
        IPT("nat", "-A", HS_POST, "-o", devb, "-j", "MASQUERADE");
        g_hs_repaired = 1;
    }

    /* DNS 劫持：热点没有上游时 dnsmasq 的 forwarder 为空，客户端问网关必然超时；
     * 直接把 53 端口改投运营商 DNS（原生写在 net.<if>.dns1 里），走同一个 NAT 出口。 */
    if (dnsb[0]) {
        if (IPT("nat", "-C", HS_PRE, "-p", "udp", "--dport", "53", "-j", "DNAT", "--to-destination", dnsb)) {
            IPT("nat", "-A", HS_PRE, "-p", "udp", "--dport", "53", "-j", "DNAT", "--to-destination", dnsb);
            g_hs_repaired = 1;
        }
        if (IPT("nat", "-C", HS_PRE, "-p", "tcp", "--dport", "53", "-j", "DNAT", "--to-destination", dnsb)) {
            IPT("nat", "-A", HS_PRE, "-p", "tcp", "--dport", "53", "-j", "DNAT", "--to-destination", dnsb);
            g_hs_repaired = 1;
        }
    }

    /* 转发放行（插在 FORWARD 首位的自定义链里，避免被后面的 REJECT 拦掉） */
    if (IPT("filter", "-C", HS_FWD, "-i", hs, "-o", devb, "-j", "ACCEPT")) {
        IPT("filter", "-A", HS_FWD, "-i", hs, "-o", devb, "-j", "ACCEPT");
        g_hs_repaired = 1;
    }
    if (IPT("filter", "-C", HS_FWD, "-i", devb, "-o", hs,
            "-m", "conntrack", "--ctstate", "ESTABLISHED,RELATED", "-j", "ACCEPT")) {
        IPT("filter", "-A", HS_FWD, "-i", devb, "-o", hs,
            "-m", "conntrack", "--ctstate", "ESTABLISHED,RELATED", "-j", "ACCEPT");
        g_hs_repaired = 1;
    }

    /* 原生 ip rule 若是按 fwmark/iif lo 限定的，转发流量进不了目标表：补一条 iif 规则 */
    if (C.hotspot_rule) {
        int present = hs_rule_present(hs, tbl);
        if (present == 0) {
            char pref[12];
            snprintf(pref, sizeof(pref), "%d", C.hotspot_rule_pref);
            const char *r[] = { C.ip_bin, "rule", "add", "iif", hs, "lookup", tbl, "pref", pref, NULL };
            if (run_argv(r) == 0) {
                logmsg("HOTSPOT rule: iif %s lookup %s", hs, tbl);
                g_hs_repaired = 1;
            }
        }
    }

    /* 回程路由（HOTSPOT_ROUTE=1）：目标表只有 default 指向 APN 时，目的为热点
     * 客户端的回包会命中 default 被送回 APN（表 20 的优先级早于 main，热点网段
     * 只在 main 表里）。把热点网段写进目标表，回包就能经热点口送回客户端；
     * 与 NAT/DNS 同生命周期。 */
    if (subnet[0]) {
        int present = hs_route_present(subnet, hs, tbl);
        if (present != 1) {
            const char *r[] = { C.ip_bin, "-4", "route", "replace", subnet,
                                "dev", hs, "table", tbl, NULL };
            if (run_argv(r) == 0) {
                logmsg("HOTSPOT route: %s dev %s table %s", subnet, hs, tbl);
                g_hs_repaired = 1;
                g_hs_route_owned = 1;
            } else {
                g_hs_route_owned = 0;
                logmsg_key("hs|route-fail",
                           "WARN: hotspot: 回程路由写入失败（ip route replace）");
            }
        }
    } else {
        g_hs_route_owned = 0;
    }
    snprintf(g_hs_subnet, sizeof(g_hs_subnet), "%s", subnet);

    if (!g_hs_active)
        logmsg("HOTSPOT on: %s -> %s dns=%s", hs, devb, dnsb[0] ? dnsb : "(none)");

    g_hs_active = 1;
    snprintf(g_hs_dev, sizeof(g_hs_dev), "%s", devb);
    snprintf(g_hs_dns, sizeof(g_hs_dns), "%s", dnsb);

    /* 落标记：下次启动即使 HOTSPOT_NAT 已改回 0，也知道要清一次残留规则；
     * 同时记下本模块写入的回程网段，重启后据此清理，不会误删系统自带路由。 */
    FILE *mk = fopen(HS_MARK, "w");
    if (mk) {
        if (g_hs_route_owned && g_hs_subnet[0])
            fprintf(mk, "%s\n", g_hs_subnet);
        fclose(mk);
    }

    /* 只在下发/修补之后安排有限次复核（默认 3 次 × 30s），过后回到纯事件驱动，
     * 不再周期性唤醒 CPU；普通事件只补 1 次复核，防止 netd 恰好随后刷表。 */
    if (g_hs_repaired)
        g_hs_verify = C.hotspot_recheck_times;
    else if (!g_hs_reverifying && g_hs_verify == 0)
        g_hs_verify = 1;   /* 真实事件触发过一次 no-op tick，补 1 次复核 */
}

/* 撤掉热点兜底：删跳转 → 清空并删链 → 删 ip rule 与回程路由（全部尽力而为，失败不报错）。
 * 参数：无
 * 返回：无 */
static void hotspot_cleanup(void)
{
    const char *hs = C.hotspot_if;
    char tbl[12];
    snprintf(tbl, sizeof(tbl), "%d", C.table_veh);

    if (C.dry) {
        if (g_hs_active)
            logmsg("[dry] hotspot: cleanup");
        g_hs_active = 0;
        g_hs_verify = 0;
        g_hs_dev[0] = 0;
        g_hs_dns[0] = 0;
        g_hs_subnet[0] = 0;
        g_hs_route_owned = 0;
        return;
    }

    for (int i = 0; i < 3; i++)
        if (IPT("nat", "-D", "POSTROUTING", "-j", HS_POST))
            break;
    for (int i = 0; i < 3; i++)
        if (IPT("nat", "-D", "PREROUTING", "-i", hs, "-j", HS_PRE))
            break;
    for (int i = 0; i < 3; i++)
        if (IPT("filter", "-D", "FORWARD", "-j", HS_FWD))
            break;

    IPT("nat", "-F", HS_POST);
    IPT("nat", "-X", HS_POST);
    IPT("nat", "-F", HS_PRE);
    IPT("nat", "-X", HS_PRE);
    IPT("filter", "-F", HS_FWD);
    IPT("filter", "-X", HS_FWD);

    /* 无条件尝试删除（-D/-del 不存在时本就返回非 0）：开关从 1 改成 0 后也要能把旧规则清掉 */
    {
        const char *r[] = { C.ip_bin, "rule", "del", "iif", hs, "lookup", tbl, NULL };
        for (int i = 0; i < 3; i++)
            if (run_argv(r) != 0)
                break;
    }

    /* 回程路由按 HOTSPOT_ROUTE 清理；只删本模块写入过的网段（当前进程记录
     * 或 HS_MARK 中的网段），避免误删系统自带路由。 */
    if (C.hotspot_route) {
        char mark_subnet[32] = "";
        FILE *mf = fopen(HS_MARK, "r");
        if (mf) {
            if (fgets(mark_subnet, sizeof(mark_subnet), mf))
                mark_subnet[strcspn(mark_subnet, "\r\n")] = 0;
            fclose(mf);
        }
        char subnet[32] = "";
        if (g_hs_route_owned && g_hs_subnet[0])
            snprintf(subnet, sizeof(subnet), "%s", g_hs_subnet);
        else if (mark_subnet[0])
            snprintf(subnet, sizeof(subnet), "%s", mark_subnet);
        if (subnet[0]) {
            const char *d[] = { C.ip_bin, "-4", "route", "del", subnet,
                                "dev", hs, "table", tbl, NULL };
            run_argv(d);
        }
    }
    unlink(HS_MARK);

    if (g_hs_active)
        logmsg("HOTSPOT off");
    g_hs_active = 0;
    g_hs_verify = 0;
    g_hs_dev[0] = 0;
    g_hs_dns[0] = 0;
    g_hs_subnet[0] = 0;
    g_hs_route_owned = 0;
}

/* 每轮维护后调用：热点开着、且目标表 default 正是本模块为 APN 写的那条（want 非空）
 * 才下发兜底；任一条件不满足就撤回（例如 WiFi 让位后热点应改走原生上游）。
 * 参数：want - 本轮决定写进目标表的 dev（空 = 本模块不该占用该表）
 * 返回：无 */
static void hotspot_tick(const char *want)
{
    if (!C.hotspot_nat)
        return;

    if (want && *want && hotspot_iface_ready()) {
        char dns[64];
        hotspot_dns_for(want, dns, sizeof(dns));

        /* 快速路径：已在生效、上行口和 DNS 都没变、锚点跳转和回程路由都还在，
         * 就不必重跑整套幂等检查（-C 有 8 次 fork）。任一被 netd 之类清掉时走完整 apply。
         * 定时复核（hotspot_reverify）仍会完整核对，补上链内规则丢失的情况。 */
        char tbl[12];
        snprintf(tbl, sizeof(tbl), "%d", C.table_veh);
        if (g_hs_active && !strcmp(want, g_hs_dev) && !strcmp(dns, g_hs_dns) &&
            IPT("nat", "-C", "POSTROUTING", "-j", HS_POST) == 0 &&
            (!g_hs_subnet[0] || hs_route_present(g_hs_subnet, C.hotspot_if, tbl) == 1))
            return;

        hotspot_apply(want, dns);
    } else if (g_hs_active) {
        hotspot_cleanup();
    }
}

/* 定时复核：netd 在 tetherStart/Stop 时会刷表，把我们的跳转一起清掉；
 * 这里只补齐跳转/规则（键没变就不会重建链），不做全量 tick，避免日志刷屏。
 * 参数：无
 * 返回：无 */
static void hotspot_reverify(void)
{
    if (!C.hotspot_nat || !g_hs_active || !g_hs_dev[0])
        return;
    if (!hotspot_iface_ready())
        return;
    g_hs_reverifying = 1;
    hotspot_apply(g_hs_dev, g_hs_dns);
    g_hs_reverifying = 0;
}

/* 刷新接口/表名缓存：WiFi 表号（成功则缓存，失败下次重试）、WiFi 接口索引。
 * 参数：无
 * 返回：无 */
static void refresh_ifaces(void)
{
    /* WIFI_IF 通常是网口名（wlan0），本身不是 rt_tables 里的表名，解析必然失败；
     * 允许重试以容忍 rt_tables 延迟加载（SELinux），但失败 3 次后就不再每 tick 白读文件。
     * 真正的 WiFi 上游判定靠下面的 wifi_idx，表名只是补充。 */
    if (g_wifi_table <= 0 && g_wifi_table_tries < 3) {
        g_wifi_table_tries++;
        g_wifi_table = resolve_table(C.wifi_if);
    }
    g_wifi_idx = (int)if_nametoindex(C.wifi_if);
}

/* 策略层：算出「应该把哪条 default 放进目标表」，空 want = 应该撤掉。
 *   1) ifname 必须非空且接口真实存在；2) 接口必须已配置 IPv4 地址（在线判定）；
 *   3) WIFI_YIELD=1 时 WiFi 有上游就让位。
 * 参数：s - 扫描状态（含 wifi_has_default）；apn_if - APN 的 ifname 属性值；
 *       apn_has_ipv4 - 接口是否已配置 IPv4 地址；
 *       want - 输出：期望 dev（空 = 撤）；wantlen - want 大小；why - 输出：决策原因
 * 返回：无 */
static void decide(const scan_t *s, const char *apn_if, int apn_has_ipv4,
                   char *want, size_t wantlen, const char **why)
{
    want[0] = 0;

    if (!apn_if[0]) {
        *why = "no-ifname";
        return;
    }
    if (if_nametoindex(apn_if) <= 0) {
        *why = "if-gone";
        return;
    }
    if (!apn_has_ipv4) {
        *why = "apn-down";
        return;
    }
    if (C.wifi_yield && s->wifi_has_default) {
        *why = "wifi-up";
        return;
    }

    snprintf(want, wantlen, "%s", apn_if);
    *why = "ok";
}

/* 执行一轮维护：刷新接口 → 扫描路由 → 决策 → 收敛 default。
 * 参数：无
 * 返回：无 */
static void tick(void)
{
    refresh_ifaces();
    g_keep_seen = 0;   /* 本次 tick 是否仍处于某个 KEEP 状态 */

    scan_t s;
    memset(&s, 0, sizeof(s));
    s.table_veh = C.table_veh;
    s.wifi_table = g_wifi_table;
    s.wifi_idx = g_wifi_idx;
    if (dump_routes(scan_cb, &s) != 0) {
        /* 状态未知：跳过本次决策，等下一个事件，避免拿空状态误判 */
        logmsg("TICK skip: dump_routes failed");
        return;
    }

    char apn_if[PROP_MAX];
    apn_ifname(apn_if, sizeof(apn_if));

    int apn_has_ipv4 = (apn_if[0] && iface_has_ipv4(apn_if));

    char want[IFNAMSIZ] = "";
    const char *why = "";
    decide(&s, apn_if, apn_has_ipv4, want, sizeof(want), &why);

    scan_t after = s;
    if (ensure_default(C.table_veh, want, s.veh_dev, s.veh_proto)) {
        memset(&after, 0, sizeof(after));
        after.table_veh = C.table_veh;
        after.wifi_table = g_wifi_table;
        after.wifi_idx = g_wifi_idx;
        dump_routes(scan_cb, &after);
    }

    char lbbuf[32];
    logmsg("TICK if=%s ipv4=%s wifi=%s %s=%s why=%s",
           apn_if[0] ? apn_if : "(none)",
           apn_has_ipv4 ? "yes" : "no",
           s.wifi_has_default ? "yes" : "no",
           tlabel(lbbuf, sizeof(lbbuf), C.table_veh),
           after.veh_dev[0] ? after.veh_dev : "(none)", why);

    /* 热点兜底：只有目标表里那条 default 真的是本模块为 APN 写的（after.veh_dev 与
     * want 一致）才补 NAT/DNS。只看 want 会在 add 模式（表里已有别人的 default）或
     * SET 失败时误下发——流量根本不走那条 dev，NAT 也就匹配不上。 */
    hotspot_tick((want[0] && !strcmp(after.veh_dev, want)) ? after.veh_dev : "");

    if (!g_keep_seen)
        log_key_clear("keep|");   /* KEEP 状态已消失：下次再出现时重新记一条 */
}

/* ---------------- status ---------------- */

/* 把日志文件末尾 n 行打印到 stdout。
 * 参数：n - 打印行数（上限 32）
 * 返回：无 */
static void tail_log(int n)
{
    FILE *f = fopen(C.log_path, "r");
    if (!f)
        return;
    if (n > 32)
        n = 32;
    if (n <= 0)
        return;

    char ring[32][1024];
    int cnt = 0;
    while (fgets(ring[cnt % n], sizeof(ring[0]), f))
        cnt++;
    fclose(f);

    int start = cnt > n ? cnt - n : 0;
    for (int i = start; i < cnt; i++)
        fputs(ring[i % n], stdout);
}

/* 只读体检：打印 APN 接口与 IPv4 状态、WiFi 上游、目标表 default 等诊断信息。
 * 参数：无
 * 返回：无 */
static void status(void)
{
    char ifn[PROP_MAX];

    logmsg("---- status (dry=%d) ----", C.dry);

    apn_ifname(ifn, sizeof(ifn));
    logmsg("APN %s: if=%s ipv4=%s", C.apn,
           ifn[0] ? ifn : "(empty)",
           (ifn[0] && iface_has_ipv4(ifn)) ? "yes" : "no");

    scan_t s;
    scan_once(&s);
    logmsg(s.wifi_has_default ? "wifi_up=yes" : "wifi_up=no");
    char lbbuf[32];
    const char *label = tlabel(lbbuf, sizeof(lbbuf), C.table_veh);
    logmsg("target %s (wifi_yield=%s)", label,
           C.wifi_yield ? "on" : "off");
    if (s.veh_dev[0])
        logmsg("%s default: %s proto=%d%s", label, s.veh_dev, s.veh_proto,
               s.veh_proto == RTPROT_STATIC ? " (static，本模块所写)" : "");
    else
        logmsg("%s default: (none)", label);

    if (C.hotspot_nat) {
        char dns[64] = "";
        if (ifn[0])
            hotspot_dns_for(ifn, dns, sizeof(dns));
        logmsg("hotspot: if=%s up=%s rule=%s route=%s dns=%s",
               C.hotspot_if,
               hotspot_iface_ready() ? "yes" : "no",
               C.hotspot_rule ? "on" : "off",
               C.hotspot_route ? "on" : "off",
               dns[0] ? dns : "(none)");
    } else {
        logmsg("hotspot: off (HOTSPOT_NAT=0)");
    }
}

/* ---------------- 单实例锁（mkdir + pid 存活检测） ---------------- */

static int g_locked = 0;

/* 获取单实例锁（mkdir 原子目录 + pid 存活检测）；残留锁自动接管。
 * 锁放在 tmpfs（重启清空），跨重启不会残留，故只需 pid 存活检测即可。
 * 参数：无
 * 返回：1 = 拿到锁；0 = 已有实例在运行；-1 = 建锁失败（权限/只读/磁盘等）。
 *       注意：失败会打 ERROR 日志并区分于「另一个实例」，避免误报。 */
static int acquire_lock(void)
{
    char path[300];
    snprintf(path, sizeof(path), "%s/pid", C.lock_dir);

    int rc = mkdir(C.lock_dir, 0755);
    if (rc != 0 && errno != EEXIST) {
        /* 写不进去（EROFS/EACCES/ENOSPC…），不是「另一个实例」 */
        logmsg("ERROR: 建锁目录 %s 失败（%d: %s），无法启动", C.lock_dir, errno, strerror(errno));
        return -1;
    }
    if (rc == 0) {
        FILE *f = fopen(path, "w");
        if (f) {
            fprintf(f, "%d\n", (int)getpid());
            fclose(f);
        }
        g_locked = 1;
        return 1;
    }

    int old = 0;
    FILE *f = fopen(path, "r");
    if (f) {
        fscanf(f, "%d", &old);
        fclose(f);
    }

    if (old > 1 && kill(old, 0) == 0)
        return 0;   /* 还活着 */

    /* 残留锁（同一次开机内异常退出）：清掉重来 */
    logmsg("WARN: 接管残留锁（上次实例可能异常退出）");
    unlink(path);
    rmdir(C.lock_dir);
    if (mkdir(C.lock_dir, 0755) != 0) {
        logmsg("ERROR: 接管锁目录 %s 失败（%d: %s）", C.lock_dir, errno, strerror(errno));
        return -1;
    }

    f = fopen(path, "w");
    if (f) {
        fprintf(f, "%d\n", (int)getpid());
        fclose(f);
    }
    g_locked = 1;
    return 1;
}

/* 释放单实例锁（删 pid 文件 + 删锁目录）。
 * 参数：无
 * 返回：无 */
static void release_lock(void)
{
    if (!g_locked)
        return;
    char path[300];
    snprintf(path, sizeof(path), "%s/pid", C.lock_dir);
    unlink(path);
    rmdir(C.lock_dir);
    g_locked = 0;
}

/* ---------------- 主循环 ---------------- */

static volatile int g_stop = 0;
/* 信号处理器：置 g_stop=1，让主循环退出。
 * 参数：sig - 信号编号（未使用）
 * 返回：无 */
static void on_sig(int sig)
{
    (void)sig;
    g_stop = 1;
}

/* 判断一条 netlink 事件是否与「目标表 / WiFi 网口 / APN 网口」相关，需要触发维护。
 * 参数：h - netlink 报文头
 * 返回：1 = 相关；0 = 无关（忽略） */
static int msg_relevant(struct nlmsghdr *h)
{
    switch (h->nlmsg_type) {
    case RTM_NEWROUTE:
    case RTM_DELROUTE: {
        struct rtmsg *rtm = (struct rtmsg *)NLMSG_DATA(h);
        if (rtm->rtm_family != AF_INET)
            return 0;
        int table = rtm->rtm_table;
        int oif = 0;
        int alen = RTM_PAYLOAD(h);
        for (struct rtattr *rta = RTM_RTA(rtm); RTA_OK(rta, alen); rta = RTA_NEXT(rta, alen)) {
            if (rta->rta_type == RTA_TABLE)
                table = (int)*(uint32_t *)RTA_DATA(rta);
            else if (rta->rta_type == RTA_OIF)
                oif = (int)*(uint32_t *)RTA_DATA(rta);
        }
        if (table == C.table_veh)
            return 1;
        if (g_wifi_idx > 0 && oif == g_wifi_idx)
            return 1;
        if (g_wifi_table > 0 && table == g_wifi_table)
            return 1;
        for (int i = 0; i < C.watch_tables_n; i++)   /* WATCH_TABLES 额外监听的表 */
            if (table == C.watch_tables[i])
                return 1;
        return 0;
    }
    case RTM_NEWLINK:
    case RTM_DELLINK:
        return 1;   /* 网口上下线（APN 起/停、WiFi 起停）必看，事件很少 */
    case RTM_NEWADDR:
    case RTM_DELADDR: {
        struct ifaddrmsg *ifa = (struct ifaddrmsg *)NLMSG_DATA(h);
        /* 地址事件只看 IPv4：APN / WiFi 的上下线必然带 IPv4 地址变化，够用；
         * IPv6 隐私临时地址小时级轮换、VPN 的 IPv6 地址抖动都不再唤醒（每次唤醒=一趟全表 dump）。
         * 不按接口名过滤，避免 IFNAMSIZ 解析/属性滞后带来漏事件的风险——IPv4 地址事件本来就少。 */
        return ifa->ifa_family == AF_INET;
    }
    default:
        return 0;
    }
}

/* 排空 netlink socket 里待读的事件，若其中有关相关事件则置 *relevant=1。
 * 参数：mon - netlink socket；relevant - 输出：是否有相关事件
 * 返回：无 */
static void drain_and_mark(int mon, int *relevant)
{
    char buf[4096];
    for (;;) {
        ssize_t n = recv(mon, buf, sizeof(buf), MSG_DONTWAIT);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            if (errno == ENOBUFS) {
                logmsg("WARN: netlink ENOBUFS，内核丢过事件，强制重扫");
                *relevant = 1;
            }
            break;
        }
        if (n == 0)
            break;
        ssize_t rem = n;
        for (struct nlmsghdr *h = (struct nlmsghdr *)buf; NLMSG_OK(h, (unsigned)rem);
             h = NLMSG_NEXT(h, rem)) {
            if (msg_relevant(h))
                *relevant = 1;
        }
    }
}

/* 取 CLOCK_MONOTONIC 单调时钟的毫秒时间戳。
 * 参数：无
 * 返回：当前毫秒时间 */
static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* 返回要订阅的 rtnetlink 多播组掩码：IPv4 路由 + 链路 + IPv4 地址。
 * 参数：无
 * 返回：多播组掩码 */
static int mon_groups(void)
{
    return RTMGRP_IPV4_ROUTE | RTMGRP_LINK | RTMGRP_IPV4_IFADDR;
}

/* 主循环：netlink 事件驱动，相关事件去抖后 tick；netlink 不可用时退化 POLL_INTERVAL 轮询。
 * 参数：无
 * 返回：无 */
static void daemon_loop(void)
{
    int mon = nl_open(mon_groups());
    if (mon < 0)
        logmsg("WARN: netlink monitor open failed (%d), fall back to polling", -errno);

    tick();   /* 先收敛一次（tick 内部会 refresh_ifaces） */

    while (!g_stop) {
        if (mon < 0) {   /* netlink 不可用：只剩轮询 */
            sleep((unsigned)C.poll_interval);
            tick();
            continue;
        }

        /* 纯事件驱动：无限阻塞，相关事件到来才被唤醒。
         * 刚下发/修补过热点兜底时才带超时（HOTSPOT_RECHECK_SEC 秒），做少量复核
         * （HOTSPOT_RECHECK_TIMES 次）后自动回到无限阻塞，避免长期周期性唤醒 CPU。 */
        struct pollfd pfd = { .fd = mon, .events = POLLIN };
        int timeout = (C.hotspot_nat && g_hs_active && g_hs_verify > 0) ? C.hotspot_recheck_sec * 1000 : -1;
        int r = poll(&pfd, 1, timeout);

        if (r == 0) {   /* 超时：只复核热点兜底 */
            if (g_hs_verify > 0)
                g_hs_verify--;
            hotspot_reverify();
            continue;
        }

        if (r < 0) {
            if (errno == EINTR)
                continue;   /* 被信号打断，回到 while 检查 g_stop */
            logmsg("WARN: poll error (%d), reopen netlink", -errno);
            close(mon);
            mon = nl_open(mon_groups());
            continue;
        }

        int relevant = 0;
        drain_and_mark(mon, &relevant);
        if (!relevant)
            continue;        /* 不相关的事件不唤醒维护逻辑 */

        /* 合并突发（一次变更常带多条报文），150ms 后只维护一次 */
        struct timespec ts = {.tv_sec = C.debounce_ms / 1000,
                              .tv_nsec = (long)(C.debounce_ms % 1000) * 1000000L};
        nanosleep(&ts, NULL);
        int ignored = 0;
        drain_and_mark(mon, &ignored);

        tick();
    }

    if (mon >= 0)
        close(mon);
}

/* ---------------- main ---------------- */

/* 打印用法说明。
 * 参数：argv0 - 程序名
 * 返回：无 */
static void usage(const char *argv0)
{
    printf("用法: %s [status|--help]\n"
           "  无参数       常驻（service.sh 拉起）\n"
           "  status       只读体检\n"
           "  演练：以 DRY=1 启动常驻（只打 [dry] 计划，不改路由）\n"
           "  配置文件路径由 CONF 环境变量指定（KEY=VAL 语法）\n", argv0);
}

/* 入口：读配置 → 分发 status / 常驻两种模式。
 * 参数：argc/argv - 命令行参数
 * 返回：0 正常退出 */
int main(int argc, char **argv)
{
    load_conf();
    load_env();
    own_load();   /* 认领值读入内存，之后只有变化才落盘 */

    /* 防呆 */
    if (C.poll_interval < 1) C.poll_interval = 1;
    if (C.table_veh <= 0) {
        logmsg("WARN: TABLE_VEH 无效，回退默认 20");
        C.table_veh = 20;
    }

    if (argc >= 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) {
        usage(argv[0]);
        return 0;
    }

    if (argc >= 2 && !strcmp(argv[1], "status")) {
        g_echo = 1;
        status();
        printf("---- 最近日志 ----\n");
        tail_log(15);
        return 0;
    }

    /* status 以外的任何参数都视为误用：打印用法退出，避免拼错后静默变成常驻 */
    if (argc >= 2) {
        usage(argv[0]);
        return 2;
    }

    /* 常驻 */
    int lr = acquire_lock();
    if (lr <= 0) {
        if (lr == 0)
            printf("another instance is running\n");
        else
            printf("lock init failed, see %s\n", C.log_path);
        return (lr < 0) ? 1 : 0;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;   /* 不设 SA_RESTART，poll/recv 会被打断，便于快速退出 */
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    atexit(release_lock);

    log_init_rotate();   /* 启动时设日志锚点，超阈值则截断 */

    char lbbuf[32];
    logmsg("==== v2 start: %s <- %s, dry=%d ====",
           tlabel(lbbuf, sizeof(lbbuf), C.table_veh), C.apn, C.dry);
    if (!C.wifi_yield)
        logmsg("NOTE: WIFI_YIELD=0，WiFi 有上游也不让位");
    if (C.set_mode)
        logmsg("NOTE: SET_MODE=add，目标表已有 default 时不覆盖");
    /* 上次跑过（还留着标记）也要清一次：否则把 HOTSPOT_NAT 改回 0 后，
     * 上次异常退出残留的链/跳转/ip rule 会一直生效，等于关不掉。 */
    if (C.hotspot_nat || access(HS_MARK, F_OK) == 0)
        hotspot_cleanup();
    if (C.hotspot_nat)
        logmsg("NOTE: HOTSPOT_NAT=1，热点口 %s 上线时补 NAT/DNS 兜底", C.hotspot_if);

    daemon_loop();

    if (C.hotspot_nat || access(HS_MARK, F_OK) == 0)
        hotspot_cleanup();   /* 正常退出时把兜底规则一并撤掉 */

    logmsg("==== stop ====");
    release_lock();
    return 0;
}
