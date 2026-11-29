/*
 * keysound.c — blazing-fast key-triggered sound player for Linux
 *
 * Reads keyboard events straight from /dev/input/eventN (raw evdev,
 * no X11/Wayland/generic input libraries in the way) and plays a
 * pre-loaded WAV clip through a persistent ALSA PCM handle. Because
 * the audio device is opened once and the PCM data is already sitting
 * in RAM, there is no per-press process-spawn or file-decode overhead
 * — the trigger-to-sound latency is typically low single-digit
 * milliseconds.
 *
 * Dynamic keyboard discovery & hotplug:
 *   1. Primary scan uses sysfs (/sys/class/input/event*) to pre-filter
 *      candidates without opening unrelated devices, then verifies
 *      keyboard capabilities via ioctl(EVIOCGBIT).
 *   2. If sysfs finds no keyboards, prompts before falling back to a
 *      wider direct /dev/input/event* ioctl scan (or runs automatically
 *      with --full-scan).
 *   3. Classifies keyboards by bus type and prioritizes external
 *      keyboards (USB/Bluetooth) over internal keyboards (i8042/I2C/host).
 *   4. Watches /dev/input via inotify to auto-switch between external
 *      and internal keyboards on plug/unplug (configurable via CLI flags).
 *
 * A new key-down always cuts off whatever's still playing and restarts
 * the clip from the top immediately.
 *
 * Build:
 *   make   (or: gcc -O2 -o keysound keysound.c -lasound)
 */

#define _DEFAULT_SOURCE

#include <alloca.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/input.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <alsa/asoundlib.h>

#define MAX_KBDS 64

typedef struct {
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits_per_sample;
    uint8_t *data;
    uint32_t data_size;
} wav_t;

typedef enum {
    TIER_VIRTUAL = 0,
    TIER_INTERNAL = 1,
    TIER_EXTERNAL = 2
} kbd_tier_t;

typedef struct {
    char path[PATH_MAX];
    char name[256];
    uint16_t bustype;
    kbd_tier_t tier;
    int fd;
    int active;
} kbd_dev_t;

typedef struct {
    kbd_dev_t items[MAX_KBDS];
    size_t count;
    int perm_denied;
} kbd_list_t;

typedef struct {
    const char *wav_path;
    const char *pcm_device;
    const char *explicit_dev;
    int full_scan;
    int listen_all;
    int auto_switch;
    int list_only;
} cli_opts_t;

static volatile sig_atomic_t keep_running = 1;

static void on_signal(int sig) {
    (void)sig;
    keep_running = 0;
}

/* Minimal, dependency-free reader for uncompressed PCM WAV files. */
static int load_wav(const char *path, wav_t *w) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror("fopen wav"); return -1; }

    uint8_t hdr[12];
    if (fread(hdr, 1, 12, f) != 12 || memcmp(hdr, "RIFF", 4) != 0 || memcmp(hdr + 8, "WAVE", 4) != 0) {
        fprintf(stderr, "Not a RIFF/WAVE file: %s\n", path);
        fclose(f);
        return -1;
    }

    uint16_t audio_format = 0;
    int have_fmt = 0, have_data = 0;

    while (!have_data) {
        uint8_t chunk_hdr[8];
        if (fread(chunk_hdr, 1, 8, f) != 8) break;
        char id[5] = {0};
        memcpy(id, chunk_hdr, 4);
        uint32_t size = (uint32_t)chunk_hdr[4] | ((uint32_t)chunk_hdr[5] << 8) |
                        ((uint32_t)chunk_hdr[6] << 16) | ((uint32_t)chunk_hdr[7] << 24);

        if (memcmp(id, "fmt ", 4) == 0) {
            uint8_t fmt[16];
            if (size < 16 || fread(fmt, 1, 16, f) != 16) { fclose(f); return -1; }
            audio_format       = (uint16_t)(fmt[0] | (fmt[1] << 8));
            w->channels        = (uint16_t)(fmt[2] | (fmt[3] << 8));
            w->sample_rate     = (uint32_t)fmt[4] | ((uint32_t)fmt[5] << 8) |
                                 ((uint32_t)fmt[6] << 16) | ((uint32_t)fmt[7] << 24);
            w->bits_per_sample = (uint16_t)(fmt[14] | (fmt[15] << 8));
            if (size > 16) fseek(f, (long)(size - 16), SEEK_CUR);
            have_fmt = 1;
        } else if (memcmp(id, "data", 4) == 0) {
            w->data = malloc(size);
            if (!w->data) { fclose(f); return -1; }
            if (fread(w->data, 1, size, f) != size) { free(w->data); w->data = NULL; fclose(f); return -1; }
            w->data_size = size;
            have_data = 1;
        } else {
            fseek(f, (long)(size + (size & 1)), SEEK_CUR);
        }
    }
    fclose(f);

    if (!have_fmt || !have_data) {
        fprintf(stderr, "Missing fmt/data chunk in %s\n", path);
        free(w->data);
        w->data = NULL;
        return -1;
    }
    if (audio_format != 1 /* WAVE_FORMAT_PCM */) {
        fprintf(stderr,
            "Only uncompressed PCM WAV is supported (got format code %u).\n"
            "Convert with:  ffmpeg -i in.mp3 -ar 48000 -ac 2 -sample_fmt s16 out.wav\n",
            audio_format);
        free(w->data);
        w->data = NULL;
        return -1;
    }
    if (w->channels == 0 || w->sample_rate == 0 || (w->bits_per_sample % 8) != 0) {
        fprintf(stderr, "Invalid WAV parameters in %s\n", path);
        free(w->data);
        w->data = NULL;
        return -1;
    }
    return 0;
}

