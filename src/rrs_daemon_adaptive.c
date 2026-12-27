/*
 * rrs_daemon_adaptive.c
 * 全局动态高刷 daemon（自动适配版）
 *
 * 与初版 RRS_Daemon 的区别：
 *   1) 刷新率档位不写死：启动时解析 `cmd display get-displays` 的
 *      sfModeId/fps 表，运行时按本机实际模式选档；
 *   2) 上限自动取：优先 device_features 的 support_max_fps（可选，
 *      默认取本机最高模式），智能模式自动选 top/mid(<=120)/low(<=60)；
 *   3) 触摸设备自动识别：解析 /proc/bus/input/devices，用 EVIOCGBIT
 *      验证 EV_ABS + ABS_MT_POSITION_X，优先真正的多点触摸屏；
 *   4) 触摸采样率默认不碰（本机系统已按模式映射），只有配置开启且
 *      回读验证生效时才写；
 *   5) 刷新率下发失败会回退到 DisplayManager；
 *   6) 退出时恢复原刷新率与改动过的 settings。
 *
 * 构建：zig cc -target aarch64-linux-musl -static -O2 -pthread
 * 配置：/data/adb/RRS/config   （键=值，见 load_config）
 * 日志：/data/adb/RRS/rrs.log
 */

#define _GNU_SOURCE
#define MAX_APPS 512
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

#define LOG_PATH      "/data/adb/RRS/rrs.log"
#define CONFIG_PATH   "/data/adb/RRS/config"
#define CAPS_PATH     "/data/adb/RRS/caps.conf"
#define RATE_BACKUP_PATH "/data/adb/RRS/settings_backup"
#define MAX_MODES     32
#define MAX_IDEV      32

typedef struct {
    int fps;
    int sf;       /* SurfaceFlinger sfModeId（1035 的参数） */
    int fw;       /* framework Display.Mode id */
    int w, h;
} Mode;

static Mode g_modes[MAX_MODES];
static int g_nmodes;
static int g_display_id = 0;
static int g_sf_auto_offset = -1;   /* Xiaomi: fw-1；ColorOS: fw */
static int g_top = -1, g_mid = -1, g_low = -1;
static int g_tiers[8];
static int g_ntiers;
static int g_delays[8] = { 1000, 2000, 2000, 2000, 2000, 2000, 2000, 2000 };
static int g_support_cap = 0;
static int g_cur_fps = -1;
static int g_orig_sf = -1;

static volatile int g_stop;
static volatile int g_screen_reapply;
static int g_user = 0;
static int g_inotify_fd = -1;
static int g_wake_wr = -1;   /* fg_thread 唤醒主循环的管道写端 */
static pid_t g_logcat_pid = -1;
static volatile int g_screen_on = 1;     /* 当前屏幕是否亮着（screen_toggled 监听） */
static int g_no_meta_overlay;            /* KernelSU 无元模块：/odm 文件未被挂载 */
static int g_touch_fd = -1;
static char g_touch_path[64];

static pthread_mutex_t g_log_lock;
static int g_log_fd = -1;
static long g_log_size;
static pthread_mutex_t g_ext_lock;
static char g_ext[MAX_APPS][128];
static int g_ext_fps[MAX_APPS];              /* 0=全局 -1=top -3=多档 >0=帧率 */
#define APP_TIERS_MAX 8
static int g_ext_tiers[MAX_APPS][APP_TIERS_MAX]; /* 多档（智能）时使用 */
static int g_ext_delays[MAX_APPS][APP_TIERS_MAX]; /* 该应用每段停留（ms），可缺省 */
static int g_ext_ndelays[MAX_APPS];
static char g_ext_rate[MAX_APPS][48];            /* 该应用触摸上报率写法，可缺省 */
static int g_ext_ntiers[MAX_APPS];
static unsigned char g_ext_flags[MAX_APPS];
static unsigned char g_ext_game[MAX_APPS];   /* 1=游戏条目（无刷新率） */
#define EXTF_NOGAME 0x01                /* nogame：不当作游戏 */
#define EXTF_GAME   0x02                /* game：即使带刷新率也按游戏处理 */
static int g_ext_count;

static int g_game_front;
static int g_app_fps;                   /* 前台应用单独刷新率：0=全局 -1=top -3=多档 >0=帧率 */
static int g_fg_tiers[APP_TIERS_MAX];   /* 前台应用的多档（智能） */
static int g_fg_delays[APP_TIERS_MAX];  /* 前台应用每段停留（ms），空则用全局 */
static int g_fg_ndelays;
static char g_fg_rate[48];              /* 前台应用上报率写法，空则用全局 */
static int g_fg_ntiers;
static int g_app_state = -1;            /* 应用多档当前下标 */
static long long g_app_next_down;
static char g_fg_pkg[128];
static volatile int g_fg_pending;
static int g_game_active;

/* ---- 配置 ---- */
static int cfg_fps_cap;                 /* 最高刷新率，0 = 本机最高 */
static char cfg_bright_low_mode[8] = "lock";  /* lock = 低亮度锁定单档；dyn = 动态档位 */
static char cfg_anim_boost[8] = "ladder";  /* cap = 本机最高刷新率；ladder = 档位最高档 */
static int cfg_bright_low = 4;   /* 亮度阈值百分比（settings screen_brightness 0－255），0 = 关闭 */
static int cfg_bright_low_cap = 144;    /* 低亮度时刷新率上限(Hz) */
static int g_low_cap;                   /* 当前生效的低亮度上限，0 = 未触发 */
static long long g_low_due;             /* 亮度事件防抖后的检查时间；0 = 无待处理检查 */
static int g_low_active;                /* 低亮度档位表是否已替换 */
static volatile int g_low_reapply;      /* 请求主循环立即重设档位/重放 */
static int g_low_want_cfg;             /* 进入低亮度时的配置上限值，用于判断配置是否改动 */
static int g_bright_ifd = -1;           /* brightness 节点的 inotify fd */
static char g_bright_path[256];         /* /sys/class/backlight/.../brightness */
static char g_bright_max_path[256];     /* /sys/class/backlight/.../max_brightness */
static int g_fg_forced;                /* 当前前台应用锁定的帧率（0 = 未锁定） */
#define TIER_AUTO (-1)                  /* 档位表里的「自适应」项 */
static int g_orig_ntiers;               /* 配置生成的原始档位表（低亮度压缩前） */
static int g_orig_tiers[8];
static int g_orig_delays[8];
static char cfg_smart_tiers[128];            /* 智能模式档位，逗号分隔，空=top/mid/low */
static char cfg_smart_delays[128] = "1000,2000"; /* 每段停留 ms */
static volatile long long g_anim_last;   /* 最近一次动画日志时间 */
static volatile int g_anim_on;           /* 动画加速进行中 */
static int g_anim_saved_fps;             /* 动画前刷新率，0=未知 */
static int g_anim_saved_state = -1;      /* 动画前全局档位 */
static int g_anim_saved_app_state = -1;  /* 动画前应用档位 */
static int g_anim_saved_forced;          /* 动画时的 cur_forced */
static int g_anim_saved_dynamic;         /* 动画时是否多档 */
static volatile long long g_touch_last;  /* 最近一次触摸时间 */
static long long g_touch_next;           /* 下次允许读取触控事件的时间 */
#define TOUCH_POLL_MS 20                 /* 触控事件合并窗口（50Hz） */
static long long g_anim_start;           /* 本次动画加速开始时间 */
static char cfg_sampling[192] = "off";      /* thp_report_rate_normal（默认不改） */
static char cfg_sampling_game[192] = "off";  /* 游戏 */
static int samp_high = 480, samp_low = 240, samp_thresh = 120;
static int samp_fps[16], samp_rate[16], samp_count, samp_all, samp_auto, samp_enable;
static int gsamp_fps[16], gsamp_rate[16], gsamp_count, gsamp_all, gsamp_auto, gsamp_enable;
static char cfg_sampling_node[256];
static char cfg_sampling_cmd[128] = "8 3007 %d 1";
/* 额外采样率写入方案（适配不同触控 IC）：sampling_node2/cmd2 … 4 */
#define SAMP_PROFILES 4
static char cfg_samp_node_x[3][128];
static char cfg_samp_cmd_x[3][128];
static int g_last_samp_rate[2] = { -1, -1 };
static int g_dryrun = 0;
static int g_probe_mode;   /* --probe 只读探测，不写日志 */
static int g_ignore_touch = 0;          /* 调试：忽略触摸事件，便于验证降档 */
static int cfg_log = 0;                 /* 默认关闭；1=写日志 */

static int g_touch_contact_cap;        /* 0=无接触事件（退化为任意事件即触摸）1=有 */
static int cfg_auto_gamelist = 1;       /* 启动时自动生成本机游戏列表 */
static char cfg_game_fps[16] = "top";  /* 游戏刷新率策略：top(默认)/dyn/数值 */

/* 保存被模块改写前的 is_smart_fps，退出时恢复（空串表示原本是 null） */
static char g_orig_smart[8];
static int g_saved_settings = 0;
static int g_changed_settings = 0;
static int g_changed_pref = 0;

/* ---- 兼容性自检（安装时一次，之后由 WebUI 手动重检） ---- */
static char g_family[16] = "other";      /* xiaomi / oplus / vivo / other */
static int g_caps_sf;                    /* SurfaceFlinger 1035 可用 */
static int g_caps_dm;                    /* DisplayManager preferred mode 可用 */
static int g_caps_native_max;            /* mLockedMaxRefreshRate */
static int g_caps_panel_max;             /* 面板/模式表最高 */
static char g_caps_vendor_keys[512];     /* ns:key,ns:key */
static char g_caps_touch_node[256];      /* 可写采样率节点 */
static int g_caps_touch_writable;
static char g_caps_touch_input[64];      /* 实际触摸 input 设备 */

/* ===================== 基础工具 ===================== */

static long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void log_msg(const char *fmt, ...)
{
    if (!cfg_log || g_probe_mode)
        return;

    char msg[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    time_t t = time(NULL);
    struct tm tm;
    localtime_r(&t, &tm);

    pthread_mutex_lock(&g_log_lock);
    /* 文件被删除/替换（如 WebUI 删日志）时自动重开，否则会一直写进已删除的 inode */
    if (g_log_fd >= 0) {
        struct stat fst, pst;
        if (fstat(g_log_fd, &fst) == 0 &&
            (fst.st_nlink == 0 ||
             (stat(LOG_PATH, &pst) == 0 &&
              (pst.st_ino != fst.st_ino || pst.st_dev != fst.st_dev)))) {
            close(g_log_fd);
            g_log_fd = -1;
            g_log_size = 0;
        }
    }
    if (g_log_fd < 0) {
        g_log_fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (g_log_fd >= 0) {
            struct stat st;
            g_log_size = (stat(LOG_PATH, &st) == 0) ? (long)st.st_size : 0;
        }
    }

    char line[640];
    int n = snprintf(line, sizeof line, "%04d-%02d-%02d %02d:%02d:%02d %s\n",
                     tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                     tm.tm_hour, tm.tm_min, tm.tm_sec, msg);
    if (n > 0) {
        if (g_log_fd >= 0 && g_log_size + n > 262144) {   /* 轮转 */
            close(g_log_fd);
            g_log_fd = -1;
            char old[128];
            snprintf(old, sizeof old, "%s.1", LOG_PATH);
            rename(LOG_PATH, old);
            g_log_size = 0;
        }
        if (g_log_fd < 0)
            g_log_fd = open(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (g_log_fd >= 0) {
            if (write(g_log_fd, line, (size_t)n) == n) {
                g_log_size += n;
            } else {
                close(g_log_fd);
                g_log_fd = -1;
            }
        }
    }
    pthread_mutex_unlock(&g_log_lock);

    fprintf(stderr, "RRS: %s\n", msg);
}

static char *trim(char *s)
{
    char *p = s;
    while (*p && isspace((unsigned char)*p))
        p++;
    char *e = p + strlen(p);
    while (e > p && isspace((unsigned char)e[-1]))
        *--e = '\0';
    return p;
}

static int read_file(const char *path, char *buf, size_t sz)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL)
        return -1;
    size_t n = fread(buf, 1, sz - 1, f);
    fclose(f);
    buf[n] = '\0';
    return (int)n;
}

static void rotate_log(void)
{
    struct stat st;
    if (stat(LOG_PATH, &st) == 0 && st.st_size > 262144) {
        char old[256];
        snprintf(old, sizeof old, "%s.1", LOG_PATH);
        rename(LOG_PATH, old);
    }
}

static void load_config(void)
{
    /* 重载时先回到默认值，避免删掉的键仍保留旧值 */
    cfg_fps_cap = 0;
    cfg_bright_low = 4;
    snprintf(cfg_bright_low_mode, sizeof cfg_bright_low_mode, "lock");
    snprintf(cfg_anim_boost, sizeof cfg_anim_boost, "ladder");
    cfg_bright_low_cap = 144;
    cfg_log = 0;
    cfg_auto_gamelist = 1;
    g_last_samp_rate[0] = g_last_samp_rate[1] = -1;
    snprintf(cfg_game_fps, sizeof cfg_game_fps, "top");
    cfg_smart_tiers[0] = '\0';
    snprintf(cfg_smart_delays, sizeof cfg_smart_delays, "1000,2000");
    snprintf(cfg_sampling, sizeof cfg_sampling, "off");
    snprintf(cfg_sampling_game, sizeof cfg_sampling_game, "off");
    cfg_sampling_node[0] = '\0';
    snprintf(cfg_sampling_cmd, sizeof cfg_sampling_cmd, "8 3007 %%d 1");
    memset(cfg_samp_node_x, 0, sizeof cfg_samp_node_x);
    memset(cfg_samp_cmd_x, 0, sizeof cfg_samp_cmd_x);

    FILE *f = fopen(CONFIG_PATH, "r");
    if (f == NULL)
        return;

    char line[256];
    while (fgets(line, sizeof line, f) != NULL) {
        char *s = trim(line);
        if (*s == '\0' || *s == '#')
            continue;
        char *eq = strchr(s, '=');
        if (eq == NULL)
            continue;
        *eq = '\0';
        char *k = trim(s);
        char *v = trim(eq + 1);

        if (strcmp(k, "fps_cap") == 0)
            cfg_fps_cap = atoi(v);
        else if (strcmp(k, "bright_low") == 0) {
            int b = atoi(v);
            if (b < 0) b = 0;
            if (b > 100) b = 100;   /* 系统亮度滑块的百分比 0－100 */
            cfg_bright_low = b;
        }
        else if (strcmp(k, "anim_boost") == 0) {
            if (strcmp(v, "cap") == 0)
                snprintf(cfg_anim_boost, sizeof cfg_anim_boost, "cap");
            else
                snprintf(cfg_anim_boost, sizeof cfg_anim_boost, "ladder");
        }
        else if (strcmp(k, "bright_low_mode") == 0) {
            if (strcmp(v, "dyn") == 0 || strcmp(v, "dynamic") == 0)
                snprintf(cfg_bright_low_mode, sizeof cfg_bright_low_mode, "dyn");
            else
                snprintf(cfg_bright_low_mode, sizeof cfg_bright_low_mode, "lock");
        }
        else if (strcmp(k, "bright_low_cap") == 0) {
            int c = atoi(v);
            if (c > 0)
                cfg_bright_low_cap = c;
        }
        else if (strcmp(k, "log") == 0)
            cfg_log = atoi(v);
        else if (strcmp(k, "auto_gamelist") == 0)
            cfg_auto_gamelist = atoi(v) ? 1 : 0;
        else if (strcmp(k, "smart_tiers") == 0)
            snprintf(cfg_smart_tiers, sizeof cfg_smart_tiers, "%s", v);
        else if (strcmp(k, "smart_delays") == 0) {
            if (v[0])
                snprintf(cfg_smart_delays, sizeof cfg_smart_delays, "%s", v);
        }
        else if (strcmp(k, "game_fps") == 0) {
            if (v[0] && strcmp(v, "off") != 0)
                snprintf(cfg_game_fps, sizeof cfg_game_fps, "%s", v);
        }
        else if (strcmp(k, "thp_report_rate_normal") == 0)
            snprintf(cfg_sampling, sizeof cfg_sampling, "%s", v);
        else if (strcmp(k, "thp_report_rate_game") == 0)
            snprintf(cfg_sampling_game, sizeof cfg_sampling_game, "%s", v);
        else if (strncmp(k, "sampling_node", 13) == 0 && k[13] >= '2' && k[13] <= '4') {
            int i = k[13] - '2';
            snprintf(cfg_samp_node_x[i], sizeof cfg_samp_node_x[i], "%s", v);
        }
        else if (strncmp(k, "sampling_cmd", 12) == 0 && k[12] >= '2' && k[12] <= '4') {
            int i = k[12] - '2';
            snprintf(cfg_samp_cmd_x[i], sizeof cfg_samp_cmd_x[i], "%s", v);
        }
        else if (strcmp(k, "sampling_node") == 0) {
            if (v[0])
                snprintf(cfg_sampling_node, sizeof cfg_sampling_node, "%s", v);
        }
        else if (strcmp(k, "sampling_cmd") == 0) {
            if (v[0])
                snprintf(cfg_sampling_cmd, sizeof cfg_sampling_cmd, "%s", v);
        }
    }
    fclose(f);
}

static int thp_node_writable(void)
{
    /* 节点由安装时检测并写进 config 的 sampling_node；daemon 不再自己探测 */
    return cfg_sampling_node[0] && access(cfg_sampling_node, W_OK) == 0;
}

static void parse_one_sampling(const char *src, int game)
{
    char buf[192];
    snprintf(buf, sizeof buf, "%s", src);
    char *s = trim(buf);

    int *count = game ? &gsamp_count : &samp_count;
    int *all = game ? &gsamp_all : &samp_all;
    int *auto_ = game ? &gsamp_auto : &samp_auto;
    int *enable = game ? &gsamp_enable : &samp_enable;
    int *fpsa = game ? gsamp_fps : samp_fps;
    int *ratea = game ? gsamp_rate : samp_rate;

    *count = 0;
    *all = 0;
    *auto_ = 0;
    *enable = 0;

    if (*s == '\0' || strcasecmp(s, "off") == 0 || strcmp(s, "0") == 0)
        return;
    if (strcasecmp(s, "on") == 0 || strcmp(s, "1") == 0) {
        *enable = 1;
        *auto_ = 1;
        return;
    }
    if (strspn(s, "0123456789") == strlen(s)) {
        int v = atoi(s);
        if (v > 0) {
            *enable = 1;
            *all = v;
        }
        return;
    }

    if (!thp_node_writable()) {
        log_msg("thp_report_rate: per-fps list needs touch_thp_ic_cmd; ignored");
        return;
    }
    char *save = NULL;
    for (char *tok = strtok_r(s, ", ", &save); tok != NULL;
         tok = strtok_r(NULL, ", ", &save)) {
        char *c = strchr(tok, ':');
        if (c == NULL)
            continue;
        *c = '\0';
        int fps = atoi(tok);
        int rate = atoi(c + 1);
        if (fps > 0 && rate > 0 && *count < 16) {
            fpsa[*count] = fps;
            ratea[*count] = rate;
            (*count)++;
        }
    }
    if (*count > 0)
        *enable = 1;
}

static const char *samp_node_of(int i)
{
    if (i == 0)
        return cfg_sampling_node[0] ? cfg_sampling_node : NULL;
    if (i >= 1 && i <= 3 && cfg_samp_node_x[i - 1][0])
        return cfg_samp_node_x[i - 1];
    return NULL;
}

static const char *samp_cmd_of(int i)
{
    if (i == 0)
        return cfg_sampling_cmd[0] ? cfg_sampling_cmd : NULL;
    if (i >= 1 && i <= 3 && cfg_samp_cmd_x[i - 1][0])
        return cfg_samp_cmd_x[i - 1];
    return i == 0 ? NULL : (cfg_sampling_cmd[0] ? cfg_sampling_cmd : NULL);
}

static void parse_sampling_config(void)
{
    parse_one_sampling(cfg_sampling, 0);
    /* 游戏采样率 on=自动：游戏内交给游戏加速侧边栏开关，模块不直写 */
    if (strcmp(cfg_sampling_game, "on") == 0) {
        gsamp_enable = 0;
        gsamp_auto = 0;
    } else {
        parse_one_sampling(cfg_sampling_game, 1);
    }
}

/* ===================== 进程执行 ===================== */

