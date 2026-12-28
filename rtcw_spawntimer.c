#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    char map_name[64];
    int axis_ms;   /* g_redlimbotime */
    int allies_ms; /* g_bluelimbotime */
} rtcw_serverinfo_t;

typedef struct {
    int input_fd;
    pid_t game_pid;
    rtcw_serverinfo_t serverinfo;
    int is_axis_enemy; /* 1 = tracking Axis (red), 0 = tracking Allies (blue) */
    int interval_sec;
    int remaining_sec;
    int active;
    int warned_five;
    int key_reset;
    int key_flip_team;
    int key_rescan;
    int use_audio;
    double last_tick_sec;
    double last_scan_sec;
} spawntimer_state_t;

static volatile sig_atomic_t g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

static double clock_now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static void audio_notify(const char *msg) {
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execlp("espeak-ng", "espeak-ng", "-s", "190", msg, (char *)NULL);
        _exit(127);
    }
}

static int str_contains_ci(const char *haystack, const char *needle) {
    size_t nlen = strlen(needle);
    if (nlen == 0) {
        return 1;
    }
    for (const char *p = haystack; *p != '\0'; ++p) {
        size_t i = 0;
        while (p[i] != '\0' && i < nlen &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            ++i;
        }
        if (i == nlen) {
            return 1;
        }
    }
    return 0;
}

static pid_t rtcw_find_game_pid(void) {
    static const char *const targets[] = {
        "wolfmp",
        "iowolfmp",
        "rtcwpro",
        "WolfOSP",
        "WolfMP",
        "wolfmp_gl_x64",
        "wolfmp_vk_x64",
        NULL
    };

    DIR *proc_dir = opendir("/proc");
    if (!proc_dir) {
        return -1;
    }

    pid_t found_pid = -1;
    struct dirent *entry;
    while ((entry = readdir(proc_dir)) != NULL && found_pid < 0) {
        if (!isdigit((unsigned char)entry->d_name[0])) {
            continue;
        }
        pid_t pid = (pid_t)atoi(entry->d_name);
        if (pid <= 0 || pid == getpid()) {
            continue;
        }

        char cmd_path[64];
        snprintf(cmd_path, sizeof(cmd_path), "/proc/%d/cmdline", pid);
        int fd = open(cmd_path, O_RDONLY);
        if (fd < 0) {
            continue;
        }

        char cmdline[1024];
        ssize_t n = read(fd, cmdline, sizeof(cmdline) - 1);
        close(fd);
        if (n <= 0) {
            continue;
        }
        cmdline[n] = '\0';

        for (ssize_t i = 0; i < n; ++i) {
            if (cmdline[i] == '\0') {
                cmdline[i] = ' ';
            }
        }

        for (int t = 0; targets[t] != NULL; ++t) {
            if (str_contains_ci(cmdline, targets[t])) {
                found_pid = pid;
                break;
            }
        }
    }

    closedir(proc_dir);
    return found_pid;
}

static int parse_info_value(const char *buf, const char *key, char *out, size_t out_size) {
    char needle[64];
    snprintf(needle, sizeof(needle), "\\%s\\", key);
    const char *hit = strstr(buf, needle);
    if (!hit) {
        return 0;
    }
    hit += strlen(needle);
    size_t len = 0;
    while (hit[len] && hit[len] != '\\' && hit[len] != '\0' && len < out_size - 1) {
        out[len] = hit[len];
        len++;
    }
    out[len] = '\0';
    return len > 0;
}

