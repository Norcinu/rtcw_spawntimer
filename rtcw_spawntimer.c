#define _GNU_SOURCE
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

#define COLOR_RESET  "\033[0m"
#define COLOR_RED    "\033[31m"
#define COLOR_YELLOW "\033[33m"
#define COLOR_GREEN  "\033[32m"

typedef struct {
    const char *map_name;
    int axis_sec;
    int allies_sec;
} map_preset_t;

typedef struct {
    int input_fd;
    int map_index;
    int is_axis_enemy; /* 1 = tracking Axis, 0 = tracking Allies */
    int interval_sec;
    int remaining_sec;
    int active;
    int warned_five;
    int key_reset;
    int key_flip_team;
    int key_cycle_map;
    int use_audio;
    double last_tick_sec;
} spawntimer_state_t;

static volatile sig_atomic_t g_running = 1;

/* Edit or add maps and their Axis / Allies spawn intervals (seconds) here */
static const map_preset_t g_map_presets[] = {
    { "mp_beach",     40, 30 },
    { "mp_frostbite", 30, 20 },
    { "mp_village",   30, 20 },
    { "mp_ice",       30, 20 },
    { "mp_base",      30, 20 },
    { "mp_assault",   30, 20 },
    { "mp_sub",       30, 20 },
    { "mp_castle",    30, 20 },
    { "mp_depot",     30, 20 },
    { "mp_escape",    30, 20 },
    { "mp_ufo",       30, 20 },
    { "mp_keep",      30, 20 },
};

static const int g_map_count = (int)(sizeof(g_map_presets) / sizeof(g_map_presets[0]));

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

static const char *timer_color_code(int remaining_sec) {
    if (remaining_sec > 15) {
        return COLOR_RED;
    }
    if (remaining_sec > 5) {
        return COLOR_YELLOW;
    }
    return COLOR_GREEN;
}

static void spawntimer_apply_map(spawntimer_state_t *state) {
    const map_preset_t *m = &g_map_presets[state->map_index];
    state->interval_sec = state->is_axis_enemy ? m->axis_sec : m->allies_sec;
    if (state->active && state->remaining_sec > state->interval_sec) {
        state->remaining_sec = state->interval_sec;
    }
}

static void spawntimer_print_status(const spawntimer_state_t *state) {
    const map_preset_t *m = &g_map_presets[state->map_index];
    const char *color = timer_color_code(state->remaining_sec);
    printf("\r[%s] Enemy (%s): %s%2ds%s / %2ds        ",
           m->map_name,
           state->is_axis_enemy ? "axis" : "allies",
           color,
           state->remaining_sec,
           COLOR_RESET,
           state->interval_sec);
    fflush(stdout);
}

static void spawntimer_reset(spawntimer_state_t *state) {
    state->active = 1;
    state->remaining_sec = state->interval_sec;
    state->warned_five = 0;
    state->last_tick_sec = clock_now_sec();
    spawntimer_print_status(state);
    if (state->use_audio) {
        audio_notify("set");
    }
}

static void spawntimer_flip_enemy(spawntimer_state_t *state) {
    state->is_axis_enemy = !state->is_axis_enemy;
    spawntimer_apply_map(state);
    const map_preset_t *m = &g_map_presets[state->map_index];
    printf("\r[TEAM] %s -> enemy=%s (%2ds)              ",
           m->map_name,
           state->is_axis_enemy ? "axis" : "allies",
           state->interval_sec);
    fflush(stdout);
    if (state->use_audio) {
        audio_notify(state->is_axis_enemy ? "axis" : "allies");
    }
}

static void spawntimer_cycle_map(spawntimer_state_t *state) {
    state->map_index = (state->map_index + 1) % g_map_count;
    spawntimer_apply_map(state);
    const map_preset_t *m = &g_map_presets[state->map_index];
    printf("\r[MAP] %s (axis=%ds, allies=%ds) | enemy=%s (%ds)   ",
           m->map_name,
           m->axis_sec,
           m->allies_sec,
           state->is_axis_enemy ? "axis" : "allies",
           state->interval_sec);
    fflush(stdout);
    if (state->use_audio) {
        audio_notify(m->map_name);
    }
}

static void spawntimer_update(spawntimer_state_t *state, double now_sec) {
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
        const map_preset_t *m = &g_map_presets[state->map_index];
        printf("\r[%s] %sWAVE! ENEMY SPAWNED!%s Next: %2ds (%s)   ",
               m->map_name,
               COLOR_GREEN,
               COLOR_RESET,
               state->remaining_sec,
               state->is_axis_enemy ? "axis" : "allies");
        fflush(stdout);
        if (state->use_audio) {
            audio_notify("spawn");
        }
    } else {
        spawntimer_print_status(state);
    }
}

static int find_map_index(const char *map_name) {
    for (int i = 0; i < g_map_count; ++i) {
        if (strcmp(g_map_presets[i].map_name, map_name) == 0) {
            return i;
        }
    }
    return -1;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s -d <event_device> [options]\n"
        "Options:\n"
        "  -d <path>      Input device (e.g. /dev/input/by-id/...-event-kbd)\n"
        "  -m <map>       Initial map (default: mp_beach)\n"
        "  -e <team>      Initial enemy team: axis | allies (default: axis)\n"
        "  -q             Quiet mode (disable espeak-ng audio cues)\n",
        prog);
}

int main(int argc, char **argv) {
    const char *device_path = NULL;
    int map_index = 0;
    int is_axis_enemy = 1;
    int use_audio = 1;

    int opt;
    while ((opt = getopt(argc, argv, "d:m:e:qh")) != -1) {
        switch (opt) {
            case 'd':
                device_path = optarg;
                break;
            case 'm': {
                int idx = find_map_index(optarg);
                if (idx >= 0) {
                    map_index = idx;
                } else {
                    fprintf(stderr, "Unknown map '%s', defaulting to %s.\n",
                            optarg, g_map_presets[0].map_name);
                }
                break;
            }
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

    spawntimer_state_t state = {
        .input_fd = fd,
        .map_index = map_index,
        .is_axis_enemy = is_axis_enemy,
        .interval_sec = 0,
        .remaining_sec = 0,
        .active = 0,
        .warned_five = 0,
        .key_reset = KEY_F5,
        .key_flip_team = KEY_F6,
        .key_cycle_map = KEY_F7,
        .use_audio = use_audio,
        .last_tick_sec = clock_now_sec()
    };
    spawntimer_apply_map(&state);
    state.remaining_sec = state.interval_sec;

    const map_preset_t *m = &g_map_presets[state.map_index];
    printf("RtCW Spawntimer running (map=%s, axis=%ds, allies=%ds, enemy=%s)\n",
           m->map_name, m->axis_sec, m->allies_sec,
           state.is_axis_enemy ? "axis" : "allies");
    printf("Controls: [F5] sync/reset | [F6] flip enemy team | [F7] cycle map | [Ctrl+C] quit\n");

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
                    } else if (ev.code == state.key_cycle_map) {
                        spawntimer_cycle_map(&state);
                    }
                }
            }
        }
        spawntimer_update(&state, clock_now_sec());
    }

    printf("%s\nExiting.\n", COLOR_RESET);
    close(fd);
    return 0;
}