static snd_pcm_format_t alsa_format_for(uint16_t bits) {
    switch (bits) {
        case 8:  return SND_PCM_FORMAT_U8;
        case 16: return SND_PCM_FORMAT_S16_LE;
        case 24: return SND_PCM_FORMAT_S24_3LE;
        case 32: return SND_PCM_FORMAT_S32_LE;
        default: return SND_PCM_FORMAT_UNKNOWN;
    }
}

static int test_bit(const uint8_t *bits, size_t bit) {
    return (bits[bit / 8] & (1u << (bit % 8))) != 0;
}

static const char *tier_label(kbd_tier_t tier) {
    switch (tier) {
        case TIER_EXTERNAL: return "external";
        case TIER_INTERNAL: return "internal";
        default:            return "virtual";
    }
}

static kbd_tier_t classify_bustype(uint16_t bustype) {
    switch (bustype) {
        case BUS_USB:
        case BUS_BLUETOOTH:
        case BUS_HIL:
        case BUS_RS232:
            return TIER_EXTERNAL;
        case BUS_VIRTUAL:
        case 0:
            return TIER_VIRTUAL;
        default:
            /* BUS_I8042, BUS_I2C, BUS_HOST, BUS_ISA, BUS_SPI, etc. */
            return TIER_INTERNAL;
    }
}

static int is_event_node_name(const char *name) {
    if (strncmp(name, "event", 5) != 0 || !isdigit((unsigned char)name[5])) return 0;
    for (const char *p = name + 5; *p; p++) {
        if (!isdigit((unsigned char)*p)) return 0;
    }
    return 1;
}

static long event_number(const char *path) {
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    if (strncmp(base, "event", 5) == 0 && isdigit((unsigned char)base[5])) {
        return strtol(base + 5, NULL, 10);
    }
    return LONG_MAX;
}

/* Verify that an open evdev fd represents a typing keyboard (not a mouse,
 * touchpad, power button, WMI hotkey interface, or media-only subdevice). */