static int run_cap(char *const argv[], char *out, size_t outsz)
{
    if (out != NULL)
        out[0] = '\0';

    int fds[2];
    if (pipe2(fds, O_CLOEXEC) < 0)
        return -1;

    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        dup2(fds[1], STDOUT_FILENO);
        int fd = open("/dev/null", O_WRONLY);
        if (fd >= 0) {
            dup2(fd, STDERR_FILENO);
            close(fd);
        }
        close(fds[1]);
        execvp(argv[0], argv);
        _exit(127);
    }

    close(fds[1]);
    size_t total = 0;
    if (out != NULL && outsz >= 2) {
        for (;;) {
            struct pollfd pr_fd = { fds[0], POLLIN, 0 };
            if (poll(&pr_fd, 1, 3000) <= 0)
                break;   /* 子进程卡住/泄漏管道：不无限等待 */
            ssize_t n = read(fds[0], out + total, outsz - 1 - total);
            if (n <= 0)
                break;
            total += (size_t)n;
            if (total + 1 >= outsz)
                break;
        }
        out[total] = '\0';
    }
    char sink[64];
    for (;;) {
        struct pollfd pr_fd = { fds[0], POLLIN, 0 };
        if (poll(&pr_fd, 1, 1000) <= 0)
            break;
        if (read(fds[0], sink, sizeof sink) <= 0)
            break;
    }
    close(fds[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR)
            return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static int run_quiet(char *const argv[])
{
    return run_cap(argv, NULL, 0);
}

/* ===================== settings ===================== */

static int settings_get(const char *ns, const char *key, char *out, size_t sz)
{
    char *argv[] = { "settings", "get", (char *)ns, (char *)key, NULL };
    out[0] = '\0';
    if (run_cap(argv, out, sz) < 0)
        return 0;
    char *s = trim(out);
    if (strcmp(s, "null") == 0) {
        out[0] = '\0';
        return 0;
    }
    if (s != out)
        memmove(out, s, strlen(s) + 1);
    return out[0] != '\0';
}

static int settings_get_any(const char *key, char *out, size_t sz)
{
    if (settings_get("system", key, out, sz))
        return 1;
    return settings_get("secure", key, out, sz);
}

static void settings_put(const char *ns, const char *key, const char *val)
{
    if (g_dryrun)
        return;
    char *argv[] = { "settings", "put", (char *)ns, (char *)key, (char *)val, NULL };
    run_quiet(argv);
}

static void settings_delete(const char *ns, const char *key)
{
    if (g_dryrun)
        return;
    char *argv[] = { "settings", "delete", (char *)ns, (char *)key, NULL };
    run_quiet(argv);
}

static void detect_family(void)
{
    char brand[128] = "";
    run_cap((char *const[]){ "getprop", "ro.product.brand", NULL }, brand, sizeof brand);
    if (brand[0] == '\0')
        run_cap((char *const[]){ "getprop", "ro.product.manufacturer", NULL }, brand, sizeof brand);
    if (strcasestr(brand, "xiaomi") || strcasestr(brand, "redmi") ||
        strcasestr(brand, "poco"))
        snprintf(g_family, sizeof g_family, "xiaomi");
    else if (strcasestr(brand, "oppo") || strcasestr(brand, "oneplus") ||
             strcasestr(brand, "realme") || strcasestr(brand, "oplus"))
        snprintf(g_family, sizeof g_family, "oplus");
    else if (strcasestr(brand, "vivo") || strcasestr(brand, "iqoo"))
        snprintf(g_family, sizeof g_family, "vivo");
    else
        snprintf(g_family, sizeof g_family, "other");
    g_sf_auto_offset = strcmp(g_family, "oplus") == 0 ? 0 : -1;
}


static void save_settings_once(void)
{
    if (g_saved_settings)
        return;
    settings_get("system", "is_smart_fps", g_orig_smart, sizeof g_orig_smart);
    g_saved_settings = 1;
}

/* 进入 smart 模式/配置重载后确认 is_smart_fps=0；值一致则不写 */
static void repin_settings_if_needed(void)
{
    static long long last_check;
    if (g_dryrun || g_ntiers <= 0)
        return;
    if (strcmp(g_family, "xiaomi") != 0)
        return;   /* is_smart_fps 只存在于 MIUI/HyperOS；其他厂商不要乱写 */
    if (last_check && now_ms() - last_check < 2000)
        return;
    last_check = now_ms();
    char cur[16];
    int need = 0;
    if (!settings_get("system", "is_smart_fps", cur, sizeof cur) || strcmp(cur, "0") != 0)
        need = 1;
    if (!need) {
        static long long last_ok;
        if (now_ms() - last_ok > 5000) {   /* 一致也记一行，避免设置频繁变化时刷屏 */
            last_ok = now_ms();
            log_msg("settings consistent: smart=0");
        }
        return;
    }
    save_settings_once();
    settings_put("system", "is_smart_fps", "0");
    g_changed_settings = 1;
    log_msg("pinned smart=0 (user/peak/min 不动)");
}

/* ===================== 显示模式 ===================== */

static void add_mode(int fps, int sf, int fw, int w, int h)
{
    if (g_nmodes >= MAX_MODES)
        return;
    for (int i = 0; i < g_nmodes; i++)
        if (g_modes[i].fps == fps && g_modes[i].sf == sf)
            return;
    g_modes[g_nmodes].fps = fps;
    g_modes[g_nmodes].sf = sf;
    g_modes[g_nmodes].fw = fw;
    g_modes[g_nmodes].w = w;
    g_modes[g_nmodes].h = h;
    g_nmodes++;
}

static void sort_modes(void)
{
    for (int i = 0; i < g_nmodes; i++) {
        int best = i;
        for (int j = i + 1; j < g_nmodes; j++)
            if (g_modes[j].fps > g_modes[best].fps)
                best = j;
        if (best != i) {
            Mode t = g_modes[i];
            g_modes[i] = g_modes[best];
            g_modes[best] = t;
        }
    }
    /* 同一 fps 只保留第一个 */
    int n = 0;
    for (int i = 0; i < g_nmodes; i++) {
        int dup = 0;
        for (int j = 0; j < n; j++)
            if (g_modes[j].fps == g_modes[i].fps) { dup = 1; break; }
        if (!dup)
            g_modes[n++] = g_modes[i];
    }
    g_nmodes = n;
}

static void parse_modes_text(const char *txt)
{
    const char *p = strstr(txt, "displayId ");
    if (p != NULL)
        g_display_id = atoi(p + 10);

    const char *q = txt;
    while ((q = strstr(q, "{id=")) != NULL) {
        const char *end = strchr(q, '}');
        if (end == NULL)
            break;
        char block[512];
        size_t len = (size_t)(end - q + 1);
        if (len >= sizeof block)
            len = sizeof block - 1;
        memcpy(block, q, len);
        block[len] = '\0';

        int id = 0, sf = -1, w = 0, h = 0;
        double fps = 0;
        char *t;
        if ((t = strstr(block, "id=")) != NULL)
            id = atoi(t + 3);
        if ((t = strstr(block, "sfModeId=")) != NULL)
            sf = atoi(t + 9);
        if ((t = strstr(block, "width=")) != NULL)
            w = atoi(t + 6);
        if ((t = strstr(block, "height=")) != NULL)
            h = atoi(t + 7);
        if ((t = strstr(block, "fps=")) != NULL)
            fps = atof(t + 4);

        int f = (int)(fps + 0.5);
        if (sf < 0 && id > 0) {
            sf = id + g_sf_auto_offset;   /* Xiaomi fw-1；ColorOS 与 fw 相同 */
            if (sf < 0)
                sf = 0;
        }
        if (sf >= 0 && f > 0)
            add_mode(f, sf, id, w, h);
        q = end;
    }
}

/* 最高刷新率：面板上限与本机设置取较小值 */
static int effective_cap(void)
{
    int cap = g_support_cap > 0 ? g_support_cap : 0;
    /* 没有 SF 1035 绕过能力时，按系统原生上限收口；避免在只能走
     * DisplayManager/Settings 的厂商机型上请求系统本来不接受的高档。 */
    if (!g_caps_sf && g_caps_native_max > 0 &&
        (cap == 0 || g_caps_native_max < cap))
        cap = g_caps_native_max;
    if (cfg_fps_cap > 0 && (cap == 0 || cfg_fps_cap < cap))
        cap = cfg_fps_cap;
    return cap;
}

/* 按当前上限选 top/mid/low；配置热重载时也会重算 */
static void compute_tiers(void)
{
    if (g_nmodes == 0)
        return;

    int cap = effective_cap();
    if (cap > 0) {
        int best = -1;
        for (int i = 0; i < g_nmodes; i++)
            if (g_modes[i].fps <= cap && (best < 0 || g_modes[i].fps > best))
                best = g_modes[i].fps;
        if (best <= 0)
            best = g_modes[0].fps;
        g_top = best;
    } else {
        g_top = g_modes[0].fps;
    }

    g_mid = -1;
    for (int i = 0; i < g_nmodes; i++) {
        if (g_modes[i].fps <= 120 && g_modes[i].fps < g_top) {
            g_mid = g_modes[i].fps;
            break;
        }
    }
    if (g_mid < 0)
        g_mid = g_top;

    g_low = -1;
    for (int i = 0; i < g_nmodes; i++) {
        if (g_modes[i].fps <= 60) {
            g_low = g_modes[i].fps;
            break;
        }
    }
    if (g_low < 0)
        g_low = g_modes[g_nmodes - 1].fps;
}

static int load_modes(void)
{
    char out[65536];

    int rc = run_cap((char *const[]){ "cmd", "display", "get-displays", NULL },
                     out, sizeof out);
    if (rc != 0 || strstr(out, "supportedModes") == NULL) {
        rc = run_cap((char *const[]){ "dumpsys", "display", NULL }, out, sizeof out);
    }

    g_nmodes = 0;
    g_display_id = 0;
    if (rc == 0)
        parse_modes_text(out);

    /* 兜底：get-supported-modes 只有 framework Mode ID，按 Xiaomi 常见
     * 关系 sf = fw - 1 猜测（仅当主解析失败时） */
    if (g_nmodes == 0) {
        char idstr[16];
        snprintf(idstr, sizeof idstr, "%d", g_display_id);
        rc = run_cap((char *const[]){ "cmd", "display", "get-supported-modes", idstr, NULL },
                     out, sizeof out);
        if (rc == 0) {
            char *line = out;
            while (*line) {
                char *nl = strchr(line, '\n');
                int id = 0;
                double hz = 0;
                if (sscanf(line, " Mode ID: %d, Resolution: %*dx%*d, Refresh Rate: %lf",
                           &id, &hz) >= 2) {
                    int f = (int)(hz + 0.5);
                    if (id > 0 && f > 0) {
                        int sf = id + g_sf_auto_offset;
                        if (sf < 0)
                            sf = 0;
                        add_mode(f, sf, id, 0, 0);
                    }
                }
                if (nl == NULL)
                    break;
                line = nl + 1;
            }
        }
    }

    sort_modes();
    if (g_nmodes == 0)
        return -1;

    compute_tiers();

    return 0;
}

static int mode_for_fps(int fps, int nearest)
{
    int best = -1;
    for (int i = 0; i < g_nmodes; i++) {
        if (g_modes[i].fps == fps)
            return i;
        if (nearest && g_modes[i].fps <= fps && (best < 0 || g_modes[i].fps > g_modes[best].fps))
            best = i;
    }
    if (nearest && best >= 0)
        return best;
    if (nearest)
        return g_nmodes - 1;
    return -1;
}

static int read_active(int *fps, int *sf)
{
    char idstr[16];
    snprintf(idstr, sizeof idstr, "%d", g_display_id);
    char out[512];
    if (run_cap((char *const[]){ "cmd", "display", "get-active-mode", idstr, NULL },
                out, sizeof out) == 0) {
        char *p = strstr(out, "Refresh Rate:");
        if (p != NULL) {
            double hz = atof(p + 13);
            int f = (int)(hz + 0.5);
            int fw = -1;
            char *mid = strstr(out, "Mode ID:");
            if (mid != NULL)
                fw = atoi(mid + 8);
            if (fps != NULL) *fps = f;
            if (sf != NULL) {
                *sf = -1;
                for (int i = 0; i < g_nmodes && fw > 0; i++)
                    if (g_modes[i].fw == fw) {
                        *sf = g_modes[i].sf;
                        break;
                    }
                if (*sf < 0)
                    for (int i = 0; i < g_nmodes; i++)
                        if (g_modes[i].fps == f) { *sf = g_modes[i].sf; break; }
            }
            return 0;
        }
    }

    /* 兼容没有 get-active-mode 的旧版 display 命令：从 get-displays 的
     * DisplayInfo 里取 "mode N" 和 renderFrameRate */
    static char big[65536];
    if (run_cap((char *const[]){ "cmd", "display", "get-displays", NULL },
                big, sizeof big) != 0)
        return -1;
    char *p = strstr(big, "DisplayInfo{");
    if (p == NULL)
        return -1;
    int fw = -1;
    char *m = strstr(p, "mode ");
    if (m != NULL)
        fw = atoi(m + 5);
    char *r = strstr(p, "renderFrameRate ");
    if (r == NULL)
        return -1;
    double hz = atof(r + 16);
    int f = (int)(hz + 0.5);
    if (f <= 0)
        return -1;
    if (fps != NULL) *fps = f;
    if (sf != NULL) {
        *sf = -1;
        for (int i = 0; i < g_nmodes && fw > 0; i++)
            if (g_modes[i].fw == fw) {
                *sf = g_modes[i].sf;
                break;
            }
        if (*sf < 0)
            for (int i = 0; i < g_nmodes; i++)
                if (g_modes[i].fps == f) { *sf = g_modes[i].sf; break; }
    }
    return 0;
}

static int set_1035(int sf)
{
    char buf[16];
    snprintf(buf, sizeof buf, "%d", sf);
    char out[256];
    if (g_dryrun) {
        log_msg("DRY: service call SurfaceFlinger 1035 i32 %d", sf);
        return 0;
    }
    run_cap((char *const[]){ "service", "call", "SurfaceFlinger", "1035", "i32", buf, NULL },
            out, sizeof out);
    if (strstr(out, "Error:") != NULL) {
        log_msg("1035 i32 %d failed: %s", sf, trim(out));
        return -1;
    }
    return 0;
}

static int fallback_apply(int idx)
{
    Mode *m = &g_modes[idx];
    char val[16];
    snprintf(val, sizeof val, "%d", m->fps);
    char id[16], w[16], h[16];
    snprintf(id, sizeof id, "%d", g_display_id);
    snprintf(w, sizeof w, "%d", m->w);
    snprintf(h, sizeof h, "%d", m->h);
    if (m->w > 0 && m->h > 0) {
        int rc = run_quiet((char *const[]){ "cmd", "display",
                                            "set-user-preferred-display-mode",
                                            w, h, val, id, NULL });
        if (rc != 0)
            return -1;
        g_changed_pref = 1;
        log_msg("fallback: DisplayManager set %dx%d@%d", m->w, m->h, m->fps);
        return 0;
    }
    return -1;
}

/* ---- 最后兜底：Settings / 厂商键 ----
 * 只在 SF 1035 与 DisplayManager 都不可用或失败时使用。写前把原值保存到
 * settings_backup，退出/卸载时恢复，避免永久污染用户的系统设置。 */
static int rate_setting_put(const char *ns, const char *key, const char *val)
{
    if (g_dryrun)
        return 0;
    char *argv[] = { "settings", "put", (char *)ns, (char *)key, (char *)val, NULL };
    return run_quiet(argv) == 0 ? 0 : -1;
}

static void rate_backup_one(FILE *f, const char *ns, const char *key)
{
    char val[128];
    if (settings_get(ns, key, val, sizeof val))
        fprintf(f, "%s:%s=%s\n", ns, key, val);
    else
        fprintf(f, "%s:%s=null\n", ns, key);
}

static void backup_rate_settings_once(void)
{
    if (access(RATE_BACKUP_PATH, F_OK) == 0)
        return;
    char tmp[256];
    snprintf(tmp, sizeof tmp, "%s.tmp", RATE_BACKUP_PATH);
    FILE *f = fopen(tmp, "w");
    if (f == NULL)
        return;
    rate_backup_one(f, "system", "peak_refresh_rate");
    rate_backup_one(f, "system", "min_refresh_rate");
    rate_backup_one(f, "system", "user_refresh_rate");
    char buf[512];
    snprintf(buf, sizeof buf, "%s", g_caps_vendor_keys);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok != NULL;
         tok = strtok_r(NULL, ",", &save)) {
        char *c = strchr(tok, ':');
        if (c == NULL)
            continue;
        *c = '\0';
        rate_backup_one(f, tok, c + 1);
    }
    fclose(f);
    rename(tmp, RATE_BACKUP_PATH);
    chmod(RATE_BACKUP_PATH, 0644);
    log_msg("settings fallback backup saved");
}

static int apply_rate_via_settings(int target)
{
    if (g_dryrun)
        return 0;
    backup_rate_settings_once();
    char val[16];
    snprintf(val, sizeof val, "%d", target);
    int total = 0, fail = 0;
    const char *std_ns[] = { "system", "system", "system" };
    const char *std_key[] = { "peak_refresh_rate", "min_refresh_rate", "user_refresh_rate" };
    for (int i = 0; i < 3; i++) {
        total++;
        if (rate_setting_put(std_ns[i], std_key[i], val) != 0)
            fail++;
    }
    char buf[512];
    snprintf(buf, sizeof buf, "%s", g_caps_vendor_keys);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ",", &save); tok != NULL;
         tok = strtok_r(NULL, ",", &save)) {
        char *c = strchr(tok, ':');
        if (c == NULL)
            continue;
        *c = '\0';
        total++;
        if (rate_setting_put(tok, c + 1, val) != 0)
            fail++;
    }
    if (total > 0 && fail == total)
        return -1;
    log_msg("fallback: Settings%s set %dHz", g_caps_vendor_keys[0] ? "+vendor" : "", target);
    return 0;
}

static void restore_rate_settings(void)
{
    if (g_dryrun)
        return;
    FILE *f = fopen(RATE_BACKUP_PATH, "r");
    if (f == NULL)
        return;
    char line[256];
    while (fgets(line, sizeof line, f) != NULL) {
        char *s = trim(line);
        if (*s == '\0')
            continue;
        char *eq = strchr(s, '=');
        if (eq == NULL)
            continue;
        *eq = '\0';
        char *c = strchr(s, ':');
        if (c == NULL)
            continue;
        *c = '\0';
        const char *ns = s, *key = c + 1, *val = eq + 1;
        if (strcmp(val, "null") == 0)
            settings_delete(ns, key);
        else
            settings_put(ns, key, val);
    }
    fclose(f);
    unlink(RATE_BACKUP_PATH);
    log_msg("restored rate settings");
}

/* ---- 触摸采样率（默认关闭，配置开启且回读验证） ---- */

/* 解析应用级 rate= 写法：数值 / on / 185:370,120:240（返回 1 表示命中，*out=0 表示显式 off） */
static int rate_spec_value(const char *spec, int fps, int *out)
{
    if (spec == NULL || spec[0] == '\0')
        return 0;
    if (strcasecmp(spec, "off") == 0) { *out = 0; return 1; }
    if (strcasecmp(spec, "on") == 0) { *out = (fps >= 120) ? 480 : 240; return 1; }
    if (strspn(spec, "0123456789") == strlen(spec)) { *out = atoi(spec); return 1; }
    char buf[64];
    snprintf(buf, sizeof buf, "%s", spec);
    char *sv = NULL;
    int found = 0, best = 0, best_f = -1;
    for (char *t = strtok_r(buf, ",", &sv); t != NULL; t = strtok_r(NULL, ",", &sv)) {
        char *c = strchr(t, ':');
        if (c == NULL)
            continue;
        *c = '\0';
        int f = atoi(t), r = atoi(c + 1);
        if (f <= 0 || r <= 0)
            continue;
        if (f == fps) { best = r; found = 1; break; }
        if (f >= fps && (best_f < 0 || f < best_f)) { best = r; best_f = f; found = 1; }
    }
    if (!found)
        return 0;
    *out = best;
    return 1;
}

static void set_sampling(int fps, int game)
{
    const char *node = samp_node_of(0);
    const char *tpl = samp_cmd_of(0);
    int val = 0;
    int enable = game ? gsamp_enable : samp_enable;
    int count = game ? gsamp_count : samp_count;
    int all = game ? gsamp_all : samp_all;
    int auto_ = game ? gsamp_auto : samp_auto;
    int *fpsa = game ? gsamp_fps : samp_fps;
    int *ratea = game ? gsamp_rate : samp_rate;

    /* 应用自己配了 rate= 时，即使全局表是 off 也要执行 */
    if ((!enable && g_fg_rate[0] == '\0') || node == NULL || tpl == NULL)
        return;   /* 没配节点（或安装时判定不支持）→ 只走固件改写 */

    /* 动态多档时按最高档位取映射（185→120→60 始终用 185 对应的值） */
    int map_fps = fps;
    if (g_fg_ntiers > 1) {
        int mx = g_fg_tiers[0];
        for (int i = 1; i < g_fg_ntiers; i++)
            if (g_fg_tiers[i] > mx) mx = g_fg_tiers[i];
        if (mx > 0) map_fps = mx;
    } else if (g_ntiers > 1 && g_tiers[0] > 0) {
        map_fps = g_tiers[0];
    }
    if (count > 0) {
        for (int i = 0; i < count; i++)
            if (fpsa[i] == map_fps) { val = ratea[i]; break; }
    } else if (all > 0) {
        val = all;
    } else if (auto_) {
        val = (map_fps >= samp_thresh) ? samp_high : samp_low;
    }
    if (g_fg_rate[0]) {
        int rv = 0;
        if (rate_spec_value(g_fg_rate, map_fps, &rv)) {
            if (rv == 0)
                return;             /* 该应用显式 off */
            val = rv;
        }
    }
    if (val <= 0)
        return;

    int idx = game ? 1 : 0;
    int from = g_last_samp_rate[idx];
    if (from == val)
        return;   /* 上报率没变，不重复写/不刷日志 */

    char cmd[160];
    if (strstr(tpl, "%d") != NULL)
        snprintf(cmd, sizeof cmd, tpl, val);
    else
        snprintf(cmd, sizeof cmd, "%s", tpl);

    if (g_dryrun) {
        log_msg("DRY thp_report_rate : apply %d (%s)", val, cmd);
        g_last_samp_rate[idx] = val;
        return;
    }

    int fd = open(node, O_WRONLY);
    if (fd < 0) {
        log_msg("thp_report_rate: open %s failed: %s", node, strerror(errno));
        return;
    }
    ssize_t n = write(fd, cmd, strlen(cmd));
    close(fd);
    if (n < 0) {
        log_msg("thp_report_rate: write failed: %s", strerror(errno));
        return;
    }
    g_last_samp_rate[idx] = val;
    if (from > 0)
        log_msg("thp_report_rate : apply %d [%d -> %d]", val, from, val);
    else
        log_msg("thp_report_rate : apply %d", val);

}

static int is_game_any(const char *pkg);


static int read_int_file(const char *p)
{
    FILE *f = fopen(p, "r");
    if (f == NULL)
        return -1;
    int v = -1;
    if (fscanf(f, "%d", &v) != 1)
        v = -1;
    fclose(f);
    return v;
}