static int rtcw_read_serverinfo(pid_t pid, const rtcw_serverinfo_t *current, rtcw_serverinfo_t *out) {
    char maps_path[64], mem_path[64];
    snprintf(maps_path, sizeof(maps_path), "/proc/%d/maps", pid);
    snprintf(mem_path, sizeof(mem_path), "/proc/%d/mem", pid);

    FILE *maps = fopen(maps_path, "r");
    int mem_fd = open(mem_path, O_RDONLY);
    if (!maps || mem_fd < 0) {
        if (maps) fclose(maps);
        if (mem_fd >= 0) close(mem_fd);
        return 0;
    }

    char line[512];
    int found_any = 0;
    int found_different = 0;
    rtcw_serverinfo_t best;
    memset(&best, 0, sizeof(best));

    while (fgets(line, sizeof(line), maps)) {
        unsigned long start = 0, end = 0;
        char perms[8] = {0};
        if (sscanf(line, "%lx-%lx %7s", &start, &end, perms) != 3) {
            continue;
        }
        if (perms[0] != 'r' || perms[1] != 'w') {
            continue;
        }

        size_t region_size = end - start;
        if (region_size == 0 || region_size > 64 * 1024 * 1024) {
            continue;
        }

        char *buf = malloc(region_size + 1);
        if (!buf) {
            continue;
        }

        ssize_t n = pread(mem_fd, buf, region_size, (off_t)start);
        if (n > 0) {
            buf[n] = '\0';
            const char *cursor = buf;
            while ((cursor = strstr(cursor, "\\g_redlimbotime\\")) != NULL) {
                size_t offset = (size_t)(cursor - buf);
                const char *slice = buf + (offset > 512 ? offset - 512 : 0);

                rtcw_serverinfo_t cand;
                memset(&cand, 0, sizeof(cand));
                char red_str[32], blue_str[32], map_str[64];

                if (parse_info_value(slice, "g_redlimbotime", red_str, sizeof(red_str)) &&
                    parse_info_value(slice, "g_bluelimbotime", blue_str, sizeof(blue_str))) {
                    cand.axis_ms = atoi(red_str);
                    cand.allies_ms = atoi(blue_str);
                    if (parse_info_value(slice, "mapname", map_str, sizeof(map_str))) {
                        snprintf(cand.map_name, sizeof(cand.map_name), "%s", map_str);
                    }

                    int is_diff = (current->map_name[0] != '\0') &&
                                  (strcmp(cand.map_name, current->map_name) != 0 ||
                                   cand.axis_ms != current->axis_ms ||
                                   cand.allies_ms != current->allies_ms);

                    if (is_diff) {
                        best = cand;
                        found_any = 1;
                        found_different = 1;
                    } else if (!found_different) {
                        best = cand;
                        found_any = 1;
                    }
                }
                cursor += 16; /* advance past "\\g_redlimbotime\\" */
            }
        }
        free(buf);
    }

    close(mem_fd);
    fclose(maps);

    if (found_any) {
        *out = best;
    }
    return found_any;
}

static void spawntimer_apply_interval(spawntimer_state_t *state) {
    int ms = state->is_axis_enemy ? state->serverinfo.axis_ms : state->serverinfo.allies_ms;
    if (ms > 0) {
        state->interval_sec = ms / 1000;
        if (state->interval_sec <= 0) {
            state->interval_sec = 1;
        }
    }
}

static void spawntimer_scan_memory(spawntimer_state_t *state) {
    if (state->game_pid <= 0 || kill(state->game_pid, 0) != 0) {
        pid_t pid = rtcw_find_game_pid();
        if (pid != state->game_pid) {
            state->game_pid = pid;
            if (pid > 0) {
                printf("\r[PROC] Attached to RtCW PID %d                  \n", pid);
                fflush(stdout);
            }
        }
    }

    if (state->game_pid <= 0) {
        return;
    }

    rtcw_serverinfo_t next_info;
    memset(&next_info, 0, sizeof(next_info));
    if (!rtcw_read_serverinfo(state->game_pid, &state->serverinfo, &next_info)) {
        return;
    }

    int changed = (strcmp(state->serverinfo.map_name, next_info.map_name) != 0) ||
                  (state->serverinfo.axis_ms != next_info.axis_ms) ||
                  (state->serverinfo.allies_ms != next_info.allies_ms);

    if (changed) {
        state->serverinfo = next_info;
        spawntimer_apply_interval(state);
        printf("\r[INFO] map=%s axis=%ds allies=%ds | enemy=%s (%ds)\n",
               state->serverinfo.map_name[0] ? state->serverinfo.map_name : "unknown",
               state->serverinfo.axis_ms / 1000,
               state->serverinfo.allies_ms / 1000,
               state->is_axis_enemy ? "axis" : "allies",
               state->interval_sec);
        fflush(stdout);
    }
}

static void spawntimer_reset(spawntimer_state_t *state) {
    state->active = 1;
    state->remaining_sec = state->interval_sec;
    state->warned_five = 0;
    state->last_tick_sec = clock_now_sec();
    printf("\r[SYNC] Enemy (%s) wave reset -> %2ds       ",
           state->is_axis_enemy ? "axis" : "allies", state->remaining_sec);
    fflush(stdout);
    if (state->use_audio) {
        audio_notify("set");
    }
}

static void spawntimer_flip_enemy(spawntimer_state_t *state) {
    state->is_axis_enemy = !state->is_axis_enemy;
    spawntimer_apply_interval(state);
    printf("\r[TEAM] Enemy -> %s (%2ds)                   ",
           state->is_axis_enemy ? "axis" : "allies", state->interval_sec);
    fflush(stdout);
    if (state->use_audio) {
        audio_notify(state->is_axis_enemy ? "axis" : "allies");
    }
}