static int is_keyboard_fd(int fd) {
    static const unsigned int alpha_keys[] = {
        KEY_Q, KEY_W, KEY_E, KEY_R, KEY_T, KEY_Y, KEY_U, KEY_I, KEY_O, KEY_P,
        KEY_A, KEY_S, KEY_D, KEY_F, KEY_G, KEY_H, KEY_J, KEY_K, KEY_L,
        KEY_Z, KEY_X, KEY_C, KEY_V, KEY_B, KEY_N, KEY_M
    };
    uint8_t ev_bits[(EV_MAX / 8) + 1] = {0};
    uint8_t key_bits[(KEY_MAX / 8) + 1] = {0};

    if (ioctl(fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0) return 0;
    if (!test_bit(ev_bits, EV_KEY)) return 0;
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(key_bits)), key_bits) < 0) return 0;

    if (!test_bit(key_bits, KEY_ENTER) || !test_bit(key_bits, KEY_SPACE)) return 0;

    int alpha_count = 0;
    for (size_t i = 0; i < sizeof(alpha_keys) / sizeof(alpha_keys[0]); i++) {
        if (test_bit(key_bits, alpha_keys[i])) alpha_count++;
    }
    return alpha_count >= 20;
}

static int probe_keyboard_node(const char *devpath, kbd_dev_t *out, int *perm_denied) {
    int fd = open(devpath, O_RDONLY | O_NONBLOCK);
    if (fd < 0) {
        if (errno == EACCES && perm_denied) *perm_denied = 1;
        return -1;
    }

    if (!is_keyboard_fd(fd)) {
        close(fd);
        return -1;
    }

    memset(out, 0, sizeof(*out));
    snprintf(out->path, sizeof(out->path), "%s", devpath);

    struct input_id id = {0};
    if (ioctl(fd, EVIOCGID, &id) == 0) {
        out->bustype = id.bustype;
        out->tier = classify_bustype(id.bustype);
    } else {
        out->tier = TIER_VIRTUAL;
    }

    if (ioctl(fd, EVIOCGNAME(sizeof(out->name)), out->name) < 0 || out->name[0] == '\0') {
        snprintf(out->name, sizeof(out->name), "Unknown keyboard");
    }
    out->fd = -1;
    out->active = 0;

    close(fd);
    return 0;
}

static int read_small_file(const char *path, char *buf, size_t buf_sz) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, buf_sz - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return 0;
}

/* Pre-filter using world-readable sysfs capability bitmasks before opening
 * /dev/input/eventN. Returns 1 if candidate, 0 if not a keyboard, -1 if
 * sysfs capability files are unavailable. */
static int sysfs_may_be_keyboard(const char *evname) {
    char p[PATH_MAX];
    char buf[1024];

    snprintf(p, sizeof(p), "/sys/class/input/%s/device/capabilities/ev", evname);
    if (read_small_file(p, buf, sizeof(buf)) != 0) return -1;
    unsigned long long ev_mask = strtoull(buf, NULL, 16);
    if ((ev_mask & (1ULL << EV_KEY)) == 0) return 0;

    snprintf(p, sizeof(p), "/sys/class/input/%s/device/capabilities/key", evname);
    if (read_small_file(p, buf, sizeof(buf)) != 0) return -1;

    /* Rightmost whitespace-separated hex word holds bits 0..(BITS_PER_LONG-1),
     * which covers KEY_ESC, KEY_1..0, KEY_Q..P, KEY_ENTER, KEY_A, etc. */
    size_t len = strlen(buf);
    while (len > 0 && isspace((unsigned char)buf[len - 1])) buf[--len] = '\0';
    if (len == 0) return 0;

    const char *last_word = strrchr(buf, ' ');
    last_word = last_word ? last_word + 1 : buf;
    unsigned long long low_keys = strtoull(last_word, NULL, 16);
    return low_keys != 0 ? 1 : 0;
}

static int find_keyboard_index(const kbd_list_t *list, const char *path) {
    for (size_t i = 0; i < list->count; i++) {
        if (strcmp(list->items[i].path, path) == 0) return (int)i;
    }
    return -1;
}

static int find_keyboard_by_fd(const kbd_list_t *list, int fd) {
    for (size_t i = 0; i < list->count; i++) {
        if (list->items[i].fd == fd) return (int)i;
    }
    return -1;
}

static int cmp_kbd(const void *a, const void *b) {
    const kbd_dev_t *ka = (const kbd_dev_t *)a;
    const kbd_dev_t *kb = (const kbd_dev_t *)b;
    if (ka->tier != kb->tier) return (int)kb->tier - (int)ka->tier;
    long na = event_number(ka->path);
    long nb = event_number(kb->path);
    if (na < nb) return -1;
    if (na > nb) return 1;
    return strcmp(ka->path, kb->path);
}