/* 选择 /sys/class/backlight 下第一个可用的 brightness 节点并缓存路径 */
static int find_bright_node(void)
{
    DIR *d = opendir("/sys/class/backlight");
    if (d == NULL)
        return -1;
    struct dirent *e;
    int found = 0;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.')
            continue;
        char base[160], p[256];
        snprintf(base, sizeof base, "/sys/class/backlight/%s", e->d_name);
        snprintf(p, sizeof p, "%s/max_brightness", base);
        if (read_int_file(p) <= 0)
            continue;
        snprintf(p, sizeof p, "%s/brightness", base);
        if (read_int_file(p) < 0)
            continue;
        snprintf(g_bright_path, sizeof g_bright_path, "%s", p);
        snprintf(g_bright_max_path, sizeof g_bright_max_path,
                 "%s/max_brightness", base);
        found = 1;
        break;
    }
    closedir(d);
    return found ? 0 : -1;
}

/* 当前背光百分比：brightness / max_brightness，读不到返回 -1 */
static int read_bright_pct(void)
{
    if (g_bright_path[0] == '\0' && find_bright_node() != 0)
        return -1;
    int maxb = read_int_file(g_bright_max_path);
    int cur = read_int_file(g_bright_path);
    if (maxb <= 0 || cur < 0 || cur > maxb)
        return -1;
    return (int)((long)cur * 100 / maxb);
}

/* 亮度阈值仍按系统亮度滑块判断：settings screen_brightness（0－255） */
static int read_bright_raw(void)
{
    char sb[16];
    if (settings_get("system", "screen_brightness", sb, sizeof sb)) {
        int v = atoi(sb);
        if (v >= 0)
            return v;
    }
    int pct = read_bright_pct();
    return pct >= 0 ? pct * 255 / 100 : -1;
}

/* 监听 brightness 节点；不做周期性兜底轮询，丢失事件时保持当前状态 */
static void setup_bright_watch(void)
{
    if (g_bright_ifd >= 0)
        return;
    if (g_bright_path[0] == '\0' && find_bright_node() != 0) {
        log_msg("brightness node not found; low-brightness detection disabled");
        return;
    }
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) {
        log_msg("brightness inotify init failed: %s", strerror(errno));
        return;
    }
    if (inotify_add_watch(fd, g_bright_path,
                          IN_MODIFY | IN_CLOSE_WRITE |
                          IN_DELETE_SELF | IN_MOVE_SELF) < 0) {
        log_msg("brightness inotify watch %s failed: %s",
                g_bright_path, strerror(errno));
        close(fd);
        return;
    }
    g_bright_ifd = fd;
    log_msg("brightness watch: %s", g_bright_path);
}

/* 处理 brightness 节点事件：200ms 防抖；息屏时忽略 */
static void bright_inotify_drain(void)
{
    char buf[512];
    int rewatch = 0;
    for (;;) {
        ssize_t n = read(g_bright_ifd, buf, sizeof buf);
        if (n <= 0)
            break;
        for (char *p = buf; p < buf + n; ) {
            struct inotify_event *ev = (struct inotify_event *)p;
            if ((ev->mask & (IN_MODIFY | IN_CLOSE_WRITE)) && g_screen_on)
                g_low_due = now_ms() + 200;
            if (ev->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF))
                rewatch = 1;
            p += sizeof(struct inotify_event) + ev->len;
        }
    }
    if (rewatch) {
        close(g_bright_ifd);
        g_bright_ifd = -1;
        g_bright_path[0] = '\0';
        g_bright_max_path[0] = '\0';
        setup_bright_watch();
        if (g_screen_on)
            g_low_due = now_ms();
    }
}

static int apply_fps(int fps, int force)
{
    if (g_low_cap > 0 && g_fg_forced == 0 && fps > g_low_cap)
        fps = g_low_cap;   /* 应用单独锁帧时不受低亮度上限影响 */
    int idx = mode_for_fps(fps, 1);
    if (idx < 0)
        return -1;
    int target = g_modes[idx].fps;
    int to_sf = g_modes[idx].sf;
    if (!force && target == g_cur_fps)
        return 0;
    if (g_dryrun) {
        log_msg("DRY fps : apply %dHz (sfModeId %d)", target, to_sf);
        g_cur_fps = target;
        set_sampling(target, is_game_any(g_fg_pkg) ? 1 : 0);
        return 0;
    }
    int from = g_cur_fps;
    int ok = -1;
    /* 小米/ColorOS 保留 SF 优先；其他厂商先用标准 DisplayManager，
     * 避免不熟悉的 ROM 上猜错 sfModeId。能力自检结果决定哪些路径可用。 */
    int prefer_sf = strcmp(g_family, "xiaomi") == 0 ||
                    strcmp(g_family, "oplus") == 0;
    if (prefer_sf) {
        if (g_caps_sf) {
            ok = set_1035(to_sf);
            if (ok != 0)
                log_msg("apply sfModeId %d failed (want %dHz)", to_sf, target);
        } else {
            log_msg("SF 1035 unavailable (capability self-check); skip");
        }
        if (ok != 0 && g_caps_dm) {
            log_msg("trying DisplayManager fallback for %dHz", target);
            ok = fallback_apply(idx);
        }
    } else {
        if (g_caps_dm) {
            ok = fallback_apply(idx);
        }
        if (ok != 0 && g_caps_sf) {
            log_msg("trying SurfaceFlinger 1035 for %dHz", target);
            ok = set_1035(to_sf);
            if (ok != 0)
                log_msg("apply sfModeId %d failed (want %dHz)", to_sf, target);
        }
    }
    if (ok != 0) {
        ok = apply_rate_via_settings(target);
        if (ok == 0)
            log_msg("refresh fallback: Settings target %dHz", target);
    }
    if (ok == 0) {
        g_cur_fps = target;
        if (from > 0)
            log_msg("fps : apply %dHz [%d -> %dHz]", target, from, target);
        else
            log_msg("fps : apply %dHz", target);
        set_sampling(target, is_game_any(g_fg_pkg) ? 1 : 0);
    } else {
        log_msg("fps : apply %dHz failed (sf=%d dm=%d)", target,
                g_caps_sf, g_caps_dm);
    }
    return ok;
}

static int game_smart_mode(void)
{
    return strcmp(cfg_game_fps, "dyn") == 0 || strcmp(cfg_game_fps, "smart") == 0;
}

static void apply_game_fps(void)
{
    if (cfg_game_fps[0] == '\0' ||
        strcmp(cfg_game_fps, "dyn") == 0 || strcmp(cfg_game_fps, "smart") == 0)
        return;
    if (strcmp(cfg_game_fps, "top") == 0) {
        apply_fps(g_tiers[0], 1);
        return;
    }
    int hz = atoi(cfg_game_fps);
    if (hz > 0)
        apply_fps(hz, 1);
}


static void build_smart_tiers(void)
{
    g_ntiers = 0;

    if (cfg_smart_tiers[0] != '\0') {
        char buf[128];
        snprintf(buf, sizeof buf, "%s", cfg_smart_tiers);
        char *save = NULL;
        for (char *tok = strtok_r(buf, ", ", &save); tok != NULL;
             tok = strtok_r(NULL, ", ", &save)) {
            if (strcmp(tok, "auto") == 0 || strcmp(tok, "自适应") == 0) {
                if (g_ntiers == 0 || g_tiers[g_ntiers - 1] != TIER_AUTO)
                    g_tiers[g_ntiers++] = TIER_AUTO;   /* 自适应固定放最后 */
                continue;
            }
            if (g_ntiers > 0 && g_tiers[g_ntiers - 1] == TIER_AUTO)
                continue;                              /* 自适应之后不再接受数值档 */
            int v = atoi(tok);
            if (v <= 0)
                continue;
            int cap = effective_cap();
            if (cap > 0 && v > cap)
                continue;
            int idx = mode_for_fps(v, 1);
            int f = g_modes[idx].fps;
            if (g_ntiers == 0 || f < g_tiers[g_ntiers - 1])
                g_tiers[g_ntiers++] = f;
            if (g_ntiers >= 8)
                break;
        }
    }

    if (g_ntiers == 0) {
        g_tiers[g_ntiers++] = g_top;
        if (g_mid != g_top)
            g_tiers[g_ntiers++] = g_mid;
        if (g_low != g_tiers[g_ntiers - 1])
            g_tiers[g_ntiers++] = g_low;
    }

    /* 只选「自适应」等价于「最高刷新率, 自适应」：
     * 停留时间与其他配置一致，取 smart_delays 的最后一段值 */
    if (g_ntiers == 1 && g_tiers[0] == TIER_AUTO) {
        int top = effective_cap();
        if (top <= 0)
            top = g_top;
        int idx = mode_for_fps(top, 1);
        g_tiers[0] = idx >= 0 ? g_modes[idx].fps : top;
        g_tiers[1] = TIER_AUTO;
        g_ntiers = 2;
    }

    /* 每段停留时间；不够就沿用最后一个 */
    int d[8];
    int nd = 0;
    char buf[128];
    snprintf(buf, sizeof buf, "%s", cfg_smart_delays);
    char *save = NULL;
    for (char *tok = strtok_r(buf, ", ", &save); tok != NULL && nd < 8;
         tok = strtok_r(NULL, ", ", &save)) {
        int v = atoi(tok);
        if (v > 0)
            d[nd++] = v;
    }
    for (int i = 0; i < 8; i++) {
        if (i < nd)
            g_delays[i] = d[i];
        else if (nd > 0)
            g_delays[i] = d[nd - 1];
        else
            g_delays[i] = 3000;
    }
    /* 档位段数比配置的停留时间少时，对齐到最后一组值：
     * 例如 185,自适应 + 1000,2000 → 这一段用 2000 */
    {
        int ns = g_ntiers > 1 ? g_ntiers - 1 : 0;
        if (nd > ns && ns > 0) {
            for (int j = 0; j < ns; j++)
                g_delays[j] = d[nd - ns + j];
            for (int j = ns; j < 8; j++)
                g_delays[j] = d[nd - 1];
        }
    }
    g_orig_ntiers = g_ntiers;
    memcpy(g_orig_tiers, g_tiers, sizeof g_orig_tiers);
    memcpy(g_orig_delays, g_delays, sizeof g_orig_delays);
}

/* 低亮度模式：档位表 = cap + 原始档位里比 cap 低的档（尽量保留原阶梯） */
static void low_enter(int want)
{
    int c = want > 0 ? want : 0;
    if (c <= 0) {   /* 自动：最高档降一档；只有一档时取 60（本机支持才用） */
        if (g_orig_ntiers >= 2)
            c = g_orig_tiers[1];
        else
            c = g_orig_tiers[0] > 60 ? 60 : g_orig_tiers[0];
    }
    g_low_want_cfg = want;
    /* 上限值只按本机实际支持的模式对齐，不做任何额外降档 */
    {
        int idx = mode_for_fps(c, 1);
        if (idx >= 0)
            c = g_modes[idx].fps;
        /* 上限高于本机档位表最高档时按档位表最高档处理，避免凭空多出一档 */
        if (!g_orig_ntiers || c > g_orig_tiers[0])
            c = g_orig_ntiers ? g_orig_tiers[0] : c;
    }
    int lt[8], nd = 0;
    lt[nd++] = c;
    if (strcmp(cfg_bright_low_mode, "dyn") == 0) {
        for (int i = 0; i < g_orig_ntiers && nd < 8; i++) {
            int t = g_orig_tiers[i];
            if (t >= c || t == lt[nd - 1])
                continue;
            lt[nd++] = t;
        }
    }
    g_ntiers = nd;
    for (int i = 0; i < nd; i++)
        g_tiers[i] = lt[i];
    for (int i = 0; i < nd - 1; i++)
        g_delays[i] = i < g_orig_ntiers - 1 ? g_orig_delays[i]
                                            : g_orig_delays[g_orig_ntiers - 1];
    g_low_cap = c;
    g_low_active = 1;
}

static void low_leave(void)
{
    if (!g_low_active)
        return;
    memcpy(g_tiers, g_orig_tiers, sizeof g_tiers);
    memcpy(g_delays, g_orig_delays, sizeof g_delays);
    g_ntiers = g_orig_ntiers;
    g_low_cap = 0;
    g_low_active = 0;
}

static void tier_fmt(char *out, size_t sz, const int *tiers, int n)
{
    int off = 0;
    out[0] = '\0';
    for (int i = 0; i < n && off < (int)sz - 8; i++) {
        off += snprintf(out + off, sz - off, "%s", i ? " -> " : "");
        if (tiers[i] == TIER_AUTO)
            off += snprintf(out + off, sz - off, "auto");
        else
            off += snprintf(out + off, sz - off, "%d", tiers[i]);
    }
}

static void reload_config(void)
{
    load_config();
    compute_tiers();
    g_sf_auto_offset = strcmp(g_family, "oplus") == 0 ? 0 : -1;
    parse_sampling_config();
    build_smart_tiers();
    if (g_low_active && cfg_bright_low > 0) {
        low_enter(cfg_bright_low_cap);
        g_low_reapply = 1;
    } else if (g_low_active) {
        low_leave();
        g_low_reapply = 1;
    }
    char tstr[80];
    tier_fmt(tstr, sizeof tstr, g_tiers, g_ntiers);
    log_msg("config reloaded: smart %s, thp_report_rate normal=%s game=%s",
            tstr, cfg_sampling, cfg_sampling_game);
}

/* ===================== device_features ===================== */

static int parse_feature_cap(const char *buf)
{
    const char *p = strstr(buf, "name=\"support_max_fps\"");
    if (p != NULL) {
        const char *q = strchr(p, '>');
        if (q != NULL) {
            int v = atoi(q + 1);
            if (v > 0)
                return v;
        }
    }
    /* 没有 support_max_fps 时退回 fpsList 最高档 */
    p = strstr(buf, "name=\"fpsList\"");
    if (p != NULL) {
        const char *e = strstr(p, "</integer-array>");
        int m = 0;
        const char *r = p;
        while (r != NULL && e != NULL && r < e) {
            r = strstr(r, "<item>");
            if (r == NULL || r > e)
                break;
            int v = atoi(r + 6);
            if (v > m)
                m = v;
            r += 6;
        }
        if (m > 0)
            return m;
    }
    return 0;
}

static int load_support_cap(void)
{
    if (strcmp(g_family, "xiaomi") != 0)
        return 0;   /* device_features 的 support_max_fps 是小米/红米/POCO 专用；其他厂商用系统原生上限 */
    char dev[128] = "";
    char out[256];
    if (run_cap((char *const[]){ "getprop", "ro.product.device", NULL }, out, sizeof out) == 0)
        snprintf(dev, sizeof dev, "%s", trim(out));

    static const char *dirs[] = {
        "/product/etc/device_features",
        "/system/product/etc/device_features",
        "/vendor/etc/device_features",
    };

    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        char path[512];
        if (dev[0]) {
            snprintf(path, sizeof path, "%s/%s.xml", dirs[i], dev);
            char *buf = malloc(262144);
            if (buf == NULL)
                return 0;
            if (read_file(path, buf, 262144) > 0) {
                int v = parse_feature_cap(buf);
                free(buf);
                if (v > 0)
                    return v;
            }
            free(buf);
        }

        DIR *d = opendir(dirs[i]);
        if (d == NULL)
            continue;
        struct dirent *de;
        while ((de = readdir(d)) != NULL) {
            size_t l = strlen(de->d_name);
            if (l < 5 || strcmp(de->d_name + l - 4, ".xml") != 0)
                continue;
            snprintf(path, sizeof path, "%s/%s", dirs[i], de->d_name);
            char *buf = malloc(262144);
            if (buf == NULL)
                break;
            if (read_file(path, buf, 262144) > 0) {
                int v = parse_feature_cap(buf);
                free(buf);
                if (v > 0) {
                    closedir(d);
                    return v;
                }
            }
            free(buf);
        }
        closedir(d);
    }
    return 0;
}

/* ===================== 触摸设备发现 ===================== */

struct idev {
    char name[256];
    char event[32];
};

static int parse_input_devices(struct idev *list, int max)
{
    char buf[32768];
    if (read_file("/proc/bus/input/devices", buf, sizeof buf) < 0)
        return 0;

    int n = 0;
    char name[256] = "", ev[32] = "";
    char *line = buf;

    while (line != NULL && *line) {
        char *nl = strchr(line, '\n');
        if (nl != NULL)
            *nl = '\0';

        if (strncmp(line, "N: Name=", 8) == 0) {
            snprintf(name, sizeof name, "%s", line + 8);
            char *a = strchr(name, '"');
            char *b = strrchr(name, '"');
            if (a != NULL && b != NULL && b > a) {
                *b = '\0';
                memmove(name, a + 1, strlen(a + 1) + 1);
            }
        } else if (strncmp(line, "H: Handlers=", 12) == 0) {
            char *p = strstr(line + 12, "event");
            if (p != NULL) {
                size_t i = 0;
                while (*p && !isspace((unsigned char)*p) && i < sizeof ev - 1)
                    ev[i++] = *p++;
                ev[i] = '\0';
            }
        }

        if (*line == '\0') {
            if (name[0] && ev[0] && n < max) {
                snprintf(list[n].name, sizeof list[n].name, "%s", name);
                snprintf(list[n].event, sizeof list[n].event, "%s", ev);
                n++;
            }
            name[0] = '\0';
            ev[0] = '\0';
        }

        if (nl == NULL)
            break;
        line = nl + 1;
    }
    if (name[0] && ev[0] && n < max) {
        snprintf(list[n].name, sizeof list[n].name, "%s", name);
        snprintf(list[n].event, sizeof list[n].event, "%s", ev);
        n++;
    }
    return n;
}

static int has_bit(const unsigned long *bits, int bit)
{
    return (bits[bit / (8 * sizeof(long))] >> (bit % (8 * sizeof(long)))) & 1UL;
}

static int is_mt_touch(const char *path)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0)
        return 0;

    unsigned long evbits[(EV_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
    if (ioctl(fd, EVIOCGBIT(0, sizeof evbits), evbits) < 0) {
        close(fd);
        return 0;
    }
    int ret = 0;
    if (has_bit(evbits, EV_ABS)) {
        unsigned long absbits[(ABS_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
        if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof absbits), absbits) >= 0) {
            if (has_bit(absbits, ABS_MT_POSITION_X) || has_bit(absbits, ABS_X))
                ret = 1;
        }
    }
    close(fd);
    return ret;
}

static int dev_score(const char *name)
{
    char low[256];
    size_t i;
    for (i = 0; name[i] && i < sizeof low - 1; i++)
        low[i] = (char)tolower((unsigned char)name[i]);
    low[i] = '\0';

    int score = 0;
    if (strstr(low, "touchscreen"))
        score += 100;
    if (strstr(low, "touch"))
        score += 30;
    static const char *keys[] = { "goodix", "focal", "novatek", "synaptics", "atmel", "nvt", "thp" };
    for (size_t k = 0; k < sizeof keys / sizeof keys[0]; k++)
        if (strstr(low, keys[k]) != NULL)
            score += 20;
    if (strstr(low, "keyboard") || strstr(low, "mouse") || strstr(low, "pen"))
        score -= 40;
    return score;
}

