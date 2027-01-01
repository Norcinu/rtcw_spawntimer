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

#define COLOUR_RESET        "\033[0m"
#define COLOUR_BOLD         "\033[1m"
#define COLOUR_DIM          "\033[2m"
#define COLOUR_RED          "\033[31m"
#define COLOUR_YELLOW       "\033[33m"
#define COLOUR_GREEN        "\033[32m"
#define COLOUR_AXIS_RED     "\033[91m"
#define COLOUR_ALLIED_BLUE  "\033[94m"

#define MAX_MAPS      128
#define MAP_NAME_LEN  64

typedef struct {
    char map_name[MAP_NAME_LEN];
    int axis_sec;
    int allies_sec;
} map_preset_t;

typedef struct {
    int input_fd;
    const char *config_path;
    map_preset_t maps[MAX_MAPS];
    int map_count;
    int map_index;
    int is_axis_enemy; /* 1 = tracking Axis, 0 = tracking Allies */
    int interval_sec;
    int remaining_sec;
    int active;
    int warned_five;
    int key_reset;
    int key_flip_team;
    int key_cycle_map;
    int key_reload;
    int key_edit;
    int use_audio;
    double last_tick_sec;
    int pulse_on;
    double last_pulse_sec;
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

static const char *timer_colour_code(int remaining_sec) {
    if (remaining_sec > 15) {
        return COLOUR_RED;
    }
    if (remaining_sec > 5) {
        return COLOUR_YELLOW;
    }
    return COLOUR_GREEN;
}

static const char *team_name_coloured(int is_axis) {
    return is_axis
        ? COLOUR_AXIS_RED "axis" COLOUR_RESET
        : COLOUR_ALLIED_BLUE "allies" COLOUR_RESET;
}

static void maps_load_defaults(spawntimer_state_t *state) {
    static const struct {
        const char *name;
        int axis_sec;
        int allies_sec;
    } defaults[] = {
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

    state->map_count = (int)(sizeof(defaults) / sizeof(defaults[0]));
    for (int i = 0; i < state->map_count; ++i) {
        snprintf(state->maps[i].map_name, MAP_NAME_LEN, "%s", defaults[i].name);
        state->maps[i].axis_sec = defaults[i].axis_sec;
        state->maps[i].allies_sec = defaults[i].allies_sec;
    }
}

static int maps_load_config(spawntimer_state_t *state, const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) {
        return 0;
    }

    map_preset_t temp[MAX_MAPS];
    char line[256];
    int count = 0;

    while (fgets(line, sizeof(line), fp) && count < MAX_MAPS) {
        char *p = line;
        while (*p == ' ' || *p == '\t') {
            ++p;
        }
        if (*p == '\0' || *p == '\n' || *p == '#') {
            continue;
        }

        char name[MAP_NAME_LEN];
        int axis_sec = 0;
        int allies_sec = 0;
        if (sscanf(p, "%63s %d %d", name, &axis_sec, &allies_sec) == 3 &&
            axis_sec > 0 && allies_sec > 0) {
            snprintf(temp[count].map_name, MAP_NAME_LEN, "%s", name);
            temp[count].axis_sec = axis_sec;
            temp[count].allies_sec = allies_sec;
            ++count;
        }
    }

    fclose(fp);

    if (count > 0) {
        memcpy(state->maps, temp, (size_t)count * sizeof(map_preset_t));
        state->map_count = count;
        return count;
    }
    return 0;
}

static int maps_upsert_entry(const char *path, const char *map_name, int axis_sec, int allies_sec) {
    if (axis_sec <= 0 || allies_sec <= 0) {
        fprintf(stderr, "Error: axis and allies spawn times must be positive integers.\n");
        return 0;
    }

    FILE *fp = fopen(path, "r");
    char lines[512][256];
    int line_count = 0;
    int updated = 0;

    if (fp) {
        while (fgets(lines[line_count], sizeof(lines[line_count]), fp) && line_count < 511) {
            char *p = lines[line_count];
            while (*p == ' ' || *p == '\t') {
                ++p;
            }
            if (*p != '\0' && *p != '\n' && *p != '#') {
                char existing_name[MAP_NAME_LEN];
                int dummy_axis = 0, dummy_allies = 0;
                if (sscanf(p, "%63s %d %d", existing_name, &dummy_axis, &dummy_allies) == 3 &&
                    strcmp(existing_name, map_name) == 0) {
                    snprintf(lines[line_count], sizeof(lines[line_count]),
                             "%-16s %d %d\n", map_name, axis_sec, allies_sec);
                    updated = 1;
                }
            }
            ++line_count;
        }
        fclose(fp);
    }

    if (!updated && line_count < 512) {
        if (line_count > 0) {
            size_t len = strlen(lines[line_count - 1]);
            if (len > 0 && lines[line_count - 1][len - 1] != '\n') {
                if (len + 1 < sizeof(lines[line_count - 1])) {
                    lines[line_count - 1][len] = '\n';
                    lines[line_count - 1][len + 1] = '\0';
                }
            }
        }
        snprintf(lines[line_count], sizeof(lines[line_count]),
                 "%-16s %d %d\n", map_name, axis_sec, allies_sec);
        ++line_count;
    }
    
    fp = fopen(path, "w");
    if (!fp) {
        fprintf(stderr, "Failed to write '%s': %s\n", path, strerror(errno));
        return 0;
    }

    for (int i = 0; i < line_count; ++i) {
        fputs(lines[i], fp);
    }
    fclose(fp);

    printf("[CONF] %s '%s' -> axis=%ds, allies=%ds in %s\n",
           updated ? "Updated" : "Added", map_name, axis_sec, allies_sec, path);
    return 1;
}

static void maps_print_all(const spawntimer_state_t *state) {
    printf("Loaded %d maps:\n", state->map_count);
    for (int i = 0; i < state->map_count; ++i) {
        printf("  %-16s axis=%2ds  allies=%2ds\n",
               state->maps[i].map_name,
               state->maps[i].axis_sec,
               state->maps[i].allies_sec);
    }
}

static int find_map_index(const spawntimer_state_t *state, const char *map_name) {
    for (int i = 0; i < state->map_count; ++i) {
        if (strcmp(state->maps[i].map_name, map_name) == 0) {
            return i;
        }
    }
    return -1;
}

static void spawntimer_apply_map(spawntimer_state_t *state) {
    const map_preset_t *m = &state->maps[state->map_index];
    state->interval_sec = state->is_axis_enemy ? m->axis_sec : m->allies_sec;
    if (state->active && state->remaining_sec > state->interval_sec) {
        state->remaining_sec = state->interval_sec;
    }
}

static void spawntimer_reload_maps(spawntimer_state_t *state) {
    char prev_name[MAP_NAME_LEN];
    snprintf(prev_name, sizeof(prev_name), "%s", state->maps[state->map_index].map_name);

    int loaded = maps_load_config(state, state->config_path);
    if (loaded <= 0) {
        printf("\r[CONF] Reload failed for '%s' (keeping %d maps)   ",
               state->config_path, state->map_count);
        fflush(stdout);
        if (state->use_audio) {
            audio_notify("reload failed");
        }
        return;
    }

    int idx = find_map_index(state, prev_name);
    state->map_index = (idx >= 0) ? idx : 0;
    spawntimer_apply_map(state);

    const map_preset_t *m = &state->maps[state->map_index];
    printf("\r[CONF] Reloaded %d maps | %s (axis=%ds, allies=%ds) | enemy=%s (%ds)   ",
           loaded,
           m->map_name,
           m->axis_sec,
           m->allies_sec,
           state->is_axis_enemy ? "axis" : "allies",
           state->interval_sec);
    fflush(stdout);
    if (state->use_audio) {
        audio_notify("reloaded");
    }
}

static void spawntimer_edit_menu(spawntimer_state_t *state) {
    char buf[128];
    char name[MAP_NAME_LEN];
    const map_preset_t *cur = &state->maps[state->map_index];
    int axis_sec = cur->axis_sec;
    int allies_sec = cur->allies_sec;

    printf("\n\n=== Edit / Add Map (%s) ===\n", state->config_path);
    printf("Alt+Tab here to type. Press Enter to keep current value, or 'q' to cancel.\n");

    printf("Map name [%s]: ", cur->map_name);
    fflush(stdout);
    if (!fgets(buf, sizeof(buf), stdin)) {
        return;
    }
    buf[strcspn(buf, "\r\n")] = '\0';
    if (strcmp(buf, "q") == 0 || strcmp(buf, "Q") == 0) {
        printf("[EDIT] Cancelled.\n");
        state->last_tick_sec = clock_now_sec();
        state->last_pulse_sec = state->last_tick_sec;
        return;
    }
    snprintf(name, sizeof(name), "%.*s", 
            (int)(sizeof(name) - 1),
            (buf[0] != '\0') ? buf : cur->map_name);

    printf("Axis spawn seconds [%d]: ", axis_sec);
    fflush(stdout);
    if (!fgets(buf, sizeof(buf), stdin)) {
        return;
    }
    buf[strcspn(buf, "\r\n")] = '\0';
    if (strcmp(buf, "q") == 0 || strcmp(buf, "Q") == 0) {
        printf("[EDIT] Cancelled.\n");
        state->last_tick_sec = clock_now_sec();
        state->last_pulse_sec = state->last_tick_sec;
        return;
    }
    if (buf[0] != '\0') {
        int val = atoi(buf);
        if (val <= 0) {
            printf("[EDIT] Invalid Axis time, cancelled.\n");
            state->last_tick_sec = clock_now_sec();
            state->last_pulse_sec = state->last_tick_sec;
            return;
        }
        axis_sec = val;
    }

    printf("Allies spawn seconds [%d]: ", allies_sec);
    fflush(stdout);
    if (!fgets(buf, sizeof(buf), stdin)) {
        return;
    }
    buf[strcspn(buf, "\r\n")] = '\0';
    if (strcmp(buf, "q") == 0 || strcmp(buf, "Q") == 0) {
        printf("[EDIT] Cancelled.\n");
        state->last_tick_sec = clock_now_sec();
        state->last_pulse_sec = state->last_tick_sec;
        return;
    }
    if (buf[0] != '\0') {
        int val = atoi(buf);
        if (val <= 0) {
            printf("[EDIT] Invalid Allies time, cancelled.\n");
            state->last_tick_sec = clock_now_sec();
            state->last_pulse_sec = state->last_tick_sec;
            return;
        }
        allies_sec = val;
    }

    if (maps_upsert_entry(state->config_path, name, axis_sec, allies_sec)) {
        if (maps_load_config(state, state->config_path) > 0) {
            int idx = find_map_index(state, name);
            if (idx >= 0) {
                state->map_index = idx;
                spawntimer_apply_map(state);
            }
        }
        if (state->use_audio) {
            audio_notify("saved");
        }
    }

    state->last_tick_sec = clock_now_sec();
    state->last_pulse_sec = state->last_tick_sec;
}

static void spawntimer_print_status(const spawntimer_state_t *state) {
    const map_preset_t *m = &state->maps[state->map_index];
    const char *colour = timer_colour_code(state->remaining_sec);
    const char *style = "";

    if (state->active && state->remaining_sec <= 8 && state->remaining_sec > 0) {
        style = state->pulse_on ? COLOUR_BOLD : COLOUR_DIM;
    }

    printf("\r[%s] Enemy (%s): %s%s%2ds%s / %2ds        ",
           m->map_name,
           team_name_coloured(state->is_axis_enemy), // ? "axis" : "allies",
           colour,
           style,
           state->remaining_sec,
           COLOUR_RESET,
           state->interval_sec);
    fflush(stdout);
}

static void spawntimer_reset(spawntimer_state_t *state) {
    state->active = 1;
    state->remaining_sec = state->interval_sec;
    state->warned_five = 0;
    state->last_tick_sec = clock_now_sec();
    state->pulse_on = 1;
    state->last_pulse_sec = state->last_tick_sec;
    spawntimer_print_status(state);
    if (state->use_audio) {
        audio_notify("set");
    }
}

static void spawntimer_flip_enemy(spawntimer_state_t *state) {
    state->is_axis_enemy = !state->is_axis_enemy;
    spawntimer_apply_map(state);
    const map_preset_t *m = &state->maps[state->map_index];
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
    state->map_index = (state->map_index + 1) % state->map_count;
    spawntimer_apply_map(state);
    const map_preset_t *m = &state->maps[state->map_index];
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

    /* Handle pulsing cadence: slow at 6-8s (0.5s), fast at 1-5s (0.2s) */
    if (state->remaining_sec <= 8 && state->remaining_sec > 0) {
        double pulse_interval = (state->remaining_sec <= 5) ? 0.20 : 0.50;
        if (now_sec - state->last_pulse_sec >= pulse_interval) {
            state->last_pulse_sec = now_sec;
            state->pulse_on = !state->pulse_on;
            spawntimer_print_status(state);
        }
    } else if (!state->pulse_on) {
        state->pulse_on = 1;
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
        state->pulse_on = 1;
        state->last_pulse_sec = now_sec;
        const map_preset_t *m = &state->maps[state->map_index];
        printf("\r[%s] %sWAVE! ENEMY SPAWNED!%s Next: %2ds (%s)   ",
               m->map_name,
               COLOUR_GREEN,
               COLOUR_RESET,
               state->remaining_sec,
               team_name_coloured(state->is_axis_enemy));// ? "axis" : "allies");
        fflush(stdout);
        if (state->use_audio) {
            audio_notify("spawn");
        }
    } else {
        spawntimer_print_status(state);
    }
}

static void print_usage(const char *prog) {
    fprintf(stderr,
        "Usage: %s -d <event_device> [options]\n"
        "Options:\n"
        "  -d <path>      Input device (e.g. /dev/input/by-id/...-event-kbd)\n"
        "  -c <file>      Map config file (default: maps.cfg)\n"
        "  -m <map>       Initial map (defaults to first entry)\n"
        "  -e <team>      Initial enemy team: axis | allies (default: axis)\n"
        "  -l             List maps in config and exit\n"
        "  -s <m:ax:al>   Add/update map in config (e.g -s mp_beach:35:25) and exit\n"
        "  -q             Quiet mode (disable espeak-ng audio cues)\n",
        prog);
}

static void path_shorten_home(const char *path, char *out, size_t out_size) {
    const char *home = getenv("HOME");
    if (home && home[0] != '\0') {
        size_t home_len = strlen(home);
        if (strncmp(path, home, home_len) == 0 &&
            (path[home_len] == '/' || path[home_len] == '\0')) {
            snprintf(out, out_size, "~%s", path + home_len);
            return;
        }
    }
    snprintf(out, out_size, "%s", path);
}

int main(int argc, char **argv) {
    const char *device_path = NULL;
    const char *config_path = "maps.cfg";
    const char *initial_map = NULL;
    const char *set_spec    = NULL;

    int is_axis_enemy = 1;
    int use_audio = 1;
    int list_only = 0;

    int opt;
    while ((opt = getopt(argc, argv, "d:c:m:e:s:lqh")) != -1) {
        switch (opt) {
            case 'd':
                device_path = optarg;
                break;
            case 'c':
                config_path = optarg;
                break;
            case 'm':
                initial_map = optarg;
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
            case 'l':
                list_only = 1;
                break;
            case 's':
                set_spec = optarg;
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

    if (set_spec) {
        char name[MAP_NAME_LEN];
        int axis_sec = 0, allies_sec = 0;
        
        if (sscanf(set_spec, "%63[^:]:%d:%d", name, &axis_sec, &allies_sec) != 3) {
            fprintf(stderr, "Invalid format for -s. use map_name:axis_sec:allied_sec (e.g. mp_beach:35:25)\n");
            return 1;
        }

        return maps_upsert_entry(config_path, name, axis_sec, allies_sec) ? 0 : 1;
    }

    if (list_only) {
        spawntimer_state_t tmp;
        memset(&tmp, 0, sizeof(tmp));
        
        if (maps_load_config(&tmp, config_path) <= 0) {
            maps_load_defaults(&tmp);
            printf("[CONF] Could not load '%s' (showing built-in defaults)\n", config_path);
        }
        
        maps_print_all(&tmp);
        return 0;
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

    spawntimer_state_t state;
    memset(&state, 0, sizeof(state));
    state.input_fd = fd;
    state.config_path = config_path;
    state.is_axis_enemy = is_axis_enemy;
    state.key_reset = KEY_F5;
    state.key_flip_team = KEY_F6;
    state.key_cycle_map = KEY_F7;
    state.key_reload = KEY_F8;
    state.key_edit = KEY_F9;
    state.use_audio = use_audio;
    state.last_tick_sec = clock_now_sec();
    state.pulse_on = 1;
    state.last_pulse_sec = state.last_tick_sec;

    int loaded = maps_load_config(&state, state.config_path);
    if (loaded > 0) {
        printf("[CONF] Loaded %d maps from %s\n", loaded, state.config_path);
    } else {
        maps_load_defaults(&state);
        printf("[CONF] Could not load '%s' (using %d built-in defaults)\n",
               state.config_path, state.map_count);
    }

    if (initial_map) {
        int idx = find_map_index(&state, initial_map);
        if (idx >= 0) {
            state.map_index = idx;
        } else {
            fprintf(stderr, "Unknown map '%s', defaulting to %s.\n",
                    initial_map, state.maps[0].map_name);
        }
    }

    spawntimer_apply_map(&state);
    state.remaining_sec = state.interval_sec;

    const map_preset_t *m = &state.maps[state.map_index];
    printf("RtCW Spawntimer running (map=%s, axis=%ds, allies=%ds, enemy=%s)\n",
           m->map_name, m->axis_sec, m->allies_sec,
           state.is_axis_enemy ? "axis" : "allies");

    char display_path[256];
    path_shorten_home(state.config_path, display_path, sizeof(display_path));

    printf("Controls: [F5] sync/reset | [F6] flip enemy team | [F7] cycle map | [F8] reload %s | [F9] edit/add map | [Ctrl+C] quit\n",
           display_path);

    struct pollfd pfd = { .fd = state.input_fd, .events = POLLIN };
    struct input_event ev;

    while (g_running) {
        int ret = poll(&pfd, 1, 50);
        if (ret > 0 && (pfd.revents & POLLIN)) {
            while (read(state.input_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY && ev.value == 1) {
                    if (ev.code == state.key_reset) {
                        spawntimer_reset(&state);
                    } else if (ev.code == state.key_flip_team) {
                        spawntimer_flip_enemy(&state);
                    } else if (ev.code == state.key_cycle_map) {
                        spawntimer_cycle_map(&state);
                    } else if (ev.code == state.key_reload) {
                        spawntimer_reload_maps(&state);
                    } else if (ev.code == state.key_edit) {
                        spawntimer_edit_menu(&state);
                        /* Drain any evdev key events queued while typing in the menu */
                        while (read(state.input_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                        }
                    }
                }
            }
        }
        spawntimer_update(&state, clock_now_sec());
    }

    printf("%s\nExiting.\n", COLOUR_RESET);
    close(fd);
    return 0;
}