static void add_keyboard_sorted(kbd_list_t *list, const kbd_dev_t *dev) {
    if (find_keyboard_index(list, dev->path) >= 0) return;
    if (list->count >= MAX_KBDS) return;
    list->items[list->count++] = *dev;
    qsort(list->items, list->count, sizeof(list->items[0]), cmp_kbd);
}

static void remove_keyboard_at(kbd_list_t *list, size_t idx) {
    if (idx >= list->count) return;
    if (list->items[idx].fd >= 0) {
        close(list->items[idx].fd);
        list->items[idx].fd = -1;
    }
    for (size_t i = idx; i + 1 < list->count; i++) {
        list->items[i] = list->items[i + 1];
    }
    list->count--;
}

static void close_all_keyboards(kbd_list_t *list) {
    for (size_t i = 0; i < list->count; i++) {
        if (list->items[i].fd >= 0) {
            close(list->items[i].fd);
            list->items[i].fd = -1;
            list->items[i].active = 0;
        }
    }
}

static int scan_sysfs_keyboards(kbd_list_t *list) {
    DIR *dir = opendir("/sys/class/input");
    if (!dir) return -1;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!is_event_node_name(ent->d_name)) continue;
        if (sysfs_may_be_keyboard(ent->d_name) != 1) continue;

        char devpath[PATH_MAX];
        snprintf(devpath, sizeof(devpath), "/dev/input/%s", ent->d_name);

        kbd_dev_t dev;
        if (probe_keyboard_node(devpath, &dev, &list->perm_denied) == 0) {
            add_keyboard_sorted(list, &dev);
        }
    }
    closedir(dir);
    return 0;
}

static int scan_direct_keyboards(kbd_list_t *list) {
    DIR *dir = opendir("/dev/input");
    if (!dir) return -1;

    struct dirent *ent;
    while ((ent = readdir(dir)) != NULL) {
        if (!is_event_node_name(ent->d_name)) continue;

        char devpath[PATH_MAX];
        snprintf(devpath, sizeof(devpath), "/dev/input/%s", ent->d_name);

        kbd_dev_t dev;
        if (probe_keyboard_node(devpath, &dev, &list->perm_denied) == 0) {
            add_keyboard_sorted(list, &dev);
        }
    }
    closedir(dir);
    return 0;
}

static int prompt_for_direct_scan(void) {
    if (!isatty(STDIN_FILENO)) {
        fprintf(stderr,
                "No keyboard found via sysfs (stdin is not interactive; "
                "re-run with --full-scan or --device).\n");
        return 0;
    }

    fprintf(stderr,
            "No keyboard found via sysfs. Perform a wider direct scan of "
            "/dev/input/event*? [y/N]: ");
    fflush(stderr);

    char ans[32];
    if (!fgets(ans, sizeof(ans), stdin)) return 0;
    return (ans[0] == 'y' || ans[0] == 'Y');
}

/* Synchronize open keyboard file descriptors with the active policy.
 * Returns the number of currently active open keyboards. */