static int open_touch(void)
{
    if (g_touch_fd >= 0)
        return 0;

    struct idev list[MAX_IDEV];
    int n = parse_input_devices(list, MAX_IDEV);

    int best = -1, best_score = -1000;
    for (int i = 0; i < n; i++) {
        char path[64];
        snprintf(path, sizeof path, "/dev/input/%s", list[i].event);
        int mt = is_mt_touch(path);
        int score = dev_score(list[i].name) + (mt ? 60 : 0);
        if (score > best_score) {
            best_score = score;
            best = i;
        }
    }
    if (best < 0)
        return -1;

    char path[64];
    snprintf(path, sizeof path, "/dev/input/%s", list[best].event);
    int fd = open(path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        log_msg("open touch %s failed: %s", path, strerror(errno));
        return -1;
    }
    g_touch_fd = fd;

    /* 探测是否上报“接触/抬起”事件：有才按接触判断，避免 hover/噪声事件把档位一直顶在最高 */
    g_touch_contact_cap = 0;
    {
        unsigned long eb[(EV_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
        if (ioctl(fd, EVIOCGBIT(0, sizeof eb), eb) >= 0 && has_bit(eb, EV_KEY)) {
            unsigned long kb[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
            if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof kb), kb) >= 0 && has_bit(kb, BTN_TOUCH))
                g_touch_contact_cap = 1;
        }
        unsigned long ab[(ABS_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {0};
        if (ioctl(fd, EVIOCGBIT(EV_ABS, sizeof ab), ab) >= 0 &&
            has_bit(ab, ABS_MT_TRACKING_ID))
            g_touch_contact_cap = 1;
    }
    static char last_touch_log[80];
    if (strcmp(last_touch_log, path) != 0) {
        snprintf(last_touch_log, sizeof last_touch_log, "%s", path);
        log_msg("touch device: %s [%s] contact=%d", path, list[best].name,
                g_touch_contact_cap);
    }
    snprintf(g_touch_path, sizeof g_touch_path, "%s", path);
    return 0;
}

/* ===================== 兼容性自检 ===================== */

static int caps_test_sf1035(void)
{
    int af = 0, asf = -1;
    if (read_active(&af, &asf) != 0)
        asf = g_orig_sf;
    if (asf < 0)
        return 0;
    if (g_dryrun)
        return 1;
    char id[16], out[256];
    snprintf(id, sizeof id, "%d", asf);
    int rc = run_cap((char *const[]){ "service", "call", "SurfaceFlinger",
                                      "1035", "i32", id, NULL },
                     out, sizeof out);
    if (rc != 0)
        return 0;
    if (strstr(out, "Error:") != NULL ||
        strstr(out, "Exception") != NULL)
        return 0;
    return 1;
}

static int caps_displaymanager_ok(void)
{
    int have_mode = 0;
    for (int i = 0; i < g_nmodes; i++)
        if (g_modes[i].w > 0 && g_modes[i].h > 0) { have_mode = 1; break; }
    if (!have_mode)
        return 0;
    char out[32768];
    if (run_cap((char *const[]){ "cmd", "display", "help", NULL },
                out, sizeof out) != 0)
        return 0;
    return strstr(out, "set-user-preferred-display-mode") != NULL;
}

static int caps_detect_vendor_keys(char *out, size_t sz)
{
    static const char *const specs[] = {
        "secure:miui_refresh_rate",
        "system:oplus_screen_refresh_rate",
        "system:oneplus_screen_refresh_rate",
        "secure:oplus_refresh_rate",
        "system:realme_screen_refresh_rate",
        "system:smart_refresh_rate",
    };
    out[0] = '\0';
    int n = 0;
    for (size_t i = 0; i < sizeof specs / sizeof specs[0]; i++) {
        char spec[96];
        snprintf(spec, sizeof spec, "%s", specs[i]);
        char *c = strchr(spec, ':');
        if (c == NULL)
            continue;
        *c = '\0';
        char val[64];
        if (!settings_get(spec, c + 1, val, sizeof val))
            continue;
        if (out[0] != '\0')
            strncat(out, ",", sz - strlen(out) - 1);
        strncat(out, spec, sz - strlen(out) - 1);
        strncat(out, ":", sz - strlen(out) - 1);
        strncat(out, c + 1, sz - strlen(out) - 1);
        n++;
    }
    return n;
}

static int caps_detect_touch_node(char *out, size_t sz)
{
    out[0] = '\0';
    const char *cand[12];
    int nc = 0;
    for (int i = 0; i < SAMP_PROFILES; i++) {
        const char *p = samp_node_of(i);
        if (p != NULL)
            cand[nc++] = p;
    }
    static const char *const defaults[] = {
        "/sys/class/touch/touch_dev/touch_thp_ic_cmd",
        "/sys/class/touch/touch_dev/touch_ic_cmd",
        "/sys/class/touch/touch_dev/touch_cmd",
    };
    for (size_t i = 0; i < sizeof defaults / sizeof defaults[0]; i++) {
        int dup = 0;
        for (int j = 0; j < nc; j++)
            if (strcmp(cand[j], defaults[i]) == 0) { dup = 1; break; }
        if (!dup)
            cand[nc++] = defaults[i];
    }
    const char *existing = NULL;
    for (int i = 0; i < nc; i++) {
        if (access(cand[i], F_OK) == 0) {
            if (existing == NULL)
                existing = cand[i];
            if (access(cand[i], W_OK) == 0) {
                snprintf(out, sz, "%s", cand[i]);
                return 1;
            }
        }
    }
    if (existing != NULL)
        snprintf(out, sz, "%s", existing);
    return 0;
}

static int caps_native_max_from_display(int panel_max)
{
    char *buf = malloc(524288);
    int v = 0;
    if (buf != NULL) {
        if (run_cap((char *const[]){ "dumpsys", "display", NULL }, buf, 524288) == 0) {
            char *p = strstr(buf, "mLockedMaxRefreshRate:");
            if (p != NULL)
                v = atoi(p + strlen("mLockedMaxRefreshRate:"));
        }
        free(buf);
    }
    if (v <= 60 && panel_max > 60)
        v = panel_max;
    if (panel_max > 0 && (v <= 0 || v > panel_max))
        v = panel_max;
    if (v <= 0)
        v = g_support_cap;
    return v;
}

static void caps_write(void)
{
    char tmp[256];
    snprintf(tmp, sizeof tmp, "%s.tmp", CAPS_PATH);
    FILE *f = fopen(tmp, "w");
    if (f == NULL)
        return;
    fprintf(f, "# RRS capability self-check (edit only via WebUI / --check-caps)\n");
    fprintf(f, "ver=1\n");
    fprintf(f, "ts=%lld\n", (long long)time(NULL));
    fprintf(f, "family=%s\n", g_family);
    fprintf(f, "can_sf=%d\n", g_caps_sf);
    fprintf(f, "can_dm=%d\n", g_caps_dm);
    fprintf(f, "vendor_keys=%s\n", g_caps_vendor_keys);
    fprintf(f, "native_max=%d\n", g_caps_native_max);
    fprintf(f, "panel_max=%d\n", g_caps_panel_max);
    fprintf(f, "support_cap=%d\n", g_support_cap);
    fprintf(f, "touch_node=%s\n", g_caps_touch_node);
    fprintf(f, "touch_writable=%d\n", g_caps_touch_writable);
    fprintf(f, "touch_input=%s\n", g_caps_touch_input);
    fclose(f);
    rename(tmp, CAPS_PATH);
    chmod(CAPS_PATH, 0644);
}

static int caps_load(void)
{
    FILE *f = fopen(CAPS_PATH, "r");
    if (f == NULL)
        return -1;
    g_caps_sf = 0;
    g_caps_dm = 0;
    g_caps_native_max = 0;
    g_caps_panel_max = 0;
    g_caps_vendor_keys[0] = '\0';
    g_caps_touch_node[0] = '\0';
    g_caps_touch_writable = 0;
    g_caps_touch_input[0] = '\0';
    int ver = 0;
    char line[640];
    while (fgets(line, sizeof line, f) != NULL) {
        char *s = trim(line);
        if (*s == '\0' || *s == '#')
            continue;
        char *eq = strchr(s, '=');
        if (eq == NULL)
            continue;
        *eq = '\0';
        char *k = trim(s);
        char *v = trim(eq + 1);
        if (strcmp(k, "ver") == 0)
            ver = atoi(v);
        else if (strcmp(k, "family") == 0)
            snprintf(g_family, sizeof g_family, "%s", v);
        else if (strcmp(k, "can_sf") == 0)
            g_caps_sf = atoi(v) ? 1 : 0;
        else if (strcmp(k, "can_dm") == 0)
            g_caps_dm = atoi(v) ? 1 : 0;
        else if (strcmp(k, "vendor_keys") == 0)
            snprintf(g_caps_vendor_keys, sizeof g_caps_vendor_keys, "%s", v);
        else if (strcmp(k, "native_max") == 0)
            g_caps_native_max = atoi(v);
        else if (strcmp(k, "panel_max") == 0)
            g_caps_panel_max = atoi(v);
        else if (strcmp(k, "touch_node") == 0)
            snprintf(g_caps_touch_node, sizeof g_caps_touch_node, "%s", v);
        else if (strcmp(k, "touch_writable") == 0)
            g_caps_touch_writable = atoi(v) ? 1 : 0;
        else if (strcmp(k, "touch_input") == 0)
            snprintf(g_caps_touch_input, sizeof g_caps_touch_input, "%s", v);
    }
    fclose(f);
    return ver == 1 ? 0 : -1;
}

static void caps_detect(void)
{
    if (access("/data/adb/RRS", F_OK) != 0)
        mkdir("/data/adb/RRS", 0755);
    if (g_family[0] == '\0' || strcmp(g_family, "other") == 0)
        detect_family();
    g_caps_panel_max = g_nmodes > 0 ? g_modes[0].fps : 0;
    g_caps_native_max = caps_native_max_from_display(g_caps_panel_max);
    g_caps_sf = caps_test_sf1035();
    g_caps_dm = caps_displaymanager_ok();
    caps_detect_vendor_keys(g_caps_vendor_keys, sizeof g_caps_vendor_keys);
    g_caps_touch_writable = caps_detect_touch_node(g_caps_touch_node,
                                                   sizeof g_caps_touch_node);
    if (!g_ignore_touch)
        open_touch();
    snprintf(g_caps_touch_input, sizeof g_caps_touch_input, "%s", g_touch_path);
    caps_write();
}

static void caps_print(void)
{
    printf("caps_family=%s\n", g_family);
    printf("caps_sf=%d\n", g_caps_sf);
    printf("caps_dm=%d\n", g_caps_dm);
    printf("caps_vendor_keys=%s\n", g_caps_vendor_keys);
    printf("caps_native_max=%d\n", g_caps_native_max);
    printf("caps_panel_max=%d\n", g_caps_panel_max);
    printf("caps_touch_node=%s\n", g_caps_touch_node);
    printf("caps_touch_writable=%d\n", g_caps_touch_writable);
    printf("caps_touch_input=%s\n", g_caps_touch_input);
}

/* ===================== 游戏列表 ===================== */

static const char *const k_pkgs[] = {
    "com.tencent.tmgp.sgame", "com.tencent.tmgp.sgamece",
    "com.levelinfinite.sgameGlobal", "com.levelinfinite.sgameGlobal.midaspay",
    "com.tencent.lolm", "com.tencent.jkchess", "com.tencent.tmgp.wzsy",
    "com.tencent.tmgp.pubgmhd", "com.tencent.tmgp.cod", "com.tencent.tmgp.dfm",
    "com.tencent.mf.uam", "com.tencent.tmgp.cf", "com.tencent.ig",
    "com.tencent.igce", "com.pubg.imobile", "com.pubg.krmobile",
    "com.rekoo.pubgm", "com.vng.pubgmobile", "com.garena.game.codm",
    "com.tencent.KiHan", "com.tencent.tmgp.nz", "com.tencent.tmgp.speedmobile",
    "com.tencent.rmcn", "com.miHoYo.Yuanshen", "com.miHoYo.ys.bilibili",
    "com.miHoYo.ys.mi", "com.miHoYo.hkrpg", "com.miHoYo.hkrpg.bilibili",
    "com.miHoYo.Nap", "com.miHoYo.Nap.bilibili", "com.netease.dwrg",
    "com.netease.dwrg.nearme.gamecenter", "com.netease.dwrg5.vivo",
    "com.netease.l22", "com.netease.onmyoji", "com.netease.sky",
    "com.netease.yhtj", "com.netease.yhtj.nearme.gamecenter",
    "com.netease.race", "com.netease.party", "com.netease.mrzh",
    "com.netease.ko", "com.kurogame.mingchao",
    "com.kurogame.mingchao.bilibili", "com.kurogame.wutheringwaves.global",
    "com.kurogame.haru.hero", "com.pwrd.ht", "com.pwrd.ht.bilibili",
    "com.pwrd.yh", "com.hypergryph.arknights", "com.hypergryph.endfield",
    "com.axlebolt.standoff2", "com.axlebolt.standoff2.huawei",
    "com.sofunny.Sausage", "com.hottagames.yh.laohu",
    "com.riotgames.valorant", "com.lilith.game", "com.hermes.p6game",
    "com.mojang.minecraftpe", "com.supercell.clashofclans",
    "com.supercell.brawlstars", "com.activision.callofduty.shooter",
};

static const char *const k_keywords[] = {
    "tmgp.sgame", "levelinfinite.sgame", "tmgp.pubgmhd", "tmgp.cod",
    "tmgp.dfm", "tmgp.cf", "tmgp.speedmobile", "tmgp.nz", "tmgp.wzsy",
    "tencent.lolm", "tencent.jkchess", "tencent.KiHan", "tencent.mf.uam",
    "tencent.ig", "tencent.igce", "pubg.imobile", "pubg.krmobile",
    "rekoo.pubgm", "vng.pubgmobile", "garena.game.codm", "tencent.rmcn",
    "miHoYo.Yuanshen", "miHoYo.hkrpg", "miHoYo.Nap", "netease.dwrg",
    "netease.l22", "netease.onmyoji", "netease.sky", "netease.yhtj",
    "netease.race", "netease.party", "netease.mrzh", "netease.ko",
    "kurogame.mingchao", "kurogame.haru.hero", "kurogame.wuthering",
    "pwrd.ht", "pwrd.yh", "hypergryph.arknights", "hypergryph.endfield",
    "axlebolt.standoff2", "sofunny.Sausage", "riotgames.valorant",
    "hermes.p6game", "mojang.minecraftpe", "supercell.clashofclans",
    "supercell.brawlstars", "activision.callofduty.shooter",
};

/* ============ MIUI/HyperOS 游戏加速（Game Turbo）列表 ============
 * 读取 /data/data/com.miui.securitycenter/databases/gamebooster.db 的
 * gamebooster_table.package_name（!='none'），即"游戏加速"里已添加的应用。
 * 只实现读取该表所需的最小 SQLite B-tree 解析。
 */
static char g_gb[MAX_APPS][128];
static int g_gb_n;
static char g_gb_tmp[MAX_APPS][128];
static int g_gb_tmp_n;
static char g_gb_names[MAX_APPS][64];
static char g_gb_tmp_names[MAX_APPS][64];
static long long g_last_gb_ms;

static unsigned gb_be16(const unsigned char *p) { return ((unsigned)p[0] << 8) | p[1]; }
static unsigned gb_be32(const unsigned char *p) { return ((unsigned)p[0] << 24) | ((unsigned)p[1] << 16) | ((unsigned)p[2] << 8) | p[3]; }

static unsigned long long gb_varint(const unsigned char **pp, const unsigned char *end)
{
    const unsigned char *p = *pp;
    unsigned long long v = 0;
    for (int i = 0; i < 9 && p < end; i++) {
        unsigned char b = *p++;
        if (i == 8) { v = (v << 8) | b; break; }
        v = (v << 7) | (b & 0x7f);
        if (!(b & 0x80)) break;
    }
    *pp = p;
    return v;
}

struct gbcol { unsigned long long st; const unsigned char *p; size_t n; };

static int gb_record(const unsigned char *rec, size_t len, struct gbcol *cols, int maxcols)
{
    const unsigned char *p = rec, *end = rec + len;
    unsigned long long hs = gb_varint(&p, end);
    if (hs < 1 || rec + hs > end)
        return -1;
    const unsigned char *he = rec + hs;
    const unsigned char *body = he;
    int n = 0;
    while (p < he && n < maxcols) {
        unsigned long long st = gb_varint(&p, he);
        size_t sz;
        if (st == 0) sz = 0;
        else if (st <= 4) sz = (size_t)st;
        else if (st == 5) sz = 6;
        else if (st == 6 || st == 7) sz = 8;
        else if (st == 8 || st == 9) sz = 0;
        else if (st >= 12) sz = (st & 1) ? (size_t)((st - 13) / 2) : (size_t)((st - 12) / 2);
        else return -1;
        if (body + sz > end)
            return -1;
        cols[n].st = st;
        cols[n].p = body;
        cols[n].n = sz;
        body += sz;
        n++;
    }
    return n;
}

static long long gb_int(const struct gbcol *c)
{
    long long v = 0;
    for (size_t i = 0; i < c->n; i++)
        v = (v << 8) | c->p[i];
    if (c->n > 0 && c->n < 8 && (c->p[0] & 0x80))
        v -= ((long long)1 << (c->n * 8));
    return v;
}

static int gb_text(const struct gbcol *c, char *out, size_t outsz)
{
    if (c->st < 13 || (c->st & 1) == 0)
        return -1;
    size_t n = c->n < outsz - 1 ? c->n : outsz - 1;
    memcpy(out, c->p, n);
    out[n] = '\0';
    return 0;
}

static void gb_tmp_add(const char *pkg, const char *name)
{
    if (pkg == NULL || pkg[0] == '\0' || strcmp(pkg, "none") == 0 || strlen(pkg) >= 127)
        return;
    for (int i = 0; i < g_gb_tmp_n; i++) {
        if (strcmp(g_gb_tmp[i], pkg) == 0) {
            if (name != NULL && name[0] != '\0' && g_gb_tmp_names[i][0] == '\0')
                snprintf(g_gb_tmp_names[i], sizeof g_gb_tmp_names[i], "%s", name);
            return;
        }
    }
    if (g_gb_tmp_n >= MAX_APPS)
        return;
    snprintf(g_gb_tmp[g_gb_tmp_n], 128, "%s", pkg);
    snprintf(g_gb_tmp_names[g_gb_tmp_n], 64, "%s", name ? name : "");
    g_gb_tmp_n++;
}

static void gb_scan_page(int fd, int page_no, int ps, int depth,
                         int pkg_col, int name_col)
{
    if (depth > 8 || page_no <= 0)
        return;
    unsigned char *buf = malloc((size_t)ps);
    if (buf == NULL)
        return;
    if (pread(fd, buf, (size_t)ps, (off_t)(page_no - 1) * ps) != ps) {
        free(buf);
        return;
    }
    int hdr = (page_no == 1) ? 100 : 0;
    int type = buf[hdr];
    int ncell = (int)gb_be16(buf + hdr + 3);
    if (type == 0x0d) {          /* 表叶子页 */
        for (int i = 0; i < ncell; i++) {
            int off = (int)gb_be16(buf + hdr + 8 + i * 2);
            if (off <= 0 || off >= ps)
                continue;
            const unsigned char *p = buf + off, *e = buf + ps;
            unsigned long long plen = gb_varint(&p, e);
            (void)gb_varint(&p, e);   /* rowid */
            if (plen == 0 || plen > 512 || p + plen > e)
                continue;             /* 溢页记录一律跳过 */
            struct gbcol cols[24];
            int n = gb_record(p, (size_t)plen, cols, 24);
            if (n <= pkg_col)
                continue;
            char pkg[128], nm[64];
            if (gb_text(&cols[pkg_col], pkg, sizeof pkg) == 0) {
                nm[0] = '\0';
                if (name_col >= 0 && n > name_col)
                    gb_text(&cols[name_col], nm, sizeof nm);
                gb_tmp_add(pkg, nm);
            }
        }
    } else if (type == 0x05) {   /* 表内部页 */
        int right = (int)gb_be32(buf + hdr + 8);
        for (int i = 0; i < ncell; i++) {
            int off = (int)gb_be16(buf + hdr + 12 + i * 2);
            if (off <= 0 || off >= ps)
                continue;
            int child = (int)gb_be32(buf + off);
            gb_scan_page(fd, child, ps, depth + 1, pkg_col, name_col);
        }
        gb_scan_page(fd, right, ps, depth + 1, pkg_col, name_col);
    }
    free(buf);
}

static int gb_root_page(int fd, int ps, const char *table)
{
    unsigned char *buf = malloc((size_t)ps);
    if (buf == NULL)
        return -1;
    if (pread(fd, buf, (size_t)ps, 0) != ps) {
        free(buf);
        return -1;
    }
    if (memcmp(buf, "SQLite format 3\0", 16) != 0) {
        free(buf);
        return -1;
    }
    int hdr = 100, type = buf[hdr];
    if (type != 0x0d) {
        free(buf);
        return -1;
    }
    int ncell = (int)gb_be16(buf + hdr + 3);
    int root = -1;
    for (int i = 0; i < ncell; i++) {
        int off = (int)gb_be16(buf + hdr + 8 + i * 2);
        if (off <= 0 || off >= ps)
            continue;
        const unsigned char *p = buf + off, *e = buf + ps;
        unsigned long long plen = gb_varint(&p, e);
        (void)gb_varint(&p, e);
        if (plen == 0 || plen > 1024 || p + plen > e)
            continue;
        struct gbcol cols[8];
        int n = gb_record(p, (size_t)plen, cols, 8);
        if (n < 4)
            continue;
        char name[64];
        if (gb_text(&cols[1], name, sizeof name) != 0)
            continue;
        if (strcmp(name, table) == 0) {
            root = (int)gb_int(&cols[3]);
            break;
        }
    }
    free(buf);
    return root;
}

/* 部分 HyperOS（平板等）不生成 gamebooster.db，游戏列表在 settings 里：
 * gamebooster_perf_level_cross_process_<pkg>=1 */
static void gb_scan_settings(const char *txt)
{
    static const char prefix[] = "gamebooster_perf_level_cross_process_";
    size_t plen = sizeof prefix - 1;
    const char *p = txt;
    while (p != NULL && *p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (len > plen && strncmp(p, prefix, plen) == 0) {
            char pkg[128];
            size_t k = len - plen;
            if (k >= sizeof pkg)
                k = sizeof pkg - 1;
            memcpy(pkg, p + plen, k);
            pkg[k] = '\0';
            char *eq = strchr(pkg, '=');
            if (eq != NULL)
                *eq = '\0';
            gb_tmp_add(pkg, NULL);
        }
        if (nl == NULL)
            break;
        p = nl + 1;
    }
}

/* Android 标准游戏分类：cmd package query-activities 的 CATEGORY_GAME。
 * MIUI/Game Turbo 之外的厂商（以及部分未登记游戏）用这个兜底。 */
static int gb_pkg_valid(const char *pkg)
{
    if (pkg == NULL || pkg[0] == '\0' || pkg[0] == '.' || strchr(pkg, '.') == NULL)
        return 0;
    for (const char *p = pkg; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '.' && *p != '_')
            return 0;
    return 1;
}

static void gb_scan_game_components(const char *txt)
{
    /* --brief 的输出在不同 Android 版本上可能是逐行，也可能是
     * "N activities found: pkg/.Act, pkg/.Act" 一整行；直接按每个 '/'
     * 向前取包名，两种格式都能处理。 */
    const char *p = txt;
    while ((p = strchr(p, '/')) != NULL) {
        const char *start = p;
        while (start > txt &&
               (isalnum((unsigned char)start[-1]) ||
                start[-1] == '.' || start[-1] == '_'))
            start--;
        size_t len = (size_t)(p - start);
        if (len > 0 && len < 127) {
            char pkg[128];
            memcpy(pkg, start, len);
            pkg[len] = '\0';
            if (gb_pkg_valid(pkg))
                gb_tmp_add(pkg, NULL);
        }
        p++;
    }
}

static void load_gb_games(void)
{
    struct gb_db {
        const char *path;
        const char *table;
        int pkg_col;
        int name_col;
    };
    static const struct gb_db dbs[] = {
        { "/data/data/com.miui.securitycenter/databases/gamebooster.db",
          "gamebooster_table", 1, 2 },
        { "/data/data/com.miui.securityadd/databases/gamebooster.db",
          "gamebooster_table", 1, 2 },
        { "/data/data/com.vivo.gamecube/databases/support_dimension_list.db",
          "game_dimen", 3, 4 },
    };
    g_gb_tmp_n = 0;
    int had_db = 0;
    for (size_t i = 0; i < sizeof dbs / sizeof dbs[0]; i++) {
        int fd = open(dbs[i].path, O_RDONLY);
        if (fd < 0)
            continue;
        unsigned char h[100];
        if (pread(fd, h, sizeof h, 0) != (ssize_t)sizeof h ||
            memcmp(h, "SQLite format 3\0", 16) != 0) {
            close(fd);
            continue;
        }
        int ps = (int)gb_be16(h + 16);
        if (ps == 1)
            ps = 65536;
        if (ps < 512 || ps > 65536) {
            close(fd);
            continue;
        }
        int root = gb_root_page(fd, ps, dbs[i].table);
        if (root > 0)
            gb_scan_page(fd, root, ps, 0, dbs[i].pkg_col, dbs[i].name_col);
        close(fd);
        if (g_gb_tmp_n > 0)
            had_db = 1;
    }

    /* 没有厂商游戏库时，读取 PackageManager 的 GAME 分类。 */
    int before_generic = g_gb_tmp_n;
    if (!had_db) {
        char *gout = malloc(262144);
        if (gout != NULL) {
            if (run_cap((char *const[]){ "cmd", "package", "query-activities",
                                         "--brief", "-a", "android.intent.action.MAIN",
                                         "-c", "android.intent.category.GAME", NULL },
                        gout, 262144) == 0)
                gb_scan_game_components(gout);
            free(gout);
        }
    }
    int had_generic = g_gb_tmp_n > before_generic;

    /* 没有厂商数据库也没有标准游戏分类时，才退回 settings 列表。
     * settings 里的 gamebooster_perf_level_cross_process_* 视频工具箱也会写，
     * 直接用会把红果短剧/网易云这类视频应用误判成游戏。 */
    char *out = (had_db || had_generic) ? NULL : malloc(262144);
    if (out != NULL) {
        for (int ns = 0; ns < 2; ns++) {
            const char *n = ns ? "global" : "secure";
            if (run_cap((char *const[]){ "settings", "list", (char *)n, NULL },
                        out, 262144) == 0)
                gb_scan_settings(out);
        }
        free(out);
    }

    pthread_mutex_lock(&g_ext_lock);
    int changed = (g_gb_tmp_n != g_gb_n);
    if (!changed) {
        for (int i = 0; i < g_gb_n && !changed; i++) {
            int found = 0;
            for (int j = 0; j < g_gb_tmp_n; j++) {
                if (strcmp(g_gb_tmp[j], g_gb[i]) == 0) { found = 1; break; }
            }
            if (!found)
                changed = 1;
        }
    }
    memcpy(g_gb, g_gb_tmp, sizeof g_gb);
    memcpy(g_gb_names, g_gb_tmp_names, sizeof g_gb_names);
    g_gb_n = g_gb_tmp_n;
    pthread_mutex_unlock(&g_ext_lock);
    g_last_gb_ms = now_ms();
    if (changed)
        log_msg("game list: %d games (%s%s%s)", g_gb_n,
                had_db ? "db" : "", had_generic ? (had_db ? "+category" : "category") : "",
                (!had_db && !had_generic) ? "settings" : "");
}

static int is_game_any(const char *pkg)
{
    if (pkg == NULL || pkg[0] == '\0')
        return 0;

    pthread_mutex_lock(&g_ext_lock);
    for (int i = 0; i < g_ext_count; i++) {
        if (strcmp(g_ext[i], pkg) == 0) {
            int isgame = g_ext_game[i];
            pthread_mutex_unlock(&g_ext_lock);
            return isgame ? 1 : 0;
        }
    }
    for (int i = 0; i < g_gb_n; i++) {
        if (strcmp(g_gb[i], pkg) == 0) {
            pthread_mutex_unlock(&g_ext_lock);
            return 1;
        }
    }
    pthread_mutex_unlock(&g_ext_lock);

    for (size_t i = 0; i < sizeof k_pkgs / sizeof k_pkgs[0]; i++)
        if (strcmp(k_pkgs[i], pkg) == 0)
            return 1;
    for (size_t i = 0; i < sizeof k_keywords / sizeof k_keywords[0]; i++)
        if (strstr(pkg, k_keywords[i]) != NULL)
            return 1;
    return 0;
}

static void load_ext_games(void)
{
    char line[512];
    char tmp[MAX_APPS][128];
    int tmpfps[MAX_APPS];
    int tmpntiers[MAX_APPS];
    int tmpdelays[MAX_APPS][APP_TIERS_MAX];
    int tmpndelays[MAX_APPS];
    char tmprate[MAX_APPS][48];
    unsigned char tmpflags[MAX_APPS];
    unsigned char tmpgame[MAX_APPS];
    int tmptiers[MAX_APPS][APP_TIERS_MAX];
    int count = 0;
    const char *paths[] = {
        "/data/adb/RRS/AppList",          /* 手动段 + 末尾 #auto 自动段 */
        "/data/adb/RRS/GameList",        /* 旧文件名，仅兼容迁移 */
        "/sdcard/Android/Game/RRS_GameList",
        "/storage/emulated/0/Android/Game/RRS_GameList",
    };

    int have_applist = (access(paths[0], F_OK) == 0);

    /* mtime/size 没变就不再解析（前台切换很频繁，避免重复读文件） */
    static time_t last_mt;
    static long last_sz;
    struct stat st0;
    if (have_applist && stat(paths[0], &st0) == 0) {
        if (g_ext_count > 0 && st0.st_mtime == last_mt && (long)st0.st_size == last_sz)
            return;
        last_mt = st0.st_mtime;
        last_sz = (long)st0.st_size;
    }
    for (size_t pi = 0; pi < sizeof paths / sizeof paths[0]; pi++) {
        /* AppList 存在时不再读旧的 GameList / 旧位置，避免已删除的条目复活 */
        if (have_applist && pi >= 1)
            continue;
        FILE *f = fopen(paths[pi], "r");
        if (f == NULL)
            continue;
        int sect = -1;
        while (fgets(line, sizeof line, f) != NULL) {
            char *s = trim(line);
            if (*s == '#') {
                if (strncmp(s, "#auto", 5) == 0)
                    break;              /* 旧文件的自动段：忽略 */
                if (strstr(s, "应用") != NULL)
                    sect = 0;
                else if (strstr(s, "游戏") != NULL)
                    sect = 1;
                continue;
            }
            if (*s == '\0')
                continue;
            char *sp = s;
            while (*sp && !isspace((unsigned char)*sp))
                sp++;
            char *rest = (*sp != '\0') ? sp + 1 : sp;
            *sp = '\0';
            if (strchr(s, '.') == NULL || strlen(s) > 127)
                continue;

            /* 包名后的词：名称忽略；top/off/数字 = 单独刷新率；
             * 逗号列表 = 该应用智能档位；nogame = 不当作游戏 */
            int fps = 0, ntiers = 0, flags = 0;
            int tiers[APP_TIERS_MAX];
            int delays[APP_TIERS_MAX];
            int ndelays = 0;
            char rate[48];
            rate[0] = '\0';
            while (*rest) {
                while (*rest && isspace((unsigned char)*rest))
                    rest++;
                if (*rest == '\0')
                    break;
                char *tok = rest;
                while (*rest && !isspace((unsigned char)*rest))
                    rest++;
                if (*rest)
                    *rest++ = '\0';
                if (tok[0] == '#')
                    break;
                if (strncmp(tok, "delays=", 7) == 0) {
                    char lb[96];
                    snprintf(lb, sizeof lb, "%s", tok + 7);
                    char *sv2 = NULL;
                    for (char *t3 = strtok_r(lb, ",", &sv2); t3 != NULL;
                         t3 = strtok_r(NULL, ",", &sv2)) {
                        int x = atoi(t3);
                        if (x >= 0 && x <= 60000 && ndelays < APP_TIERS_MAX)
                            delays[ndelays++] = x;
                    }
                    continue;
                }
                if (strncmp(tok, "rate=", 5) == 0) {
                    snprintf(rate, sizeof rate, "%s", tok + 5);
                    continue;
                }
                if (strcasecmp(tok, "nogame") == 0) {
                    flags |= EXTF_NOGAME;
                    continue;
                }
                if (strcasecmp(tok, "game") == 0) {
                    flags |= EXTF_GAME;
                    continue;
                }
                if (strchr(tok, ',') != NULL) {
                    int tv[APP_TIERS_MAX], tn = 0;
                    char lbuf[128];
                    snprintf(lbuf, sizeof lbuf, "%s", tok);
                    char *sv = NULL;
                    int want_auto = 0;
                    for (char *t2 = strtok_r(lbuf, ",", &sv); t2 != NULL;
                         t2 = strtok_r(NULL, ",", &sv)) {
                        if (strcasecmp(t2, "auto") == 0 ||
                            strcmp(t2, "自适应") == 0) {
                            want_auto = 1;
                            continue;
                        }
                        int x = atoi(t2);
                        if (x > 0 && x <= 1000 && tn < APP_TIERS_MAX)
                            tv[tn++] = x;
                    }
                    if (tn > 0 || want_auto) {
                        for (int a = 1; a < tn; a++)
                            for (int b = a; b > 0 && tv[b - 1] < tv[b]; b--) {
                                int t3 = tv[b];
                                tv[b] = tv[b - 1];
                                tv[b - 1] = t3;
                            }
                        for (int a = 0; a < tn; a++)
                            tiers[a] = tv[a];
                        if (want_auto && tn < APP_TIERS_MAX) {
                            if (tn == 0) {
                                int top = effective_cap();
                                if (top <= 0)
                                    top = g_top;
                                int idx = mode_for_fps(top, 1);
                                tiers[tn++] = idx >= 0 ? g_modes[idx].fps : top;
                            }
                            tiers[tn++] = TIER_AUTO;
                        }
                        ntiers = tn;
                        fps = -3;
                    }
                    continue;
                }
                char *end = NULL;
                long v = strtol(tok, &end, 10);
                if (end != NULL && *end == '\0' && end != tok) {
                    if (v > 0 && v <= 1000)
                        fps = (int)v;
                } else if (strcasecmp(tok, "auto") == 0 || strcmp(tok, "自适应") == 0) {
                    if (ntiers == 0 && fps > 0) {
                        tiers[0] = fps;
                        ntiers = 1;
                    }
                    if (ntiers >= 1 && ntiers < APP_TIERS_MAX) {
                        tiers[ntiers++] = TIER_AUTO;
                        fps = -3;
                    } else {
                        int top = effective_cap();
                        if (top <= 0)
                            top = g_top;
                        int idx = mode_for_fps(top, 1);
                        tiers[0] = idx >= 0 ? g_modes[idx].fps : top;
                        tiers[1] = TIER_AUTO;
                        ntiers = 2;
                        fps = -3;
                    }
                } else if (strcasecmp(tok, "top") == 0) {
                    fps = -1;
                }
            }

            int dup = 0;
            for (int i = 0; i < count; i++)
                if (strcmp(tmp[i], s) == 0) { dup = 1; break; }
            if (dup)
                continue;
            snprintf(tmp[count], sizeof tmp[count], "%s", s);
            tmpfps[count] = fps;
            tmpntiers[count] = ntiers;
            tmpflags[count] = (unsigned char)flags;
            if (sect == 1)
                tmpgame[count] = 1;
            else if (sect == 0)
                tmpgame[count] = 0;
            else
                tmpgame[count] = (fps == 0) ? 1 : 0;   /* 旧文件：无刷新率算游戏 */
            for (int a = 0; a < ntiers; a++)
                tmptiers[count][a] = tiers[a];
            tmpndelays[count] = ndelays;
            for (int a = 0; a < ndelays; a++)
                tmpdelays[count][a] = delays[a];
            snprintf(tmprate[count], sizeof tmprate[count], "%s", rate);
            count++;
            if (count >= MAX_APPS)
                break;
        }
        fclose(f);
    }

    pthread_mutex_lock(&g_ext_lock);
    memcpy(g_ext, tmp, (size_t)count * 128);
    memcpy(g_ext_fps, tmpfps, (size_t)count * sizeof tmpfps[0]);
    memcpy(g_ext_ntiers, tmpntiers, (size_t)count * sizeof tmpntiers[0]);
    memcpy(g_ext_flags, tmpflags, (size_t)count * sizeof tmpflags[0]);
    memcpy(g_ext_game, tmpgame, (size_t)count * sizeof tmpgame[0]);
    memcpy(g_ext_tiers, tmptiers, (size_t)count * sizeof tmptiers[0]);
    memcpy(g_ext_ndelays, tmpndelays, (size_t)count * sizeof tmpndelays[0]);
    memcpy(g_ext_delays, tmpdelays, (size_t)count * sizeof tmpdelays[0]);
    memcpy(g_ext_rate, tmprate, (size_t)count * sizeof tmprate[0]);
    g_ext_count = count;
    pthread_mutex_unlock(&g_ext_lock);
}

/* 前台应用在 GameList 里配置的单独刷新率：0=无 -1=top -2=off >0=帧率 */
static int ext_fps_for(const char *pkg)
{
    int r = 0;
    if (pkg == NULL || pkg[0] == '\0')
        return 0;
    pthread_mutex_lock(&g_ext_lock);
    for (int i = 0; i < g_ext_count; i++) {
        if (strcmp(g_ext[i], pkg) == 0) {
            r = g_ext_fps[i];
            if (r == -2) r = 0;
            break;
        }
    }
    pthread_mutex_unlock(&g_ext_lock);
    return r;
}

/* 前台应用的多档（智能）配置；返回档位个数 */
static int ext_tiers_for(const char *pkg, int *out, int maxn)
{
    int n = 0;
    if (pkg == NULL || pkg[0] == '\0')
        return 0;
    pthread_mutex_lock(&g_ext_lock);
    for (int i = 0; i < g_ext_count; i++) {
        if (strcmp(g_ext[i], pkg) == 0) {
            n = g_ext_ntiers[i];
            if (n > maxn)
                n = maxn;
            for (int a = 0; a < n; a++)
                out[a] = g_ext_tiers[i][a];
            break;
        }
    }
    pthread_mutex_unlock(&g_ext_lock);
    return n;
}

/* 取该应用的每段停留与上报率（可缺省） */
static void ext_cfg_for(const char *pkg, int *delays, int *ndelays, char *rate, size_t sz)
{
    *ndelays = 0;
    rate[0] = '\0';
    if (pkg == NULL || pkg[0] == '\0')
        return;
    pthread_mutex_lock(&g_ext_lock);
    for (int i = 0; i < g_ext_count; i++) {
        if (strcmp(g_ext[i], pkg) == 0) {
            *ndelays = g_ext_ndelays[i];
            for (int a = 0; a < *ndelays && a < APP_TIERS_MAX; a++)
                delays[a] = g_ext_delays[i][a];
            snprintf(rate, sz, "%s", g_ext_rate[i]);
            break;
        }
    }
    pthread_mutex_unlock(&g_ext_lock);
}

/* 应用多档的第 idx 段停留：应用自己配了就用它，否则从全局 smart_delays 尾部对齐取 */
static int app_delay(int idx)
{
    if (idx < 0)
        return 1000;
    if (g_fg_ndelays > 0) {
        if (idx < g_fg_ndelays)
            return g_fg_delays[idx];
        return g_fg_delays[g_fg_ndelays - 1];
    }
    int nseg = g_fg_ntiers > 0 ? g_fg_ntiers - 1 : 0;   /* 应用档位需要的段数 */
    if (nseg > 0 && g_ntiers > 1) {
        int gseg = g_ntiers - 1;                        /* 全局实际段数 */
        int off = gseg - nseg;                          /* 从全局尾部对齐 */
        if (off >= 0 && off + idx < gseg)
            return g_delays[off + idx];
        if (idx < gseg)
            return g_delays[idx];
        return g_delays[gseg - 1];
    }
    return 1000;
}

/* ===================== GameList 自动生成 ===================== */

struct gl_cand { char pkg[128]; char name[64]; };

static int gl_has(const struct gl_cand *a, int n, const char *pkg)
{
    for (int i = 0; i < n; i++)
        if (strcmp(a[i].pkg, pkg) == 0)
            return 1;
    return 0;
}

static int pkg_installed(const char *list, const char *pkg)
{
    char pat[160];
    snprintf(pat, sizeof pat, "package:%s", pkg);
    size_t pl = strlen(pat);
    const char *p = list;
    while ((p = strstr(p, pat)) != NULL) {
        if (p == list || p[-1] == '\n') {
            char c = p[pl];
            if (c == '\n' || c == '\r' || c == '\0')
                return 1;
        }
        p += pl;
    }
    return 0;
}

/* 扫描本机已安装游戏（Game Turbo + 内置表），写进 GameList 的自动区；
 * 手动行原样保留，自动区每次启动重建（卸载/删除后不会残留）。 */
static int line_has_rate(const char *t)
{
    char buf[512];
    snprintf(buf, sizeof buf, "%s", t);
    char *save = NULL;
    int idx = 0, rate = 0;
    for (char *tok = strtok_r(buf, " \t", &save); tok != NULL;
         tok = strtok_r(NULL, " \t", &save), idx++) {
        if (idx == 0)
            continue;
        if (strcasecmp(tok, "top") == 0 ||
            strcasecmp(tok, "auto") == 0 || strcmp(tok, "自适应") == 0) {
            rate = 1;
            continue;
        }
        if (strchr(tok, ',') != NULL) {
            char lb[256];
            snprintf(lb, sizeof lb, "%s", tok);
            char *sv = NULL;
            int any = 0, ok = 1;
            for (char *p = strtok_r(lb, ",", &sv); p != NULL;
                 p = strtok_r(NULL, ",", &sv)) {
                if (strcasecmp(p, "auto") == 0 || strcmp(p, "自适应") == 0) {
                    any = 1;
                    continue;
                }
                char *end = NULL;
                long v = strtol(p, &end, 10);
                if (end == NULL || *end != '\0' || end == p || v <= 0) {
                    ok = 0;
                    break;
                }
                any = 1;
            }
            if (ok && any) {
                rate = 1;
                continue;
            }
        }
        char *end = NULL;
        strtol(tok, &end, 10);
        if (end != NULL && *end == '\0' && end != tok)
            rate = 1;
    }
    return rate;
}

/* 把自动识别的游戏追加到 AppList 的「游戏」段（不再写 #auto 注释） */
/* AppList 同包去重：保留字段最多的一条，位置保持在第一次出现处 */
static void dedupe_applist(void)
{
    const char *path = "/data/adb/RRS/AppList";
    FILE *f = fopen(path, "r");
    if (f == NULL)
        return;
    static char buf[262144];
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = '\0';
    if (n == 0)
        return;

    char *line[4096];
    int cnt = 0;
    for (char *p = buf; *p && cnt < 4096;) {
        line[cnt++] = p;
        char *nl = strchr(p, '\n');
        if (nl == NULL)
            break;
        *nl = '\0';
        p = nl + 1;
    }
    char pkg[4096][128];
    int nf[4096], best[4096];
    for (int i = 0; i < cnt; i++) {
        nf[i] = 0;
        best[i] = i;
        pkg[i][0] = '\0';
        char *t = trim(line[i]);
        if (*t == '\0' || *t == '#')
            continue;
        int c = 0;
        for (char *q = t; *q; q++)
            if (*q == ' ')
                c++;
        nf[i] = c + 1;
        snprintf(pkg[i], sizeof pkg[i], "%s", t);
        {
            char *sp = strchr(pkg[i], ' ');
            if (sp != NULL)
                *sp = '\0';
        }
    }
    for (int i = 0; i < cnt; i++) {
        if (pkg[i][0] == '\0')
            continue;
        int found = -1;
        for (int j = 0; j < i; j++) {
            if (pkg[j][0] != '\0' && strcmp(pkg[j], pkg[i]) == 0) {
                found = j;
                break;
            }
        }
        if (found >= 0) {
            if (nf[i] > nf[best[found]])
                best[found] = i;
        }
    }
    FILE *o = fopen("/data/adb/RRS/AppList.tmp", "w");
    if (o == NULL)
        return;
    for (int i = 0; i < cnt; i++) {
        if (pkg[i][0] == '\0') {
            fprintf(o, "%s\n", line[i]);
            continue;
        }
        int seen_before = 0;
        for (int j = 0; j < i; j++)
            if (pkg[j][0] != '\0' && strcmp(pkg[j], pkg[i]) == 0) {
                seen_before = 1;
                break;
            }
        if (seen_before)
            continue;
        fprintf(o, "%s\n", line[best[i]]);
    }
    fclose(o);
    rename("/data/adb/RRS/AppList.tmp", path);
    chmod(path, 0644);
}

static void gen_gamelist(void)
{
    const char *path = "/data/adb/RRS/AppList";
    if (!cfg_auto_gamelist)
        return;

    char *orig = NULL;
    size_t olen = 0;
    FILE *f = fopen(path, "r");
    if (f != NULL) {
        fseek(f, 0, SEEK_END);
        long sz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (sz > 0 && sz < 262144) {
            orig = malloc((size_t)sz + 1);
            if (orig != NULL) {
                olen = fread(orig, 1, (size_t)sz, f);
                orig[olen] = '\0';
            }
        }
        fclose(f);
    }

    char *inst = malloc(1 << 20);
    if (inst == NULL) { free(orig); return; }
    if (run_cap((char *const[]){ "pm", "list", "packages", NULL }, inst, 1 << 20) != 0) {
        free(inst); free(orig); return;
    }

    struct gl_cand *cand = calloc(600, sizeof *cand);
    struct gl_cand *kept = calloc(600, sizeof *kept);
    char *apps = malloc(262144), *games = malloc(262144);
    if (cand == NULL || kept == NULL || apps == NULL || games == NULL) {
        free(inst); free(orig); free(cand); free(kept); free(apps); free(games);
        return;
    }
    int nc = 0, kept_n = 0;
    size_t ao = 0, go = 0;

    pthread_mutex_lock(&g_ext_lock);
    for (int i = 0; i < g_gb_n && nc < 600; i++) {
        if (!pkg_installed(inst, g_gb[i]) || gl_has(cand, nc, g_gb[i]))
            continue;
        snprintf(cand[nc].pkg, sizeof cand[nc].pkg, "%s", g_gb[i]);
        snprintf(cand[nc].name, sizeof cand[nc].name, "%s", g_gb_names[i]);
        nc++;
    }
    pthread_mutex_unlock(&g_ext_lock);
    for (size_t i = 0; i < sizeof k_pkgs / sizeof k_pkgs[0] && nc < 600; i++) {
        const char *pkg = k_pkgs[i];
        if (!pkg_installed(inst, pkg) || gl_has(cand, nc, pkg))
            continue;
        snprintf(cand[nc].pkg, sizeof cand[nc].pkg, "%s", pkg);
        nc++;
    }

    /* 按原分段重建：应用段原样保留；游戏段里无刷新率且属于自动识别的丢弃，稍后重建 */
    if (orig != NULL) {
        int in_game = 0;
        char *p = orig;
        while (*p) {
            char *nl = strchr(p, '\n');
            size_t len = nl ? (size_t)(nl - p + 1) : strlen(p);
            char line[420];
            if (len > sizeof line - 1)
                len = sizeof line - 1;
            memcpy(line, p, len);
            line[len] = '\0';
            char *t = trim(line);
            if (*t == '#') {
                if (strstr(t, "应用") != NULL) in_game = 0;
                else if (strstr(t, "游戏") != NULL) in_game = 1;
                p += len;
                continue;
            }
            if (*t == '\0') { p += len; continue; }

            char pkg[128] = { 0 };
            snprintf(pkg, sizeof pkg, "%s", t);
            for (char *q = pkg; *q; q++)
                if (*q == ' ' || *q == '\t') { *q = '\0'; break; }
            int rate = line_has_rate(t);
            if (in_game && !rate && gl_has(cand, nc, pkg)) { p += len; continue; }

            char *dst = in_game ? games : apps;
            size_t *po = in_game ? &go : &ao;
            if (*po + len + 1 < 262144) {
                memcpy(dst + *po, p, len);
                *po += len;
                if (dst[*po - 1] != '\n')
                    dst[(*po)++] = '\n';
            }
            if (kept_n < 600)
                snprintf(kept[kept_n++].pkg, sizeof kept[0].pkg, "%s", pkg);
            p += len;
        }
    }

    size_t cap = ao + go + (size_t)nc * 300 + 256;
    char *out = malloc(cap);
    if (out == NULL) { free(inst); free(orig); free(cand); free(kept); free(apps); free(games); return; }
    size_t o = 0;
    o += (size_t)snprintf(out + o, cap - o, "# 应用（单独刷新率）\n");
    if (ao > 0) { memcpy(out + o, apps, ao); o += ao; }
    o += (size_t)snprintf(out + o, cap - o, "\n# 游戏（本机识别 / 手动加入）\n");
    if (go > 0) { memcpy(out + o, games, go); o += go; }
    for (int i = 0; i < nc; i++) {
        if (gl_has(kept, kept_n, cand[i].pkg))
            continue;
        if (cand[i].name[0] != '\0') {
            char nm[64];
            snprintf(nm, sizeof nm, "%s", cand[i].name);
            for (char *q = nm; *q; q++)
                if (*q == '\n' || *q == '\r' || *q == '\t')
                    *q = ' ';
            o += (size_t)snprintf(out + o, cap - o, "%s %s\n", cand[i].pkg, nm);
        } else {
            o += (size_t)snprintf(out + o, cap - o, "%s\n", cand[i].pkg);
        }
    }

    if (orig == NULL || o != olen || memcmp(out, orig, olen) != 0) {
        char tmp[160];
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        FILE *w = fopen(tmp, "w");
        if (w != NULL) {
            fwrite(out, 1, o, w);
            fclose(w);
            rename(tmp, path);
            chmod(path, 0644);
            log_msg("autogames: %d in game section", nc);
        }
    }

    free(inst); free(orig); free(cand); free(kept); free(apps); free(games); free(out);
}

/* ===================== 包名提取 ===================== */

static int extract_pkg(const char *line, char *out)
{
    out[0] = '\0';
    if (line == NULL)
        return -1;
    const char *p = line;
    while (*p) {
        if (*p != ' ' || p[1] != 'u' || !isalnum((unsigned char)p[2])) {
            p++;
            continue;
        }
        const char *q = p + 3;
        while (*q && isalnum((unsigned char)*q))
            q++;
        if (*q != ' ') {
            p++;
            continue;
        }
        while (*q == ' ')
            q++;
        size_t i = 0;
        while (*q && *q != '\n' && *q != ' ' && *q != '/' && *q != '}' && i < 255)
            out[i++] = *q++;
        out[i] = '\0';
        return out[0] ? 0 : -1;
    }
    return -1;
}

/* ===================== 前台/游戏线程 ===================== */

static int run_dumpsys(const char *a, const char *b, char *out, size_t sz)
{
    if (b != NULL)
        return run_cap((char *const[]){ "dumpsys", (char *)a, (char *)b, NULL }, out, sz);
    return run_cap((char *const[]){ "dumpsys", (char *)a, NULL }, out, sz);
}

/* ---- 内容自适应档位 ---- */

#define AUTO_MAX_LAYERS 8
#define AUTO_HIST 2
struct auto_snap {
    long long ms;
    int n;
    int id[AUTO_MAX_LAYERS];
    long long frame[AUTO_MAX_LAYERS];
};
static struct auto_snap g_auto_hist[AUTO_HIST];
static int g_auto_hist_len;

/* 把测量帧率按区间归到内容帧率档：30/45/60/72/90/120/144/165/185 */
static int snap_content_fps(int f)
{
    if (f <= 0 || f > 240)
        return 0;
    if (f <= 32)  return 30;
    if (f <= 52)  return 45;
    if (f <= 66)  return 60;
    if (f <= 80)  return 72;
    if (f <= 100) return 90;
    if (f <= 130) return 120;
    if (f <= 152) return 144;
    if (f <= 175) return 165;
    return 185;
}

/* 内容帧率 → 刷新率：>60 取内容帧率；<60 取内容帧率的整数倍里 >=60 的最小值 */
static int adaptive_refresh(int content)
{
    int target;
    if (content <= 0)
        target = 60;
    else if (content > 60)
        target = content;
    else {
        int k = (60 + content - 1) / content;
        target = k * content;
    }
    int best = -1;
    for (int i = 0; i < g_nmodes; i++)
        if (g_modes[i].fps >= target && (best < 0 || g_modes[i].fps < best))
            best = g_modes[i].fps;
    if (best < 0)
        for (int i = 0; i < g_nmodes; i++)
            if (g_modes[i].fps > best)
                best = g_modes[i].fps;
    return best;
}

static int content_fps_detect(void)
{
    static char *buf;
    if (buf == NULL) {
        buf = malloc(1 << 20);
        if (buf == NULL)
            return -1;
    }
    if (run_cap((char *const[]){ "dumpsys", "SurfaceFlinger", NULL }, buf, 1 << 20) != 0)
        return -1;
    int best = 0;
    const char *tag = "requestedFrameRate: {";
    const char *q = buf;
    while ((q = strstr(q, tag)) != NULL) {
        q += strlen(tag);
        double v = atof(q);
        if (v > 0.5) {
            int fps = (int)(v + 0.5);
            if (fps < 300 && fps > best)
                best = fps;
        }
    }

    struct auto_snap cur;
    memset(&cur, 0, sizeof cur);
    cur.ms = now_ms();
    char layer[160] = "";
    int lid = 0;
    for (char *line = buf; line != NULL && *line != '\0';) {
        char *nl = strchr(line, '\n');
        size_t len = nl ? (size_t)(nl - line) : strlen(line);
        if (len > 0 && len < 190) {
            char tmp[200];
            memcpy(tmp, line, len);
            tmp[len] = '\0';
            char *lp = strstr(tmp, "Layer [");
            if (lp != NULL) {
                lid = atoi(lp + 7);
                char *nm = strstr(tmp, "] ");
                if (nm != NULL)
                    snprintf(layer, sizeof layer, "%s", nm + 2);
            } else if (strstr(layer, "SurfaceView") != NULL &&
                       strstr(layer, g_fg_pkg) != NULL &&
                       cur.n < AUTO_MAX_LAYERS) {
                char *fp = strstr(tmp, "frame=");
                if (fp != NULL) {
                    cur.id[cur.n] = lid;
                    cur.frame[cur.n] = atoll(fp + 6);
                    cur.n++;
                }
            }
        }
        line = nl ? nl + 1 : NULL;
    }

    /* 用两次采样间隔的窗口算各层帧率（0.5 秒采样时约 1 秒），优先低帧层 */
    int measured = 0;
    int window_valid = 0;
    if (g_auto_hist_len > 0 && cur.n > 0) {
        struct auto_snap *old = (g_auto_hist_len >= 2) ? &g_auto_hist[1] : &g_auto_hist[0];
        long long dt = cur.ms - old->ms;
        if (dt >= 800) {
            window_valid = 1;
            int low_fps = -1;
            int high_fps = -1;
            int matched_layers = 0;
            for (int i = 0; i < cur.n; i++)
                for (int j = 0; j < old->n; j++)
                    if (cur.id[i] == old->id[j]) {
                        matched_layers = 1;
                        long long df = cur.frame[i] - old->frame[j];
                        if (df > 0) {
                            int r = (int)((double)df * 1000.0 / (double)dt + 0.5);
                            if (r <= 60) {
                                if (r > low_fps)
                                    low_fps = r;   /* 有低帧层时优先用它（主内容） */
                            } else if (high_fps < 0 || r < high_fps) {
                                high_fps = r;      /* 没有低帧层时才用高帧层，取最低的那个 */
                            }
                        }
                        break;
                    }
            if (matched_layers == 0)
                measured = -1;                     /* 切换视频/图层重建：本次不算样本 */
            else if (low_fps >= 0)
                measured = snap_content_fps(low_fps);
            else if (high_fps >= 0)
                measured = snap_content_fps(high_fps);   /* 高帧内容同样参与统计 */
            else
                measured = 0;                      /* 画面静止/暂停 → 0fps */
        }
    }

    g_auto_hist[1] = g_auto_hist[0];
    g_auto_hist[0] = cur;
    if (g_auto_hist_len < 2)
        g_auto_hist_len++;

    if (measured > 0)
        return measured;
    if (window_valid) {
        if (measured < 0)
            return -1;   /* 图层集合变化：本次不算样本 */
        return 0;        /* 窗口有效但没有任何新帧：内容静止/暂停 → 0fps */
    }
    if (cur.n == 0)
        return best > 0 ? best : 0;   /* 没有可跟踪的 SurfaceView 层时才用 requestedFrameRate 兜底 */
    return -1;       /* 有层但窗口还不够：本次不算样本 */
}

#define AUTO_AVG_N 8
static int g_auto_avg[AUTO_AVG_N];
static int g_auto_avg_n;
static int g_auto_avg_pos;
static long long g_auto_sample_at;   /* 下一次采帧时间（0.5 秒间隔） */

static void auto_avg_reset(void)
{
    g_auto_avg_n = 0;
    g_auto_avg_pos = 0;
    g_auto_sample_at = 0;
}

static void auto_avg_push(int f)
{
    if (f < 0)
        return;
    g_auto_avg[g_auto_avg_pos] = f;
    g_auto_avg_pos = (g_auto_avg_pos + 1) % AUTO_AVG_N;
    if (g_auto_avg_n < AUTO_AVG_N)
        g_auto_avg_n++;
}

/* 众数：取出现次数最多的内容帧率；并列时取较大的那个 */
static int auto_avg_value(void)
{
    if (g_auto_avg_n <= 0)
        return -1;
    int take = g_auto_avg_n < 4 ? g_auto_avg_n : 4;   /* 最近 4 个样本的众数 */
    int best_v = -1, best_c = 0;
    for (int i = 0; i < take; i++) {
        int idx = (g_auto_avg_pos - 1 - i + AUTO_AVG_N) % AUTO_AVG_N;
        int v = snap_content_fps(g_auto_avg[idx]);
        if (v < 0)     /* 0fps（静止/暂停）也算有效值：映射到 60Hz */
            continue;
        int c = 0;
        for (int j = 0; j < take; j++) {
            int idx2 = (g_auto_avg_pos - 1 - j + AUTO_AVG_N) % AUTO_AVG_N;
            if (snap_content_fps(g_auto_avg[idx2]) == v)
                c++;
        }
        if (c > best_c || (c == best_c && v > best_v)) {
            best_c = c;
            best_v = v;
        }
    }
    return best_v;
}

static int apply_auto_tier(int force)
{
    int avg = auto_avg_value();
    if (avg < 0 || g_auto_avg_n < 2)
        return 0;   /* 至少 2 个有效样本才改档；不足时保持现状 */
    int hz = adaptive_refresh(snap_content_fps(avg));
    if (hz <= 0)
        return -1;
    if (hz == g_cur_fps)
        return 0;
    log_msg("auto tier: mode %dfps -> %dHz", avg, hz);   /* 缓存值：稳定低帧对应的刷新率 */
    return apply_fps(hz, force);
}

static int tier_apply(int idx, int force)
{
    if (idx < 0 || idx >= g_ntiers)
        return -1;
    if (g_tiers[idx] == TIER_AUTO)
        return apply_auto_tier(force);
    return apply_fps(g_tiers[idx], force);
}

static int top_numeric_tier(void)
{
    for (int i = 0; i < g_ntiers; i++)
        if (g_tiers[i] != TIER_AUTO)
            return g_tiers[i];
    int mx = 0;
    for (int i = 0; i < g_nmodes; i++)
        if (g_modes[i].fps > mx)
            mx = g_modes[i].fps;
    return mx;
}

static void fmt_fps_mode(int app_fps, const int *tiers, int n, char *out, size_t sz)
{
    if (app_fps == 0) { snprintf(out, sz, "global"); return; }
    if (app_fps == -1) { snprintf(out, sz, "top"); return; }
    if (app_fps == -2) { snprintf(out, sz, "global"); return; }
    if (app_fps == -3) {
        if (tiers != NULL)
            tier_fmt(out, sz, tiers, n);
        if (out[0] == '\0') snprintf(out, sz, "global");
        return;
    }
    snprintf(out, sz, "%d", app_fps);
}

/* 游戏档位：top / 数值 / off / 动态 "185 -> 60"（不带 game 字样） */
static void fmt_game_mode(char *out, size_t sz)
{
    if (game_smart_mode()) {
        tier_fmt(out, sz, g_tiers, g_ntiers);
        if (out[0] == '\0') snprintf(out, sz, "top");
    } else if (strcmp(cfg_game_fps, "top") == 0) {
        snprintf(out, sz, "top");
    } else {
        snprintf(out, sz, "%s", cfg_game_fps);
    }
}

static void fg_set_game(int game, int app_fps, const int *tiers, int ntiers)
{
    static char last_pkg[128];
    int n = ntiers < 0 ? 0 : (ntiers > APP_TIERS_MAX ? APP_TIERS_MAX : ntiers);
    int changed = (game != g_game_front) || (app_fps != g_app_fps) || (n != g_fg_ntiers);
    if (!changed) {
        for (int i = 0; i < n; i++) {
            if (tiers[i] != g_fg_tiers[i]) {
                changed = 1;
                break;
            }
        }
    }
    if (strcmp(last_pkg, g_fg_pkg) != 0) {
        snprintf(last_pkg, sizeof last_pkg, "%s", g_fg_pkg);
        g_app_state = -1;
        g_app_next_down = 0;
        changed = 1;
    }
    g_fg_pending = 1;
    g_game_front = game;
    g_app_fps = app_fps;
    g_fg_ntiers = n;
    for (int i = 0; i < n; i++)
        g_fg_tiers[i] = tiers[i];
    if (changed) {
        {
            if (app_fps != 0) {
                /* 只有「单个应用/游戏」单独指定了刷新率才打 fps_mode */
                char fm[96];
                fmt_fps_mode(app_fps, g_fg_tiers, g_fg_ntiers, fm, sizeof fm);
                log_msg("fg: %s app_type=%s fps_mode=%s", g_fg_pkg, game ? "game" : "normal", fm);
            } else {
                log_msg("fg: %s app_type=%s", g_fg_pkg, game ? "game" : "normal");
            }
        }
    }
    if (changed && g_app_fps == 0) {
        /* 全局模式：刷新率由主循环处理，这里只同步采样率 */
        int rfps = g_cur_fps > 0 ? g_cur_fps : 0;
        set_sampling(rfps, is_game_any(g_fg_pkg) ? 1 : 0);
    }
    if (changed && g_wake_wr >= 0) {
        char c = 1;
        if (write(g_wake_wr, &c, 1) < 0) {
            /* 非阻塞管道，满则忽略 */
        }
    }
}

/* 从 logcat 事件块解析前台包名（wm_set_resumed_activity: [0,pkg/.Act,...]） */
static int pkg_from_events(const char *buf, char *out, size_t sz)
{
    const char *tag = "wm_set_resumed_activity:";
    const char *p = buf;
    int got = 0;
    out[0] = '\0';
    while ((p = strstr(p, tag)) != NULL) {
        p += strlen(tag);
        const char *lb = strchr(p, '[');
        if (lb == NULL)
            break;
        const char *c = lb + 1;
        while (*c == ' ')
            c++;
        const char *comma = strchr(c, ',');      /* 跳过事件里的第一个序号字段 */
        if (comma != NULL) {
            c = comma + 1;
            while (*c == ' ')
                c++;
        }
        char tmp[128];
        size_t i = 0;
        while (*c && *c != ',' && *c != '/' && *c != '\n' && *c != ']' && i < sizeof tmp - 1)
            tmp[i++] = *c++;
        tmp[i] = '\0';
        p = c;
        if (i > 0 && strchr(tmp, '.') != NULL) {
            snprintf(out, sz, "%s", tmp);
            got = 1;
        }
    }
    return got;
}

/* 用已知包名落地前台状态（游戏判定 + 应用配置） */
static void fg_apply_pkg(const char *pkg)
{
    int game = 0;
    if (pkg[0] == '\0') {
        game = 0;
    } else if (is_game_any(pkg)) {
        game = 1;
    } else {
        game = 0;
    }
    snprintf(g_fg_pkg, sizeof g_fg_pkg, "%s", pkg);
    {
        int fg_tiers[APP_TIERS_MAX];
        int fg_ntiers = ext_tiers_for(pkg, fg_tiers, APP_TIERS_MAX);
        ext_cfg_for(pkg, g_fg_delays, &g_fg_ndelays, g_fg_rate, sizeof g_fg_rate);
        fg_set_game(game, ext_fps_for(pkg), fg_tiers, fg_ntiers);
    }
}

/* 解析一段 dumpsys window 输出中的焦点包名 */
static int focus_pkg_from_section(const char *sec, size_t len, char *out, size_t outsz)
{
    char line[512];
    char fw[256] = "";
    const char *p = sec;
    const char *end = sec + len;
    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        size_t l = nl ? (size_t)(nl - p) : (size_t)(end - p);
        if (l >= sizeof line)
            l = sizeof line - 1;
        memcpy(line, p, l);
        line[l] = '\0';
        if (strstr(line, "mCurrentFocus=") != NULL) {
            char tmp[256];
            tmp[0] = '\0';
            if (extract_pkg(line, tmp) == 0 &&
                strcmp(tmp, "null") != 0 &&
                strncmp(tmp, "Window", 6) != 0 &&
                strchr(tmp, '.') != NULL) {
                snprintf(out, outsz, "%s", tmp);
                return 0;
            }
        } else if (fw[0] == '\0' && strstr(line, "mCurrentFocusedWindow") != NULL) {
            char *eq = strchr(line, '=');
            if (eq != NULL) {
                char *q = eq + 1;
                while (*q == ' ')
                    q++;
                size_t i = 0;
                while (*q && *q != '\n' && *q != '\r' && *q != ' ' && *q != '/' &&
                       i < sizeof fw - 1)
                    fw[i++] = *q++;
                fw[i] = '\0';
                if (strchr(fw, '.') == NULL)
                    fw[0] = '\0';
            }
        }
        if (nl == NULL)
            break;
        p = nl + 1;
    }
    if (fw[0] != '\0') {
        snprintf(out, outsz, "%s", fw);
        return 0;
    }
    out[0] = '\0';
    return -1;
}

/* 只读取主显示(display 0)的焦点，避免虚拟显示上的 mCurrentFocus=null 覆盖前台 */
static int focus_pkg_for_display0(char *win, char *out, size_t outsz)
{
    static const char marker[] = "Display: mDisplayId=0";
    char *p = strstr(win, marker);
    while (p != NULL && isdigit((unsigned char)p[sizeof(marker) - 1]))
        p = strstr(p + 1, marker);
    if (p != NULL) {
        char *next = strstr(p + sizeof(marker) - 1, "Display: mDisplayId=");
        size_t len = next ? (size_t)(next - p) : strlen(p);
        return focus_pkg_from_section(p, len, out, outsz);
    }
    return focus_pkg_from_section(win, strlen(win), out, outsz);
}

/* 兜底：抓一次 dumpsys window/activity 判断前台 */
static void fg_poll_once(void)
{
    static char win[131072];
    static char pkg[512];

    load_ext_games();

    memset(win, 0, sizeof win);
    run_dumpsys("window", NULL, win, sizeof win);

    if (focus_pkg_for_display0(win, pkg, sizeof pkg) != 0)
        return;     /* 焦点未知或系统表面：保持当前前台，避免误切回全局模式 */
    if (strchr(pkg, '.') == NULL)
        return;

    fg_apply_pkg(pkg);
}

/* 没有 logcat 时的兜底：2 秒轮询 */
static void fg_poll_loop(void)
{
    for (;;) {
        if (g_stop)
            return;
        fg_poll_once();
        for (int i = 0; i < 20; i++) {
            if (g_stop)
                return;
            poll(NULL, 0, 100);
        }
    }
}

/* 取 logcat events 块里最后一次 screen_toggled 状态 */
static int screen_state_from_events(const char *buf, int *state)
{
    const char *tag = "screen_toggled:";
    const char *p = buf;
    int last = -1;
    while ((p = strstr(p, tag)) != NULL) {
        p += strlen(tag);
        while (*p == ' ' || *p == '\t')
            p++;
        if (*p == '1')
            last = 1;
        else if (*p == '0')
            last = 0;
    }
    if (last < 0)
        return 0;
    *state = last;
    return 1;
}

/* 初始屏幕状态；查询失败时按亮屏处理 */
static int query_screen_on(void)
{
    static char out[65536];
    if (run_cap((char *const[]){ "dumpsys", "power", NULL },
                out, sizeof out) != 0)
        return 1;
    const char *p = strstr(out, "mWakefulness=");
    if (p == NULL)
        return 1;
    p += strlen("mWakefulness=");
    return strncmp(p, "Awake", 5) == 0;
}

/* KernelSU 的元模块统一通过 /data/adb/metamodule 判断 */
static int meta_module_present(void)
{
    return access("/data/adb/metamodule", F_OK) == 0;
}

/* 把 screen_toggled 事件落到屏幕状态；亮屏标记需要重放采样率 */
static void apply_screen_events(const char *buf)
{
    int st = -1;
    if (!screen_state_from_events(buf, &st))
        return;
    g_screen_on = st;
    g_screen_reapply = st ? 1 : 0;
    if (g_wake_wr >= 0) {
        char c = 1;
        if (write(g_wake_wr, &c, 1) < 0) {
        }
    }
}

/* 事件块里是否包含前台/窗口事件，避免 screen_toggled 触发 dumpsys 兜底 */
static int fg_events_present(const char *buf)
{
    return strstr(buf, "wm_set_resumed_activity:") != NULL ||
           strstr(buf, "wm_on_resume_called") != NULL ||
           strstr(buf, "wm_on_top_resumed_gained_called") != NULL;
}

/* 监听动画相关日志（转场/通知栏/应用启停），用于动画加速 */
static void anim_logcat_loop(void)
{
    static const char *markers[] = {
        "Transition anim start",
        "Set transition ",
        "startAnimation",
        "NotificationShade",
        "ShadeTransition",
        "miui.app.Transition",
    };
    for (;;) {
        if (g_stop)
            return;
        int sfpid = 0;
        {
            char pb[64];
            pb[0] = '\0';
            if (run_cap((char *const[]){ "pidof", "surfaceflinger", NULL },
                        pb, sizeof pb) == 0)
                sfpid = atoi(pb);
        }
        int fds[2];
        if (pipe2(fds, O_CLOEXEC) < 0) {
            poll(NULL, 0, 500);
            continue;
        }
        pid_t pid = fork();
        if (pid == 0) {
            close(fds[0]);
            dup2(fds[1], STDOUT_FILENO);
            close(fds[1]);
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            /* 只订阅 SurfaceFlinger 的日志并在 logd 侧按 pid 过滤：
             * 转场动画开始由 SF 打点，覆盖面够且开销远低于整 buffer 过滤 */
            if (sfpid > 0) {
                char pbuf[16];
                snprintf(pbuf, sizeof pbuf, "%d", sfpid);
                execl("/system/bin/logcat", "logcat", "-b", "main", "-s",
                      "SurfaceFlinger", "-v", "epoch", "--pid", pbuf, (char *)NULL);
            } else {
                execl("/system/bin/logcat", "logcat", "-b", "main", "-s",
                      "SurfaceFlinger", "-v", "epoch", (char *)NULL);
            }
            _exit(127);
        }
        if (pid < 0) {
            close(fds[0]);
            close(fds[1]);
            poll(NULL, 0, 500);
            continue;
        }
        close(fds[1]);
        int fd = fds[0];
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);
        for (;;) {
            if (g_stop)
                break;
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int r = poll(&pfd, 1, 500);
            if (r < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            char buf[2048];
            ssize_t n = read(fd, buf, sizeof buf - 1);
            if (n <= 0) {
                if (n < 0 && (errno == EAGAIN || errno == EINTR))
                    continue;
                break;
            }
            buf[n] = '\0';
            int hit = 0;
            for (size_t i = 0; i < sizeof markers / sizeof markers[0]; i++)
                if (strstr(buf, markers[i]) != NULL) {
                    hit = 1;
                    break;
                }
            if (hit) {
                g_anim_last = now_ms();
                if (g_wake_wr >= 0) {
                    char c = 1;
                    if (write(g_wake_wr, &c, 1) < 0) {
                    }
                }
            }
        }
        if (pid > 0)
            kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
        poll(NULL, 0, 500);
    }
}

/* 事件驱动：常驻一个 logcat -b events，同时处理窗口 resume 与 screen_toggled；
 * 只有拿不到包名的 resume 事件才抓一次 dumpsys；logcat 退出自动重启并立刻判定一次 */
static void fg_logcat_loop(void)
{
    for (;;) {
        if (g_stop)
            return;
        int fds[2];
        if (pipe2(fds, O_CLOEXEC) < 0) {
            poll(NULL, 0, 500);
            continue;
        }
        pid_t pid = fork();
        if (pid == 0) {
            close(fds[0]);
            dup2(fds[1], STDOUT_FILENO);
            close(fds[1]);
            /* 父进程死掉（含 -9）时一并结束，避免孤儿 logcat 越积越多 */
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            execl("/system/bin/logcat", "logcat", "-b", "events", "-s",
                  "wm_on_top_resumed_gained_called", "wm_set_resumed_activity",
                  "wm_on_resume_called", "screen_toggled",
                  "-v", "epoch", (char *)NULL);
            _exit(127);
        }
        if (pid < 0) {
            close(fds[0]);
            close(fds[1]);
            poll(NULL, 0, 500);
            continue;
        }
        close(fds[1]);
        int fd = fds[0];
        g_logcat_pid = pid;
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL, 0) | O_NONBLOCK);

        fg_poll_once();

        for (;;) {
            if (g_stop)
                break;
            struct pollfd pfd;
            pfd.fd = fd;
            pfd.events = POLLIN;
            pfd.revents = 0;
            int r = poll(&pfd, 1, -1);
            if (r < 0) {
                if (errno == EINTR)
                    continue;
                break;
            }
            char buf[4096];
            ssize_t n = read(fd, buf, sizeof buf - 1);
            if (n <= 0)
                break;            /* logcat 退出，重启 */
            buf[n] = '\0';
            /* 前台 resume 与 screen_toggled 共用一个 events logcat */
            char epkg[128];
            int have_pkg = 0;
            int fg_event = 0;
            for (;;) {
                apply_screen_events(buf);
                if (fg_events_present(buf))
                    fg_event = 1;
                if (pkg_from_events(buf, epkg, sizeof epkg))
                    have_pkg = 1;
                ssize_t m = read(fd, buf, sizeof buf - 1);
                if (m <= 0)
                    break;
                buf[m] = '\0';
            }
            if (have_pkg) {
                fg_apply_pkg(epkg);      /* 事件里就有包名：不用再跑 dumpsys */
            } else if (fg_event) {
                poll(NULL, 0, 400);      /* 拿不到包名：等动画稳定后用 dumpsys 兜底 */
                fg_poll_once();
            }
        }
        close(fd);
        if (g_stop && pid > 0)
            kill(pid, SIGTERM);
        int st;
        if (pid > 0)
            waitpid(pid, &st, 0);
        if (g_stop)
            return;
        poll(NULL, 0, 1000);
    }
}