static void spawntimer_update(spawntimer_state_t *state, double now_sec) {
    if (now_sec - state->last_scan_sec >= 2.0) {
        state->last_scan_sec = now_sec;
        spawntimer_scan_memory(state);
    }

    if (!state->active) {
        return;
    }

    double elapsed = now_sec - state->last_tick_sec;
    if (elapsed < 1.0) {
        return;
    }

    int ticks = (int)elapsed;
    state->last_tick_sec += (double)ticks;
    state->remaining_sec -= ticks;

    if (state->remaining_sec <= 5 && state->remaining_sec > 0 && !state->warned_five) {
        state->warned_five = 1;
        if (state->use_audio) {
            audio_notify("five");
        }
    }

    if (state->remaining_sec <= 0) {
        int overshoot = -state->remaining_sec;
        state->remaining_sec = state->interval_sec - (overshoot % state->interval_sec);
        state->warned_five = 0;
        printf("\r[WAVE] ENEMY SPAWNED! Next: %2ds (%s)      ",
               state->remaining_sec, state->is_axis_enemy ? "axis" : "allies");
        fflush(stdout);
        if (state->use_audio) {
            audio_notify("spawn");
        }
    } else {
        printf("\r[TIME] Enemy (%s): %2ds / %2ds              ",
               state->is_axis_enemy ? "axis" : "allies",
               state->remaining_sec, state->interval_sec);
        fflush(stdout);
    }
}

static void print_usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s -d <event_device> [options]\n"
        "Options:\n"
        "  -d <path>      Input device (e.g. /dev/input/by-id/...-event-kbd)\n"
        "  -e <team>      Initial enemy team: axis | allies (default: axis)\n"
        "  -i <seconds>   Fallback interval before memory scan hits (default: 30)\n"
        "  -q             Quiet mode (disable espeak-ng audio cues)\n",
        prog);
}

int main(int argc, char **argv) {
    const char *device_path = NULL;
    int is_axis_enemy = 1;
    int default_interval = 30;
    int use_audio = 1;

    int opt;
    while ((opt = getopt(argc, argv, "d:e:i:qh")) != -1) {
        switch (opt) {
            case 'd':
                device_path = optarg;
                break;
            case 'e':
                if (strcmp(optarg, "allies") == 0) {
                    is_axis_enemy = 0;
                } else if (strcmp(optarg, "axis") == 0) {
                    is_axis_enemy = 1;
                } else {
                    fprintf(stderr, "Invalid team '%s'. Use 'axis' or 'allies'.\n", optarg);
                    return 1;
                }
                break;
            case 'i':
                default_interval = atoi(optarg);
                if (default_interval <= 0) default_interval = 30;
                break;
            case 'q':
                use_audio = 0;
                break;
            case 'h':
            default:
                print_usage(argv[0]);
                return 1;
        }
    }

    if (!device_path) {
        print_usage(argv[0]);
        return 1;
    }

    int fd = open(device_path, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "Failed to open %s: %s\n", device_path, strerror(errno));
        fprintf(stderr, "Tip: ensure your user is in the 'input' group.\n");
        return 1;
    }

    signal(SIGINT, handle_signal);
    signal(SIGTERM, handle_signal);
    signal(SIGCHLD, SIG_IGN);

    double now = clock_now_sec();
    spawntimer_state_t state = {
        .input_fd = fd,
        .game_pid = -1,
        .is_axis_enemy = is_axis_enemy,
        .interval_sec = default_interval,
        .remaining_sec = default_interval,
        .active = 0,
        .warned_five = 0,
        .key_reset = KEY_F5,
        .key_flip_team = KEY_F6,
        .key_rescan = KEY_F7,
        .use_audio = use_audio,
        .last_tick_sec = now,
        .last_scan_sec = now - 2.0 /* trigger immediate scan on startup */
    };

    printf("RtCW Spawntimer running (device=%s, initial enemy=%s, fallback=%ds)\n",
           device_path, state.is_axis_enemy ? "axis" : "allies", state.interval_sec);
    printf("Controls: [F5] sync/reset | [F6] flip enemy team | [F7] rescan mem | [Ctrl+C] quit\n");

    struct pollfd pfd = { .fd = state.input_fd, .events = POLLIN };
    struct input_event ev;

    while (g_running) {
        int ret = poll(&pfd, 1, 100);
        if (ret > 0 && (pfd.revents & POLLIN)) {
            while (read(state.input_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY && ev.value == 1) {
                    if (ev.code == state.key_reset) {
                        spawntimer_reset(&state);
                    } else if (ev.code == state.key_flip_team) {
                        spawntimer_flip_enemy(&state);
                    } else if (ev.code == state.key_rescan) {
                        spawntimer_scan_memory(&state);
                    }
                }
            }
        }
        spawntimer_update(&state, clock_now_sec());
    }

    printf("\nExiting.\n");
    close(fd);
    return 0;
}