static size_t sync_active_keyboards(kbd_list_t *list, const cli_opts_t *opts, int initial) {
    for (;;) {
        int want[MAX_KBDS] = {0};

        if (list->count > 0) {
            if (opts->listen_all) {
                for (size_t i = 0; i < list->count; i++) want[i] = 1;
            } else if (!initial && !opts->auto_switch) {
                for (size_t i = 0; i < list->count; i++) {
                    if (list->items[i].active && list->items[i].fd >= 0) want[i] = 1;
                }
            } else {
                /* Default priority policy: activate all keyboards in the highest
                 * available tier (external > internal > virtual). */
                kbd_tier_t top_tier = TIER_VIRTUAL;
                for (size_t i = 0; i < list->count; i++) {
                    if (list->items[i].tier > top_tier) top_tier = list->items[i].tier;
                }
                for (size_t i = 0; i < list->count; i++) {
                    if (list->items[i].tier == top_tier) want[i] = 1;
                }
            }
        }

        for (size_t i = 0; i < list->count; i++) {
            if (!want[i] && list->items[i].fd >= 0) {
                close(list->items[i].fd);
                list->items[i].fd = -1;
                list->items[i].active = 0;
            }
        }

        size_t active_count = 0;
        int removed_stale = 0;
        for (size_t i = 0; i < list->count; i++) {
            if (!want[i]) continue;
            if (list->items[i].fd < 0) {
                int fd = open(list->items[i].path, O_RDONLY | O_NONBLOCK);
                if (fd < 0) {
                    int err = errno;
                    fprintf(stderr, "Cannot open %s (%s): %s\n",
                            list->items[i].path, list->items[i].name, strerror(err));
                    if (err == ENOENT || err == ENODEV) {
                        remove_keyboard_at(list, i);
                        removed_stale = 1;
                        break;
                    }
                    continue;
                }
                list->items[i].fd = fd;
                list->items[i].active = 1;
                fprintf(stderr, "%s %s keyboard: %s (%s)\n",
                        initial ? "Listening on" : "Switched to",
                        tier_label(list->items[i].tier),
                        list->items[i].path, list->items[i].name);
            }
            active_count++;
        }

        if (!removed_stale) return active_count;
    }
}

static int handle_inotify_events(int ifd, kbd_list_t *list, int use_direct_fallback) {
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    int changed = 0;

    for (;;) {
        ssize_t n = read(ifd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            return changed;
        }
        if (n == 0) break;

        for (char *ptr = buf; ptr < buf + n;) {
            const struct inotify_event *ev = (const struct inotify_event *)ptr;
            ptr += sizeof(*ev) + ev->len;

            if (ev->len == 0 || !is_event_node_name(ev->name)) continue;

            char devpath[PATH_MAX];
            snprintf(devpath, sizeof(devpath), "/dev/input/%s", ev->name);

            if (ev->mask & IN_DELETE) {
                int idx = find_keyboard_index(list, devpath);
                if (idx >= 0) {
                    fprintf(stderr, "Disconnected %s keyboard: %s (%s)\n",
                            tier_label(list->items[idx].tier),
                            list->items[idx].path, list->items[idx].name);
                    remove_keyboard_at(list, (size_t)idx);
                    changed = 1;
                }
            } else if (ev->mask & (IN_CREATE | IN_ATTRIB)) {
                if (find_keyboard_index(list, devpath) >= 0) continue;

                int sysfs_ok = sysfs_may_be_keyboard(ev->name);
                if (sysfs_ok == 0) continue;
                if (sysfs_ok < 0 && !use_direct_fallback) continue;

                kbd_dev_t dev;
                int perm_denied = 0;
                if (probe_keyboard_node(devpath, &dev, &perm_denied) == 0) {
                    add_keyboard_sorted(list, &dev);
                    fprintf(stderr, "Detected %s keyboard: %s (%s)\n",
                            tier_label(dev.tier), dev.path, dev.name);
                    changed = 1;
                } else if (perm_denied && (ev->mask & IN_ATTRIB)) {
                    fprintf(stderr, "Permission denied opening hotplugged keyboard %s\n", devpath);
                }
            }
        }
    }
    return changed;
}

static int is_input_device_arg(const char *arg) {
    if (strncmp(arg, "/dev/input/", 11) == 0) return 1;
    struct stat st;
    return (stat(arg, &st) == 0 && S_ISCHR(st.st_mode));
}

static void print_usage(const char *prog) {
    fprintf(stderr,
        "Usage:\n"
        "  %s [options] <sound.wav> [pcm-device]\n"
        "  %s [options] </dev/input/eventN> <sound.wav> [pcm-device]\n"
        "  %s --list [--full-scan]\n\n"
        "Options:\n"
        "  -d, --device <path>    Listen only to a specific input device\n"
        "  -a, --all              Listen to all detected keyboards simultaneously\n"
        "  -S, --no-auto-switch   Do not auto-switch between external and internal on hotplug\n"
        "  -f, --full-scan        Fall back to direct /dev/input/event* scan without prompting\n"
        "  -l, --list             List detected keyboards and exit\n"
        "  -h, --help             Show this help message\n",
        prog, prog, prog);
}