static void *anim_thread(void *arg)
{
    (void)arg;
    anim_logcat_loop();
    return NULL;
}

static void *fg_thread(void *arg)
{
    (void)arg;
    if (g_stop)
        return NULL;
    if (access("/system/bin/logcat", X_OK) == 0)
        fg_logcat_loop();
    else
        fg_poll_loop();
    return NULL;
}

/* ===================== 收尾 ===================== */

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static void restore_saved_settings(void)
{
    if (!g_changed_settings || g_dryrun)
        return;
    /* user/peak/min 不再由 daemon 改写，退出时也不恢复，避免覆盖用户手动修改 */
    if (g_orig_smart[0])
        settings_put("system", "is_smart_fps", g_orig_smart);
    else
        settings_delete("system", "is_smart_fps");
    g_changed_settings = 0;
    log_msg("restored settings");
}

static void restore_all(void)
{
    restore_saved_settings();
    restore_rate_settings();
    if (g_changed_pref && !g_dryrun) {
        char id[16];
        snprintf(id, sizeof id, "%d", g_display_id);
        run_quiet((char *const[]){ "cmd", "display", "reset-user-preferred-display-mode", id, NULL });
    }
    if (!g_dryrun) {
        if (g_orig_sf >= 0) {
            log_msg("restore refresh to sfModeId %d", g_orig_sf);
            set_1035(g_orig_sf);
        }
    }
}