static int parse_cli(int argc, char **argv, cli_opts_t *opts) {
    memset(opts, 0, sizeof(*opts));
    opts->pcm_device = "default";
    opts->auto_switch = 1;

    const char *pos[3] = {0};
    int npos = 0;

    for (int i = 1; i < argc; i++) {
        const char *arg = argv[i];
        if (strcmp(arg, "-h") == 0 || strcmp(arg, "--help") == 0) {
            print_usage(argv[0]);
            return 1;
        } else if (strcmp(arg, "-f") == 0 || strcmp(arg, "--full-scan") == 0) {
            opts->full_scan = 1;
        } else if (strcmp(arg, "-a") == 0 || strcmp(arg, "--all") == 0) {
            opts->listen_all = 1;
        } else if (strcmp(arg, "-S") == 0 || strcmp(arg, "--no-auto-switch") == 0) {
            opts->auto_switch = 0;
        } else if (strcmp(arg, "-l") == 0 || strcmp(arg, "--list") == 0) {
            opts->list_only = 1;
        } else if (strcmp(arg, "-d") == 0 || strcmp(arg, "--device") == 0) {
            if (i + 1 >= argc) {
                fprintf(stderr, "Missing argument for %s\n", arg);
                return -1;
            }
            opts->explicit_dev = argv[++i];
        } else if (arg[0] == '-') {
            fprintf(stderr, "Unknown option: %s\n", arg);
            print_usage(argv[0]);
            return -1;
        } else {
            if (npos >= 3) {
                print_usage(argv[0]);
                return -1;
            }
            pos[npos++] = arg;
        }
    }

    if (opts->list_only) return 0;

    if (!opts->explicit_dev && npos >= 2 && is_input_device_arg(pos[0])) {
        opts->explicit_dev = pos[0];
        opts->wav_path = pos[1];
        if (npos == 3) opts->pcm_device = pos[2];
    } else if (npos >= 1 && npos <= 2) {
        opts->wav_path = pos[0];
        if (npos == 2) opts->pcm_device = pos[1];
    } else {
        print_usage(argv[0]);
        return -1;
    }

    return 0;
}

static int discover_keyboards(kbd_list_t *list, const cli_opts_t *opts, int *used_direct) {
    memset(list, 0, sizeof(*list));
    *used_direct = 0;

    if (opts->explicit_dev) {
        kbd_dev_t dev;
        memset(&dev, 0, sizeof(dev));
        snprintf(dev.path, sizeof(dev.path), "%s", opts->explicit_dev);
        int fd = open(dev.path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) {
            fprintf(stderr, "open('%s') failed: %s\n", dev.path, strerror(errno));
            fprintf(stderr, "You need read access to the input device: run as root, "
                            "or add yourself to the 'input' group.\n");
            return -1;
        }
        struct input_id id = {0};
        if (ioctl(fd, EVIOCGID, &id) == 0) {
            dev.bustype = id.bustype;
            dev.tier = classify_bustype(id.bustype);
        } else {
            dev.tier = TIER_INTERNAL;
        }
        if (ioctl(fd, EVIOCGNAME(sizeof(dev.name)), dev.name) < 0 || dev.name[0] == '\0') {
            snprintf(dev.name, sizeof(dev.name), "Explicit input device");
        }
        dev.fd = -1;
        dev.active = 0;
        close(fd);
        add_keyboard_sorted(list, &dev);
        return 0;
    }

    scan_sysfs_keyboards(list);
    if (list->count == 0) {
        if (opts->full_scan || prompt_for_direct_scan()) {
            *used_direct = 1;
            scan_direct_keyboards(list);
        } else {
            return -1;
        }
    }

    if (list->count == 0) {
        if (list->perm_denied) {
            fprintf(stderr,
                    "No accessible keyboards found (permission denied on /dev/input/event*).\n"
                    "Add yourself to the 'input' group (sudo usermod -aG input \"$USER\" "
                    "and re-login) or run with sudo.\n");
        } else {
            fprintf(stderr, "No keyboards detected.\n");
        }
        return -1;
    }

    return 0;
}

static int setup_alsa(const char *pcm_device, const wav_t *wav, snd_pcm_t **out_pcm) {
    snd_pcm_format_t fmt = alsa_format_for(wav->bits_per_sample);
    if (fmt == SND_PCM_FORMAT_UNKNOWN) {
        fprintf(stderr, "Unsupported bit depth: %u\n", wav->bits_per_sample);
        return -1;
    }

    snd_pcm_t *pcm = NULL;
    int rc = snd_pcm_open(&pcm, pcm_device, SND_PCM_STREAM_PLAYBACK, 0);
    if (rc < 0) {
        fprintf(stderr, "Cannot open ALSA device '%s': %s\n", pcm_device, snd_strerror(rc));
        return -1;
    }

    snd_pcm_hw_params_t *hw;
    snd_pcm_hw_params_alloca(&hw);
    snd_pcm_hw_params_any(pcm, hw);
    snd_pcm_hw_params_set_access(pcm, hw, SND_PCM_ACCESS_RW_INTERLEAVED);
    snd_pcm_hw_params_set_format(pcm, hw, fmt);
    snd_pcm_hw_params_set_channels(pcm, hw, wav->channels);
    unsigned int rate = wav->sample_rate;
    snd_pcm_hw_params_set_rate_near(pcm, hw, &rate, 0);

    /* Small period = low latency; buffer sized to give the refill loop
     * headroom against scheduler jitter. Raise either if you hear crackling. */
    snd_pcm_uframes_t period_size = 128;
    snd_pcm_hw_params_set_period_size_near(pcm, hw, &period_size, 0);
    snd_pcm_uframes_t buffer_size = 4096;
    snd_pcm_hw_params_set_buffer_size_near(pcm, hw, &buffer_size);

    if ((rc = snd_pcm_hw_params(pcm, hw)) < 0) {
        fprintf(stderr, "Failed to set ALSA hw params: %s\n", snd_strerror(rc));
        snd_pcm_close(pcm);
        return -1;
    }

    /* Non-blocking: snd_pcm_writei() returns -EAGAIN instead of blocking
     * when the buffer's full, so we're never stuck feeding the tail end
     * of one clip and unable to react to the next keypress. */
    snd_pcm_nonblock(pcm, 1);
    snd_pcm_prepare(pcm);
    *out_pcm = pcm;
    return 0;
}