static int get_user(void)
{
    char out[64];
    if (run_cap((char *const[]){ "am", "get-current-user", NULL }, out, sizeof out) == 0) {
        int u = atoi(trim(out));
        if (u >= 0)
            return u;
    }
    return 0;
}

static void setup_signals(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
}

static void probe(void)
{
    printf("user=%d display_id=%d support_cap=%d\n",
           g_user, g_display_id, g_support_cap);
    printf("modes: %d\n", g_nmodes);
    for (int i = 0; i < g_nmodes; i++)
        printf("  sf=%-2d fw=%-2d fps=%-3d %dx%d\n",
               g_modes[i].sf, g_modes[i].fw, g_modes[i].fps,
               g_modes[i].w, g_modes[i].h);
    printf("tiers: top=%d mid=%d low=%d\n", g_top, g_mid, g_low);
    {
        char tstr[128];
        tier_fmt(tstr, sizeof tstr, g_tiers, g_ntiers);
        printf("dyn tiers: %s\n", tstr);
    }
    for (int i = 0; i < g_ntiers - 1; i++) {
        int pair[2] = { g_tiers[i], g_tiers[i + 1] };
        char tpair[32];
        tier_fmt(tpair, sizeof tpair, pair, 2);
        printf("  delay[%s] = %d ms\n", tpair, g_delays[i]);
    }

    int af = 0, asf = -1;
    read_active(&af, &asf);
    printf("active: fps=%d sf=%d\n", af, asf);

    char v[64];
    if (settings_get_any("is_smart_fps", v, sizeof v))
        printf("is_smart_fps=%s\n", v);
    else
        printf("is_smart_fps=<unset>\n");
    if (settings_get("secure", "user_refresh_rate", v, sizeof v) ||
        settings_get("system", "user_refresh_rate", v, sizeof v))
        printf("user_refresh_rate=%s\n", v);
    else
        printf("user_refresh_rate=<unset>\n");

    printf("touch=%s fd=%d\n", g_touch_path[0] ? g_touch_path : "<none>", g_touch_fd);
    const char *node = samp_node_of(0);
    printf("thp_report_rate(daily)=%s (enable=%d) node=%s\n",
           cfg_sampling, samp_enable, node ? node : "<none>");
    if (samp_count > 0) {
        printf("  daily mapping:");
        for (int i = 0; i < samp_count; i++) printf(" %d->%d", samp_fps[i], samp_rate[i]);
        printf("\n");
    } else if (samp_all > 0) {
        printf("  daily mapping: all -> %d\n", samp_all);
    } else if (samp_auto) {
        printf("  daily mapping: auto (>=%d -> %d, else %d)\n", samp_thresh, samp_high, samp_low);
    }
    printf("thp_report_rate(game)=%s (enable=%d)\n", cfg_sampling_game, gsamp_enable);
    if (gsamp_count > 0) {
        printf("  game mapping:");
        for (int i = 0; i < gsamp_count; i++) printf(" %d->%d", gsamp_fps[i], gsamp_rate[i]);
        printf("\n");
    } else if (gsamp_all > 0) {
        printf("  game mapping: all -> %d\n", gsamp_all);
    } else if (gsamp_auto) {
        printf("  game mapping: auto (>=%d -> %d, else %d)\n", samp_thresh, samp_high, samp_low);
    }
    printf("app_list=/data/adb/RRS/AppList\n");
    printf("gamebooster(%d):", g_gb_n);
    for (int i = 0; i < g_gb_n; i++) printf(" %s", g_gb[i]);
    printf("\n");
    printf("no_meta_overlay=%d\n", g_no_meta_overlay);
    printf("caps: family=%s sf=%d dm=%d native_max=%d panel_max=%d\n",
           g_family, g_caps_sf, g_caps_dm, g_caps_native_max, g_caps_panel_max);
    printf("cap_vendor_keys=%s\n", g_caps_vendor_keys);
    printf("cap_touch: node=%s writable=%d input=%s\n",
           g_caps_touch_node, g_caps_touch_writable, g_caps_touch_input);
    printf("dryrun=%d log=%d\n", g_dryrun, cfg_log);
}