int main(int argc, char **argv) {
    cli_opts_t opts;
    int parse_rc = parse_cli(argc, argv, &opts);
    if (parse_rc != 0) return (parse_rc > 0) ? 0 : 1;

    kbd_list_t kbds;
    int used_direct = 0;
    if (discover_keyboards(&kbds, &opts, &used_direct) != 0) return 1;

    if (opts.list_only) {
        for (size_t i = 0; i < kbds.count; i++) {
            printf("%-20s [%-8s bus=0x%04x] %s\n",
                   kbds.items[i].path,
                   tier_label(kbds.items[i].tier),
                   kbds.items[i].bustype,
                   kbds.items[i].name);
        }
        return 0;
    }

    wav_t wav = {0};
    if (load_wav(opts.wav_path, &wav) != 0) return 1;

    snd_pcm_t *pcm = NULL;
    if (setup_alsa(opts.pcm_device, &wav, &pcm) != 0) {
        free(wav.data);
        return 1;
    }

    unsigned int bytes_per_frame = wav.channels * (wav.bits_per_sample / 8);
    snd_pcm_uframes_t total_frames = wav.data_size / bytes_per_frame;

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    if (sync_active_keyboards(&kbds, &opts, 1) == 0) {
        fprintf(stderr, "Failed to open any detected keyboard.\n");
        snd_pcm_close(pcm);
        free(wav.data);
        return 1;
    }

    int inotify_fd = -1;
    if (!opts.explicit_dev) {
        inotify_fd = inotify_init1(IN_NONBLOCK);
        if (inotify_fd >= 0) {
            if (inotify_add_watch(inotify_fd, "/dev/input", IN_CREATE | IN_ATTRIB | IN_DELETE) < 0) {
                close(inotify_fd);
                inotify_fd = -1;
            }
        }
    }

    const uint8_t *play_ptr = NULL;
    snd_pcm_uframes_t frames_left = 0;

    while (keep_running) {
        struct pollfd pfds[1 + MAX_KBDS];
        nfds_t nfds = 0;
        nfds_t kbd_pfd_start = 0;

        if (inotify_fd >= 0) {
            pfds[nfds].fd = inotify_fd;
            pfds[nfds].events = POLLIN;
            pfds[nfds].revents = 0;
            nfds++;
            kbd_pfd_start = 1;
        }

        for (size_t i = 0; i < kbds.count; i++) {
            if (kbds.items[i].active && kbds.items[i].fd >= 0) {
                pfds[nfds].fd = kbds.items[i].fd;
                pfds[nfds].events = POLLIN;
                pfds[nfds].revents = 0;
                nfds++;
            }
        }

        if (nfds == 0) break;

        /* While playing, wake up often to keep the ALSA buffer topped up;
         * while idle, block indefinitely instead of spinning. */
        int timeout_ms = (frames_left > 0) ? 5 : -1;
        int pr = poll(pfds, nfds, timeout_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            perror("poll");
            break;
        }

        int topology_changed = 0;

        if (pr > 0) {
            /* Drain active keyboard fds first, looking up each fd dynamically
             * so removals cannot shift pending indices. */
            for (nfds_t idx = kbd_pfd_start; idx < nfds; idx++) {
                short rev = pfds[idx].revents;
                if (rev == 0) continue;

                int fd = pfds[idx].fd;
                int disconnected = 0;

                if (rev & POLLIN) {
                    struct input_event ev;
                    for (;;) {
                        ssize_t n = read(fd, &ev, sizeof(ev));
                        if (n == (ssize_t)sizeof(ev)) {
                            if (ev.type == EV_KEY && ev.value == 1) { /* 0=up, 1=down, 2=autorepeat */
                                snd_pcm_drop(pcm);
                                snd_pcm_prepare(pcm);
                                play_ptr = wav.data;
                                frames_left = total_frames;
                            }
                        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                            break;
                        } else {
                            disconnected = 1;
                            break;
                        }
                    }
                }
                if (!disconnected && (rev & (POLLERR | POLLHUP | POLLNVAL))) {
                    disconnected = 1;
                }

                if (disconnected) {
                    int kidx = find_keyboard_by_fd(&kbds, fd);
                    if (kidx >= 0) {
                        fprintf(stderr, "Disconnected %s keyboard: %s (%s)\n",
                                tier_label(kbds.items[kidx].tier),
                                kbds.items[kidx].path, kbds.items[kidx].name);
                        remove_keyboard_at(&kbds, (size_t)kidx);
                        topology_changed = 1;
                    }
                }
            }

            if (inotify_fd >= 0 && (pfds[0].revents & POLLIN)) {
                if (handle_inotify_events(inotify_fd, &kbds, used_direct || opts.full_scan)) {
                    topology_changed = 1;
                }
            }
        }

        if (topology_changed) {
            size_t remaining = sync_active_keyboards(&kbds, &opts, 0);
            if (remaining == 0) {
                if (opts.explicit_dev || !opts.auto_switch || inotify_fd < 0) {
                    fprintf(stderr, "No active keyboards remaining. Exiting.\n");
                    break;
                }
                fprintf(stderr, "No keyboards connected; waiting for a keyboard (Ctrl+C to quit)...\n");
            }
        }

        if (frames_left > 0) {
            snd_pcm_sframes_t written = snd_pcm_writei(pcm, play_ptr, frames_left);
            if (written == -EAGAIN) {
                /* buffer's full for now — try again next time round the loop */
            } else if (written < 0) {
                written = snd_pcm_recover(pcm, (int)written, 1);
                if (written < 0) {
                    fprintf(stderr, "write error: %s\n", snd_strerror((int)written));
                }
            } else if (written > 0) {
                play_ptr    += (size_t)written * bytes_per_frame;
                frames_left -= (snd_pcm_uframes_t)written;
            }
        }
    }

    if (inotify_fd >= 0) close(inotify_fd);
    close_all_keyboards(&kbds);
    snd_pcm_close(pcm);
    free(wav.data);
    return 0;
}