int main(int argc, char **argv)
{
    int do_probe = 0, do_caps = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--probe") == 0) {
            do_probe = 1;
            g_probe_mode = 1;
        }
        else if (strcmp(argv[i], "--check-caps") == 0 ||
                 strcmp(argv[i], "--selfcheck") == 0) {
            do_caps = 1;
            g_probe_mode = 1;
        }
        else if (strcmp(argv[i], "--dry-run") == 0)
            g_dryrun = 1;
        else if (strcmp(argv[i], "--ignore-touch") == 0)
            g_ignore_touch = 1;
    }

    mkdir("/data/adb/RRS", 0755);
    if (!do_probe && !do_caps && !g_dryrun) {
        /* 接管：结束旧实例，让新进程生效（更新/重启都是“新的顶掉旧的”） */
        char pids[512] = { 0 };
        if (run_cap((char *const[]){ "pidof", "RRS_Daemon", NULL }, pids, sizeof pids) == 0) {
            int self = getpid();
            int killed = 0;
            char *save = NULL;
            for (char *tok = strtok_r(pids, " \n", &save); tok != NULL;
                 tok = strtok_r(NULL, " \n", &save)) {
                int pid = atoi(tok);
                if (pid > 0 && pid != self) {
                    kill(pid, SIGTERM);
                    killed++;
                }
            }
            if (killed > 0) {
                sleep(1);
                memset(pids, 0, sizeof pids);
                if (run_cap((char *const[]){ "pidof", "RRS_Daemon", NULL }, pids, sizeof pids) == 0) {
                    for (char *tok = strtok_r(pids, " \n", &save); tok != NULL;
                         tok = strtok_r(NULL, " \n", &save)) {
                        int pid = atoi(tok);
                        if (pid > 0 && pid != self)
                            kill(pid, SIGKILL);
                    }
                }
            }
        }
        unlink("/data/adb/RRS/daemon.lock");
    }

    rotate_log();
    pthread_mutex_init(&g_log_lock, NULL);
    pthread_mutex_init(&g_ext_lock, NULL);

    load_config();
    /* 旧文件名迁移：GameList -> AppList（保留旧文件，不删） */
    if (access("/data/adb/RRS/AppList", F_OK) != 0 &&
        access("/data/adb/RRS/GameList", F_OK) == 0) {
        FILE *src = fopen("/data/adb/RRS/GameList", "r");
        FILE *dst = fopen("/data/adb/RRS/AppList", "w");
        if (src != NULL && dst != NULL) {
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof buf, src)) > 0)
                fwrite(buf, 1, n, dst);
        }
        if (src != NULL) fclose(src);
        if (dst != NULL) fclose(dst);
        chmod("/data/adb/RRS/AppList", 0644);
    }
    unlink("/data/adb/RRS/AutoGames");   /* 旧的独立自动列表，已并入 AppList 的 #auto 段 */
    parse_sampling_config();
    detect_family();
    g_user = get_user();
    g_support_cap = load_support_cap();

    /* 开机早期 display 服务可能还没就绪：重试最多 60 秒再放弃 */
    int lmr = load_modes();
    for (int i = 0; lmr != 0 && i < 60 && !g_stop; i++) {
        sleep(1);
        lmr = load_modes();
    }
    if (lmr != 0) {
        log_msg("no display modes found; abort");
        return 2;
    }

    int af = 0;
    read_active(&af, &g_orig_sf);

    if (do_caps) {
        caps_detect();
        caps_print();
        if (g_touch_fd >= 0)
            close(g_touch_fd);
        return 0;
    }

    /* 安装时已自检过一次；这里只读缓存。缺失时才补一次，避免每次开机重复探测。 */
    if (caps_load() != 0 && !do_probe)
        caps_detect();
    compute_tiers();   /* caps 可能改变无 SF 时的默认上限 */
    log_msg("caps: family=%s sf=%d dm=%d native=%d panel=%d keys=%s",
            g_family, g_caps_sf, g_caps_dm, g_caps_native_max,
            g_caps_panel_max, g_caps_vendor_keys);
    build_smart_tiers();
    load_gb_games();
    gen_gamelist();
    dedupe_applist();

    g_no_meta_overlay = access("/data/adb/ksu", F_OK) == 0 &&
                        !meta_module_present();

    if (!g_ignore_touch)
        open_touch();

    if (do_probe) {
        probe();
        if (g_touch_fd >= 0)
            close(g_touch_fd);
        return 0;
    }

    log_msg("start: user=%d top=%d mid=%d low=%d support_cap=%d touch=%s",
            g_user, g_top, g_mid, g_low, g_support_cap,
            g_touch_path[0] ? g_touch_path : "none");

    /* 只监听模块目录与 Game Turbo 数据库；不再监听 settings（亮度/音量等无关事件太多） */
    g_inotify_fd = inotify_init1(IN_NONBLOCK);
    if (g_inotify_fd >= 0) {
        inotify_add_watch(g_inotify_fd, "/data/adb/RRS",
                          IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
        inotify_add_watch(g_inotify_fd, "/data/data/com.miui.securitycenter/databases",
                          IN_CLOSE_WRITE | IN_MOVED_TO);
        inotify_add_watch(g_inotify_fd, "/data/data/com.miui.securityadd/databases",
                          IN_CLOSE_WRITE | IN_MOVED_TO);
    }

    g_screen_on = query_screen_on();
    if (g_no_meta_overlay)
        log_msg("no metamodule: screen-on sampling restore enabled");
    if (cfg_bright_low > 0)
        setup_bright_watch();

    setup_signals();

    int wake_pipe[2] = { -1, -1 };
    if (pipe(wake_pipe) == 0) {
        fcntl(wake_pipe[0], F_SETFL, fcntl(wake_pipe[0], F_GETFL, 0) | O_NONBLOCK);
        fcntl(wake_pipe[1], F_SETFL, fcntl(wake_pipe[1], F_GETFL, 0) | O_NONBLOCK);
        g_wake_wr = wake_pipe[1];
    }

    pthread_t th;
    pthread_create(&th, NULL, fg_thread, NULL);

    {
        pthread_t ath;
        pthread_create(&ath, NULL, anim_thread, NULL);
        pthread_detach(ath);
    }

    int smart = -1, state = -1, dirty = 1, hold = 0;
    long long cfg_due = 0;   /* config 重载防抖截止时间 */
    int cur_forced = 0;      /* 当前前台应用的单独刷新率（0=无） */
    time_t last_game = 0;
    long long next_down = 0;
    if (cfg_bright_low > 0 && g_screen_on)
        g_low_due = now_ms();

    while (!g_stop) {
        time_t now = time(NULL);
        int screen_reapply = 0;
        if (!g_screen_on)
            g_low_due = 0;
        if (g_screen_reapply) {
            g_screen_reapply = 0;
            screen_reapply = 1;
            g_last_samp_rate[0] = g_last_samp_rate[1] = -1;
            if (cfg_bright_low > 0) {
                if (g_bright_ifd < 0)
                    setup_bright_watch();
                g_low_due = now_ms();
            }
        }

        int forced = g_app_fps;
        if (forced != cur_forced) {
            cur_forced = forced;
            if (forced != 0) {
                /* 该应用单独指定刷新率：停掉游戏/智能逻辑，直接锁 */
                g_game_active = 0;
                dirty = 0;
                hold = 0;
                state = -1;
                next_down = 0;
                if (forced == -3) {

                    g_app_state = -1;
                    g_app_next_down = 0;
                } else {
                    int hz = (forced == -1) ? g_top : forced;
                    if (hz > 0)
                        apply_fps(hz, 1);   /* 前台切换立即应用，动画平滑交给动画加速 */
                }
            } else {
                smart = -1;
                dirty = 1;
                g_app_state = -1;
                g_app_next_down = 0;
                log_msg("app override end");
            }
        }

        /* 应用级智能档位：进入即最高档，之后按 smart_delays 逐级下探 */
        if (cur_forced == -3 && g_fg_ntiers > 0) {
            if (g_app_state < 0 || g_app_state >= g_fg_ntiers) {
                apply_fps(g_fg_tiers[0], 1);
                g_app_state = 0;
                g_app_next_down = now_ms() + app_delay(0);
            } else if (g_app_state < g_fg_ntiers - 1 && g_app_next_down > 0 &&
                       now_ms() >= g_app_next_down) {
                int next = g_app_state + 1;
                if (g_fg_tiers[next] == TIER_AUTO && g_auto_avg_n < 2) {
                    /* 样本不足：停在当前档，等正常采样凑够 2 个再降 */
                    g_app_next_down = 0;
                } else {
                    g_app_state++;
                    if (g_fg_tiers[g_app_state] == TIER_AUTO) {
                        int f = content_fps_detect();
                        if (f >= 0)
                            auto_avg_push(f);
                        int avg = auto_avg_value();
                        if (avg >= 0 && g_auto_avg_n >= 2) {
                            int hz = adaptive_refresh(snap_content_fps(avg));
                            if (hz > 0) {
                                log_msg("app auto: mode %dfps -> %dHz", avg, hz);
                                apply_fps(hz, 0);
                            }
                        }
                    } else {
                        apply_fps(g_fg_tiers[g_app_state], 0);
                        if (g_fg_ntiers >= 2 &&
                            g_fg_tiers[g_fg_ntiers - 1] == TIER_AUTO &&
                            g_app_state == g_fg_ntiers - 2)
                            auto_avg_reset();   /* 落到应用的前一档，重新统计 */
                    }
                    g_app_next_down = (g_app_state < g_fg_ntiers - 1)
                                          ? now_ms() + app_delay(g_app_state)
                                          : 0;
                }
            }
        }

        if (cur_forced == 0 && g_game_front && !g_game_active) {
            if (last_game != 0 && now - last_game <= 9) {
                if (now - last_game >= 5) {
                    if (hold >= 1) {
                        g_game_active = 1;
                        g_cur_fps = -1;
                        dirty = 0;
                        hold = 0;
                        if (game_smart_mode()) {
                            { char gm[96]; fmt_game_mode(gm, sizeof gm); log_msg("game_fps_mode: %s", gm); }
                            apply_fps(g_tiers[0], 1);
                            state = 0;
                            next_down = now_ms() + g_delays[0];
                        } else {
                            next_down = 0;
                            { char gm[96]; fmt_game_mode(gm, sizeof gm); log_msg("game_fps_mode: %s", gm); }
                            apply_game_fps();
                        }
                    } else {
                        hold++;
                    }
                }
            } else {
                g_game_active = 1;
                g_cur_fps = -1;
                dirty = 0;
                hold = 0;
                if (game_smart_mode()) {
                    { char gm[96]; fmt_game_mode(gm, sizeof gm); log_msg("game_fps_mode: %s", gm); }
                    apply_fps(g_tiers[0], 1);
                    state = 0;
                    next_down = now_ms() + g_delays[0];
                } else {
                    next_down = 0;
                    { char gm[96]; fmt_game_mode(gm, sizeof gm); log_msg("game_fps_mode: %s", gm); }
                    apply_game_fps();
                }
            }
        } else if (!g_game_front && g_game_active) {
            g_game_active = 0;
            g_cur_fps = -1;
            dirty = 1;
            hold = 0;
            last_game = now;
            next_down = 0;
            log_msg("game mode off");
        } else if (!g_game_front) {
            hold = 0;
        }

        if (cur_forced == 0 && smart == 1 &&
            state >= 0 && state < g_ntiers - 1 && next_down > 0 && now_ms() >= next_down) {
            int next = state + 1;
            if (g_tiers[next] == TIER_AUTO && g_auto_avg_n < 2) {
                /* 样本不足：停在当前档，等正常采样凑够 2 个再降 */
                next_down = 0;
            } else {
                state++;
                if (g_tiers[state] == TIER_AUTO) {
                    /* 落地前补采一次，样本不足时 apply_auto_tier 会保持现状 */
                    int f = content_fps_detect();
                    if (f >= 0)
                        auto_avg_push(f);
                    apply_auto_tier(0);   /* 用前档统计好的低帧缓存值 */
                } else {
                    if (g_ntiers >= 2 && state == g_ntiers - 2 &&
                        g_tiers[g_ntiers - 1] == TIER_AUTO)
                        auto_avg_reset();  /* 刚落到前一档：重新统计 */
                    tier_apply(state, 0);
                }
                next_down = (state < g_ntiers - 1) ? now_ms() + g_delays[state] : 0;
            }
        }

        if (!g_game_active && cur_forced == 0 && dirty) {
            /* 进入 smart 模式时确认 smart=0，之后刷新率全走 1035。
             * 档位列表只有一个值时就等价于“固定”，多个值就是“动态”。 */
            if (smart != 1) {
                smart = 1;
                repin_settings_if_needed();
                {
                    char tstr[80];
                    tier_fmt(tstr, sizeof tstr, g_tiers, g_ntiers);
                    log_msg("global_fps_mode: %s", tstr);
                    state = 0;
                    next_down = now_ms() + g_delays[0];
                    if (g_ntiers == 1 && g_tiers[0] == TIER_AUTO) {
                        apply_fps(top_numeric_tier(), 1);   /* 固定自适应：先升到前档最高刷新率 */
                    } else {
                        tier_apply(0, 0);
                    }
                }
            }
            dirty = 0;
        }

        if (!g_ignore_touch && g_touch_fd < 0)
            open_touch();

        struct pollfd pfd[4];
        int nfds = 0;
        int wake_rd = wake_pipe[0];
        long long nowt = now_ms();
        if (g_touch_next > 0 && nowt >= g_touch_next)
            g_touch_next = 0;
        if (!g_ignore_touch && g_touch_fd >= 0 && g_touch_next == 0) {
            pfd[nfds].fd = g_touch_fd;
            pfd[nfds].events = POLLIN;
            pfd[nfds].revents = 0;
            nfds++;
        }
        if (g_inotify_fd >= 0) {
            pfd[nfds].fd = g_inotify_fd;
            pfd[nfds].events = POLLIN;
            pfd[nfds].revents = 0;
            nfds++;
        }
        if (g_bright_ifd >= 0) {
            pfd[nfds].fd = g_bright_ifd;
            pfd[nfds].events = POLLIN;
            pfd[nfds].revents = 0;
            nfds++;
        }
        if (wake_rd >= 0) {
            pfd[nfds].fd = wake_rd;
            pfd[nfds].events = POLLIN;
            pfd[nfds].revents = 0;
            nfds++;
        }

        /* 自适应统计：只在 AUTO 的前一档采样，0.5 秒一次，最近 4 个有效样本取众数 */
        {
            int pre_global = 0, pre_app = 0;
            if (smart == 1 && cur_forced == 0 &&
                g_ntiers >= 2 && g_tiers[g_ntiers - 1] == TIER_AUTO &&
                state == g_ntiers - 2)
                pre_global = 1;
            else if (cur_forced == -3 && g_fg_ntiers >= 2 &&
                     g_fg_tiers[g_fg_ntiers - 1] == TIER_AUTO &&
                     g_app_state == g_fg_ntiers - 2)
                pre_app = 1;
            if (pre_global || pre_app) {
                static char auto_last_pkg[128];
                if (strcmp(auto_last_pkg, g_fg_pkg) != 0) {
                    snprintf(auto_last_pkg, sizeof auto_last_pkg, "%s", g_fg_pkg);
                    auto_avg_reset();
                }
                if (g_auto_sample_at == 0)
                    g_auto_sample_at = now_ms() + 500;
                if (now_ms() >= g_auto_sample_at) {
                    g_auto_sample_at = now_ms() + 500;
                    int f = content_fps_detect();
                    if (f >= 0)
                        auto_avg_push(f);
                }
                /* 攒够 2 个有效样本后，唤醒等待中的降档 */
                if (g_auto_avg_n >= 2) {
                    if (pre_global && next_down == 0)
                        next_down = now_ms();
                    if (pre_app && g_app_next_down == 0)
                        g_app_next_down = now_ms();
                }
            } else {
                auto_avg_reset();
            }
        }

        int anim_fixed = 0, anim_dynamic = 0;
        if (cur_forced == -3) {
            anim_dynamic = 1;                 /* 应用多档 */
        } else if (cur_forced > 0 || cur_forced == -1) {
            anim_fixed = 1;                   /* 应用固定档 */
        } else if (cur_forced == 0) {
            if (g_ntiers <= 1)
                anim_fixed = 1;               /* 全局固定档 */
            else
                anim_dynamic = 1;             /* 全局多档 */
        } else {
            anim_dynamic = 1;                 /* 应用 off / 系统动态也参与 */
        }
        int anim_allowed = anim_fixed ||
            (anim_dynamic && (g_touch_last == 0 || now_ms() - g_touch_last > 1000));
        int anim_active = anim_allowed && g_anim_last > 0 &&
                          now_ms() - g_anim_last < 400;
        if (anim_active) {
            if (!g_anim_on) {
                g_anim_on = 1;
                g_anim_start = now_ms();
                g_anim_saved_dynamic = anim_dynamic;
                g_anim_saved_fps = cur_forced > 0
                                       ? cur_forced
                                       : (g_cur_fps > 0 ? g_cur_fps : 0);
                g_anim_saved_state = state;
                g_anim_saved_app_state = g_app_state;
                g_anim_saved_forced = cur_forced;
            }
            /* 动画加速目标：cap = 本机最高刷新率；ladder = 档位表最高档 */
            int boost_hz = (cur_forced == -3 && g_fg_ntiers > 0)
                               ? g_fg_tiers[0]
                               : top_numeric_tier();
            if (strcmp(cfg_anim_boost, "ladder") != 0) {
                int cap = effective_cap();
                if (cap > 0 && cap > boost_hz)
                    boost_hz = cap;
            }
            if (g_cur_fps != boost_hz) {
                log_msg("anim boost %dHz", boost_hz);
                apply_fps(boost_hz, 0);
            }
            state = 0;
            next_down = now_ms() + g_delays[0];
        } else if (g_anim_on) {
            int hz = g_anim_saved_fps;
            int saved_state = g_anim_saved_state;
            int saved_app = g_anim_saved_app_state;
            int saved_forced = g_anim_saved_forced;
            int touch_interrupted = g_anim_saved_dynamic &&
                                    g_touch_last >= g_anim_start;
            g_anim_on = 0;
            g_anim_saved_fps = 0;
            g_anim_saved_state = -1;
            g_anim_saved_app_state = -1;
            g_anim_saved_forced = 0;
            g_anim_saved_dynamic = 0;
            if (cur_forced == saved_forced && !touch_interrupted) {
                if (hz > 0) {
                    log_msg("anim end -> restore %dHz", hz);
                    apply_fps(hz, 0);
                }
                if (saved_forced == -3 && saved_app >= 0 && saved_app < g_fg_ntiers) {
                    g_app_state = saved_app;
                    g_app_next_down = (saved_app < g_fg_ntiers - 1)
                                          ? now_ms() + app_delay(saved_app)
                                          : 0;
                } else if (saved_forced == 0 && saved_state >= 0 && saved_state < g_ntiers) {
                    state = saved_state;
                    next_down = (state < g_ntiers - 1)
                                    ? now_ms() + g_delays[state]
                                    : 0;
                }
            }
        }

        g_fg_forced = cur_forced;

        /* 配置改动/热重载后立即重放当前档位 */
        if (g_low_reapply) {
            g_low_reapply = 0;
            state = 0;
            next_down = g_ntiers > 1 ? now_ms() + g_delays[0] : 0;
            int t = cur_forced > 0 ? cur_forced : (g_ntiers > 0 ? g_tiers[0] : 0);
            if (cur_forced == 0 && g_ntiers > 0 && t > g_tiers[0])
                t = g_tiers[0];
            if (t > 0)
                apply_fps(t, 0);
        }

        /* 关闭低亮度：立即恢复原档位 */
        if (cfg_bright_low <= 0 && g_low_active) {
            low_leave();
            g_low_reapply = 1;
            log_msg("low brightness off");
        } else if (g_low_active && cfg_bright_low > 0 && g_fg_forced == 0) {
            /* 上限改动：按新值重建低亮度档位（比较配置原值，避免和解析后的上限来回打架） */
            if (cfg_bright_low_cap != g_low_want_cfg) {
                low_enter(cfg_bright_low_cap);
                g_low_reapply = 1;
                log_msg("low cap changed: %dHz", g_low_cap);
            }
        }

        if (g_low_due > 0 && now_ms() >= g_low_due) {
            g_low_due = 0;
            if (cfg_bright_low > 0 && g_screen_on) {
                int raw = read_bright_raw();
                int bpct = raw >= 0 ? raw * 100 / 255 : -1;
                if (bpct >= 0 && bpct <= cfg_bright_low &&
                    !g_low_active && g_fg_forced == 0) {
                    low_enter(cfg_bright_low_cap);
                    {
                        char tstr[80];
                        tier_fmt(tstr, sizeof tstr, g_tiers, g_ntiers);
                        log_msg("low brightness %d%%: ladder %s", bpct, tstr);
                    }
                    int t = cur_forced > 0 ? cur_forced : g_tiers[0];
                    if (t > g_low_cap)
                        t = g_low_cap;
                    state = 0;
                    next_down = g_ntiers > 1 ? now_ms() + g_delays[0] : 0;
                    apply_fps(t, 0);
                } else if (bpct >= 0 && bpct > cfg_bright_low && g_low_active) {
                    low_leave();
                    {
                        char tstr[80];
                        tier_fmt(tstr, sizeof tstr, g_tiers, g_ntiers);
                        log_msg("brightness %d%%: ladder %s", bpct, tstr);
                    }
                    int t = cur_forced > 0 ? cur_forced : g_tiers[0];
                    state = 0;
                    next_down = g_ntiers > 1 ? now_ms() + g_delays[0] : 0;
                    apply_fps(t, 0);
                }
            }
        }

        /* 亮屏恢复：单应用采样率照旧；无元模块时 /odm 未挂载，全局采样率
         * 也要重发一次触控 cmd（K100 类设备的 touch_thp_ic_cmd 写入） */
        if (screen_reapply &&
            (g_no_meta_overlay ||
             (g_fg_rate[0] && strcmp(g_fg_rate, "off") != 0))) {
            int target = g_cur_fps > 0 ? g_cur_fps : (g_top > 0 ? g_top : 0);
            if (target > 0)
                set_sampling(target, is_game_any(g_fg_pkg) ? 1 : 0);
        }

        int timeout = -1;   /* 无计时任务时阻塞等事件，不做兜底轮询 */
        /* 全局档位降档计时 */
        if (smart == 1 && state < g_ntiers - 1 && next_down > 0) {
            int rem = (int)(next_down - now_ms());
            if (rem < 50) rem = 50;
            if (rem > 1000) rem = 1000;
            timeout = rem;
        }
        if (g_anim_on && g_anim_last > 0) {
            int rema = (int)(g_anim_last + 400 - now_ms());
            if (rema < 50) rema = 50;
            if (rema > 400) rema = 400;
            if (timeout < 0 || rema < timeout)
                timeout = rema;
        }
        /* 单应用多档降档计时（之前漏了，导致应用内只停在最高档） */
        if (cur_forced == -3 && g_fg_ntiers > 0 &&
            g_app_state >= 0 && g_app_state < g_fg_ntiers - 1 && g_app_next_down > 0) {
            int rem2 = (int)(g_app_next_down - now_ms());
            if (rem2 < 50) rem2 = 50;
            if (rem2 > 1000) rem2 = 1000;
            if (timeout < 0 || rem2 < timeout)
                timeout = rem2;
        }
        {
            int pre_ctx = 0;
            if (smart == 1 && g_ntiers >= 2 &&
                g_tiers[g_ntiers - 1] == TIER_AUTO && state == g_ntiers - 2)
                pre_ctx = 1;
            else if (cur_forced == -3 && g_fg_ntiers >= 2 &&
                     g_fg_tiers[g_fg_ntiers - 1] == TIER_AUTO &&
                     g_app_state == g_fg_ntiers - 2)
                pre_ctx = 1;
            if (pre_ctx) {
                int rema = (int)(g_auto_sample_at - now_ms());
                if (g_auto_sample_at == 0) rema = 500;
                if (rema < 100) rema = 100;
                if (rema > 500) rema = 500;
                if (timeout < 0 || rema < timeout)
                    timeout = rema;
            }
        }
        /* 触控事件合并窗口：到期后重新把触摸设备加入 poll */
        if (!g_ignore_touch && g_touch_fd >= 0 && g_touch_next > 0) {
            int remt = (int)(g_touch_next - now_ms());
            if (remt < 0) remt = 0;
            if (remt > TOUCH_POLL_MS) remt = TOUCH_POLL_MS;
            if (timeout < 0 || remt < timeout)
                timeout = remt;
        }
        if (g_low_due > 0) {
            int remb = (int)(g_low_due - now_ms());
            if (remb < 0) remb = 0;
            if (remb > 200) remb = 200;
            if (timeout < 0 || remb < timeout)
                timeout = remb;
        }
        /* config 重载防抖也参与唤醒 */
        if (cfg_due > 0) {
            int remc = (int)(cfg_due - now_ms());
            if (remc < 50) remc = 50;
            if (remc > 1000) remc = 1000;
            if (timeout < 0 || remc < timeout)
                timeout = remc;
        }
        int ret = poll(pfd, (nfds_t)nfds, timeout);
        if (ret < 0) {
            if (errno == EINTR)
                continue;
            poll(NULL, 0, 100);
            continue;
        }

        /* ret == 0（超时）不 continue：下面的定时任务（降档截止、延迟切帧率、
         * config 防抖）都靠这次唤醒处理 */

        int touch_ready = 0, inotify_ready = 0, bright_ready = 0, wake_ready = 0;
        for (int i = 0; i < nfds; i++) {
            short re = pfd[i].revents;
            if (re & POLLIN) {
                if (pfd[i].fd == g_touch_fd)
                    touch_ready = 1;
                else if (pfd[i].fd == wake_rd)
                    wake_ready = 1;
                else if (pfd[i].fd == g_bright_ifd)
                    bright_ready = 1;
                else
                    inotify_ready = 1;
            }
            if (re & (POLLHUP | POLLNVAL)) {
                if (pfd[i].fd == g_touch_fd) {
                    close(g_touch_fd);
                    g_touch_fd = -1;
                    g_touch_path[0] = '\0';
                } else if (pfd[i].fd == g_bright_ifd) {
                    close(g_bright_ifd);
                    g_bright_ifd = -1;
                    g_bright_path[0] = '\0';
                    g_bright_max_path[0] = '\0';
                    setup_bright_watch();
                    if (g_screen_on)
                        g_low_due = now_ms();
                }
            }
        }

        if (wake_ready) {
            char wtmp[64];
            while (read(wake_rd, wtmp, sizeof wtmp) > 0)
                ;
        }

        if (bright_ready && g_bright_ifd >= 0)
            bright_inotify_drain();

        if (inotify_ready) {
            char evbuf[4096];
            ssize_t n = read(g_inotify_fd, evbuf, sizeof evbuf);
            if (n > 0) {
                for (char *p = evbuf; p < evbuf + n; ) {
                    struct inotify_event *ev = (struct inotify_event *)p;
                    const char *name = ev->len ? ev->name : "";
                    if (strcmp(name, "config") == 0) {
                        cfg_due = now_ms() + 200;   /* 连续写文件：合并成一次重载 */
                    } else if (strcmp(name, "caps.conf") == 0) {
                        if (caps_load() == 0) {
                            reload_config();
                            smart = -1;
                            state = -1;
                            dirty = 1;
                            log_msg("capability reload: sf=%d dm=%d native=%d family=%s",
                                    g_caps_sf, g_caps_dm, g_caps_native_max, g_family);
                        }
                    } else if (strncmp(name, "gamebooster.db", 14) == 0) {
                        load_gb_games();
                    } else if (strcmp(name, "AppList") == 0 || strcmp(name, "GameList") == 0) {
                        load_ext_games();
                        fg_apply_pkg(g_fg_pkg);
                        log_msg("app list reloaded: %d", g_ext_count);
                    }
                    p += sizeof(struct inotify_event) + ev->len;
                }
            }
        }

        if (cfg_due > 0 && now_ms() >= cfg_due) {
            cfg_due = 0;
            int old_bright_low = cfg_bright_low;
            reload_config();
            smart = -1;
            state = -1;
            dirty = 1;
            if (cfg_bright_low > 0) {
                if (old_bright_low <= 0)
                    g_screen_on = query_screen_on();
                setup_bright_watch();
                if (g_screen_on)
                    g_low_due = now_ms();
            } else {
                g_low_due = 0;
            }
        }

        if (touch_ready) {
            static int touch_down;
            int act = 0;
            int got = 0;
            struct input_event ie;
            ssize_t tr;
            while ((tr = read(g_touch_fd, &ie, sizeof ie)) == (ssize_t)sizeof ie) {
                got = 1;
                if (g_touch_contact_cap == 0) {          /* 老驱动：任意事件都算触摸 */
                    act = 1;
                    continue;
                }
                if (ie.type == EV_KEY && (ie.code == BTN_TOUCH || ie.code == BTN_STYLUS)) {
                    touch_down = ie.value ? 1 : 0;
                    act = 1;                              /* 按下/抬起都算活动 */
                } else if (ie.type == EV_ABS && ie.code == ABS_MT_TRACKING_ID) {
                    touch_down = ie.value >= 0 ? 1 : 0;
                    act = 1;
                } else if (ie.type == EV_ABS &&
                           (ie.code == ABS_MT_POSITION_X || ie.code == ABS_MT_POSITION_Y ||
                            ie.code == ABS_MT_PRESSURE)) {
                    if (touch_down)
                        act = 1;                          /* 只认真实接触中的移动，忽略 hover */
                }
            }
            if (act) {
                g_touch_last = now_ms();
            }
            if (act && cur_forced == 0 && smart == 1 &&
                g_ntiers > 1) {
                static long long last_raise;
                if (g_cur_fps != g_tiers[0] || now_ms() - last_raise > 3000) {
                    last_raise = now_ms();
                    apply_fps(g_tiers[0], 0);
                }
                state = 0;
                next_down = now_ms() + g_delays[0];
                if (g_ntiers >= 2 && g_tiers[g_ntiers - 1] == TIER_AUTO &&
                    state == g_ntiers - 2)
                    auto_avg_reset();   /* 触摸升档后重新统计低帧 */
            }
            if (cur_forced == -3 && g_fg_ntiers > 0) {
                if (g_cur_fps != g_fg_tiers[0])
                    apply_fps(g_fg_tiers[0], 0);
                g_app_state = 0;
                g_app_next_down = now_ms() + g_delays[0];
            }
            if (got)
                g_touch_next = now_ms() + TOUCH_POLL_MS;
        }
    }

    if (g_logcat_pid > 0)
        kill(g_logcat_pid, SIGTERM);
    pthread_join(th, NULL);
    restore_all();
    if (g_touch_fd >= 0)
        close(g_touch_fd);
    if (g_inotify_fd >= 0)
        close(g_inotify_fd);
    log_msg("stopped");
    if (g_log_fd >= 0) { close(g_log_fd); g_log_fd = -1; }
    return 0;
}
