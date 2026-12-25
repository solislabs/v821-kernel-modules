#define _GNU_SOURCE
#include "dap_esp32.h"
#include "dap_art.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <termios.h>
#include <pthread.h>
#include <math.h>

static EspSnapshotProvider g_snap_cb = NULL;
static EspCmdCallback      g_cmd_cb  = NULL;
static volatile int        g_enabled = 1;
static volatile int        g_connected = 0;
static volatile int        g_force_push = 1;

static pthread_mutex_t g_led_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_led_cond = PTHREAD_COND_INITIALIZER;
static uint32_t        g_led_rgb = 0xFFFFFF;
static int             g_led_count = 0;
static int             g_led_pending = 0;

static void pwm_write_str(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd >= 0) {
        (void)write(fd, val, strlen(val));
        close(fd);
    }
}

static void pwm_write_int(int fd, uint32_t val) {
    if (fd < 0) return;
    char buf[16];
    int n = snprintf(buf, sizeof(buf), "%u", (unsigned)val);
    if (n > 0) {
        lseek(fd, 0, SEEK_SET);
        (void)write(fd, buf, (size_t)n);
    }
}

static void *led_worker(void *arg) {
    (void)arg;
    const char *pins[] = { "7", "8", "9" };
    for (int i = 0; i < 3; i++) {
        char p[64];
        snprintf(p, sizeof(p), "/sys/class/pwm/pwmchip0/pwm%s", pins[i]);
        if (access(p, F_OK) != 0) {
            pwm_write_str("/sys/class/pwm/pwmchip0/export", pins[i]);
        }
        snprintf(p, sizeof(p), "/sys/class/pwm/pwmchip0/pwm%s/period", pins[i]);
        pwm_write_str(p, "1000000");
        snprintf(p, sizeof(p), "/sys/class/pwm/pwmchip0/pwm%s/duty_cycle", pins[i]);
        pwm_write_str(p, "0"); /* active-HIGH: 0 = OFF */
        snprintf(p, sizeof(p), "/sys/class/pwm/pwmchip0/pwm%s/enable", pins[i]);
        pwm_write_str(p, "1");
    }

    int fd_r = open("/sys/class/pwm/pwmchip0/pwm7/duty_cycle", O_WRONLY | O_CLOEXEC);
    int fd_g = open("/sys/class/pwm/pwmchip0/pwm8/duty_cycle", O_WRONLY | O_CLOEXEC);
    int fd_b = open("/sys/class/pwm/pwmchip0/pwm9/duty_cycle", O_WRONLY | O_CLOEXEC);

    while (1) {
        pthread_mutex_lock(&g_led_lock);
        while (!g_led_pending) {
            pthread_cond_wait(&g_led_cond, &g_led_lock);
        }
        uint32_t rgb = g_led_rgb;
        int count = g_led_count;
        g_led_pending = 0;
        pthread_mutex_unlock(&g_led_lock);

        float rf = (float)((rgb >> 16) & 0xFF) / 255.0f;
        float gf = (float)((rgb >> 8) & 0xFF) / 255.0f;
        float bf = (float)(rgb & 0xFF) / 255.0f;

        for (int c = 0; c < count; c++) {
            for (int s = 0; s < 40; s++) {
                pthread_mutex_lock(&g_led_lock);
                int abort_now = g_led_pending;
                pthread_mutex_unlock(&g_led_lock);
                if (abort_now) break;

                float t = (float)s / 39.0f;
                float e = 0.5f * (1.0f - cosf(2.0f * 3.14159265f * t));
                float g = e * e; /* perceptual gamma ease in-out */
                /* Active-HIGH LED: 0 = OFF, 1000000 = MAX */
                pwm_write_int(fd_r, (uint32_t)(rf * g * 1000000.0f));
                pwm_write_int(fd_g, (uint32_t)(gf * g * 1000000.0f));
                pwm_write_int(fd_b, (uint32_t)(bf * g * 1000000.0f));
                usleep(22000);
            }
            pwm_write_int(fd_r, 0U);
            pwm_write_int(fd_g, 0U);
            pwm_write_int(fd_b, 0U);
            if (c + 1 < count) usleep(120000);
        }
    }
    return NULL;
}

void led_pulse_async(uint32_t rgb888, int count) {
    if (count <= 0) return;
    pthread_mutex_lock(&g_led_lock);
    g_led_rgb = rgb888;
    g_led_count = count;
    g_led_pending = 1;
    pthread_cond_signal(&g_led_cond);
    pthread_mutex_unlock(&g_led_lock);
}

void esp32_link_set_enabled(int enabled) {
    g_enabled = enabled ? 1 : 0;
}

int esp32_link_is_connected(void) {
    return g_connected;
}

void esp32_link_force_push(void) {
    g_force_push = 1;
}

static int open_acm(void) {
    const char *devs[] = { "/dev/ttyACM0", "/dev/ttyACM1", "/dev/ttyUSB0" };
    for (int i = 0; i < 3; i++) {
        int fd = open(devs[i], O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            struct termios tty;
            if (tcgetattr(fd, &tty) == 0) {
                cfmakeraw(&tty);
                cfsetispeed(&tty, B115200);
                cfsetospeed(&tty, B115200);
                tty.c_cflag |= (CLOCAL | CREAD | CS8);
                tty.c_cflag &= ~(PARENB | CSTOPB | CRTSCTS);
                tcsetattr(fd, TCSANOW, &tty);
            }
            printf("[ESP32] Connected on %s\n", devs[i]);
            fflush(stdout);
            return fd;
        }
    }
    return -1;
}

static int write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    int retries = 0;
    while (off < len) {
        ssize_t w = write(fd, p + off, len - off);
        if (w > 0) {
            off += (size_t)w;
            retries = 0;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            if (++retries > 200) return -1;
            usleep(1000);
        } else {
            return -1;
        }
    }
    return 0;
}

static void json_esc(const char *src, char *dst, size_t sz) {
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 2 < sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') { dst[j++] = '\\'; dst[j++] = (char)c; }
        else if (c >= 0x20) dst[j++] = (char)c;
    }
    dst[j] = '\0';
}

static void *esp32_worker(void *arg) {
    (void)arg;
    int fd = -1;
    int last_track_idx = -99;
    int last_state = -1;
    int last_vol = -1;
    int last_pos = -1;
    int last_cursor = -1;
    uint32_t last_seq = 0;
    char last_qual[48] = "";
    char last_screen[24] = "";

    static AlbumArt565 cur_art;
    memset(&cur_art, 0, sizeof(cur_art));
    cur_art.bg_rgb888 = 0x000000;
    cur_art.accent_rgb888 = 0xFFFFFF;

    char rx_line[512];
    int rx_pos = 0;

    while (1) {
        if (!g_enabled) {
            if (fd >= 0) {
                close(fd);
                fd = -1;
                g_connected = 0;
                printf("[ESP32] Link paused for RFC2217 flashing\n");
                fflush(stdout);
            }
            usleep(250000);
            continue;
        }

        if (fd < 0) {
            fd = open_acm();
            if (fd < 0) {
                g_connected = 0;
                usleep(1000000);
                continue;
            }
            g_connected = 1;
            g_force_push = 1;
            last_track_idx = -99;
        }

        /* 1. Read any incoming @CMD lines from ESP32-C3 */
        char tmp[128];
        ssize_t rn = read(fd, tmp, sizeof(tmp));
        if (rn > 0) {
            for (ssize_t i = 0; i < rn; i++) {
                char c = tmp[i];
                if (c == '\n') {
                    rx_line[rx_pos] = '\0';
                    if (strncmp(rx_line, "@CMD ", 5) == 0 && g_cmd_cb) {
                        g_cmd_cb(rx_line + 5);
                    }
                    rx_pos = 0;
                } else if (c != '\r' && rx_pos < (int)sizeof(rx_line) - 1) {
                    rx_line[rx_pos++] = c;
                }
            }
        } else if (rn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            close(fd);
            fd = -1;
            g_connected = 0;
            continue;
        }

        /* 2. Push @JSON & @IMG565 on change or every 400ms */
        if (g_snap_cb) {
            EspUiSnapshot s;
            memset(&s, 0, sizeof(s));
            g_snap_cb(&s);

            int track_changed = (s.track_idx != last_track_idx && s.track_path[0] != '\0');
            if (track_changed) {
                art_load_for_track(s.track_path, &cur_art);
                led_pulse_async(cur_art.valid ? cur_art.accent_rgb888 : 0xFFFFFF, 1);
            }
            s.bg_rgb888 = cur_art.bg_rgb888;
            s.accent_rgb888 = cur_art.accent_rgb888;

            int dirty = g_force_push || track_changed ||
                        (s.ui_seq != last_seq) ||
                        (s.state != last_state) || (s.vol != last_vol) ||
                        (s.state == 1 && s.pos_sec != last_pos) ||
                        (s.menu_cursor != last_cursor) ||
                        (strcmp(s.quality, last_qual) != 0) ||
                        (strcmp(s.current_screen, last_screen) != 0);

            if (dirty) {
                char et[256], ea[192], ealb[192], euh[128], esl[96], esv[96], efd[128], ept[96];
                static char json[2400];
                char hdr[64];
                json_esc(s.title, et, sizeof(et));
                json_esc(s.artist, ea, sizeof(ea));
                json_esc(s.album, ealb, sizeof(ealb));
                json_esc(s.usb_health, euh, sizeof(euh));
                json_esc(s.set_label, esl, sizeof(esl));
                json_esc(s.set_val, esv, sizeof(esv));
                json_esc(s.files_dir, efd, sizeof(efd));
                json_esc(s.popup_title, ept, sizeof(ept));

                const char *st_str = (s.state == 1) ? "playing" : (s.state == 2) ? "paused" : "stopped";
                int jlen = snprintf(json, sizeof(json),
                    "{\"current_screen\":\"%s\",\"nav_dir\":%d,\"state\":\"%s\",\"title\":\"%s\",\"artist\":\"%s\",\"pos\":%d,\"dur\":%d,\"vol\":%d,\"mix\":%d,\"tape_fx\":%d,\"lufs_on\":%d,\"bg_style\":%d,\"scrub\":%d,\"eq_profile\":%d,\"eq_band\":%d,\"eq_edit_tr\":%d,\"track_eq\":%d,\"eq_vals\":[%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f],\"fav\":%d,\"cursor\":%d,\"quality\":\"%s\",\"q_bits\":%d,\"q_cutoff\":%d,\"bg\":\"#%06X\",\"accent\":\"#%06X\"",
                    s.current_screen, s.nav_dir, st_str, et, ea, s.pos_sec, s.dur_sec, s.vol,
                    s.mix_mode, s.tape_fx, s.lufs_on, s.bg_style, s.scrub_dir,
                    s.eq_profile, s.eq_band, s.eq_edit_track, s.track_eq,
                    s.eq_vals[0], s.eq_vals[1], s.eq_vals[2], s.eq_vals[3],
                    s.eq_vals[4], s.eq_vals[5], s.eq_vals[6],
                    s.fav, s.menu_cursor, s.quality, s.q_bits, s.q_cutoff,
                    (unsigned)s.bg_rgb888, (unsigned)s.accent_rgb888);

                if (strcmp(s.current_screen, "settings") == 0) {
                    jlen += snprintf(json + jlen, sizeof(json) - (size_t)jlen,
                        ",\"set_idx\":%d,\"set_label\":\"%s\",\"set_val\":\"%s\"",
                        s.set_idx, esl, esv);
                } else if (strcmp(s.current_screen, "stats") == 0) {
                    jlen += snprintf(json + jlen, sizeof(json) - (size_t)jlen,
                        ",\"usb_health\":\"%s\",\"lufs_chk\":%d,\"lufs_val\":%.1f,\"rep\":%d,\"skip\":%d,\"tr\":%d,\"tot\":%d,\"alb\":%d",
                        euh, s.lufs_checked, s.lufs_val, s.repeat_today, s.skip_score,
                        s.trash_flag, s.total_tracks, s.total_albums);
                } else if (strcmp(s.current_screen, "library") == 0 || strcmp(s.current_screen, "files") == 0) {
                    jlen += snprintf(json + jlen, sizeof(json) - (size_t)jlen,
                        ",\"lib_tab\":%d,\"l_cur\":%d,\"l_tot\":%d,\"l_off\":%d,\"f_dir\":\"%s\",\"popup\":%d,\"p_cur\":%d,\"p_title\":\"%s\",\"items\":[",
                        s.lib_tab, s.list_cursor, s.list_total, s.list_offset, efd,
                        s.popup_mode, s.popup_cursor, ept);
                    for (int i = 0; i < s.list_count && i < ESP_MAX_LIST_ITEMS && jlen < (int)sizeof(json) - 128; i++) {
                        char ei[128];
                        json_esc(s.items[i].label, ei, sizeof(ei));
                        jlen += snprintf(json + jlen, sizeof(json) - (size_t)jlen,
                            "%s{\"t\":\"%s\",\"d\":%d,\"tr\":%d}",
                            i > 0 ? "," : "", ei, s.items[i].is_dir, s.items[i].is_trash);
                    }
                    jlen += snprintf(json + jlen, sizeof(json) - (size_t)jlen, "]");
                }
                jlen += snprintf(json + jlen, sizeof(json) - (size_t)jlen, "}\n");

                int hlen = snprintf(hdr, sizeof(hdr), "@JSON %d\n", jlen);
                if (write_all(fd, hdr, (size_t)hlen) < 0 || write_all(fd, json, (size_t)jlen) < 0) {
                    close(fd); fd = -1; g_connected = 0; continue;
                }

                if ((track_changed || g_force_push) && cur_art.valid) {
                    int ilen = snprintf(hdr, sizeof(hdr), "@IMG565 %d %d %d\n", ART_W, ART_H, ART_BYTES);
                    if (write_all(fd, hdr, (size_t)ilen) < 0 ||
                        write_all(fd, cur_art.pixels_swap565, ART_BYTES) < 0) {
                        close(fd); fd = -1; g_connected = 0; continue;
                    }
                }

                last_track_idx = s.track_idx;
                last_state = s.state;
                last_vol = s.vol;
                last_pos = s.pos_sec;
                last_cursor = s.menu_cursor;
                last_seq = s.ui_seq;
                snprintf(last_qual, sizeof(last_qual), "%s", s.quality);
                snprintf(last_screen, sizeof(last_screen), "%s", s.current_screen);
                g_force_push = 0;
            }
        }
        usleep(60000);
    }
    return NULL;
}

void esp32_link_start(EspSnapshotProvider snap_cb, EspCmdCallback cmd_cb) {
    g_snap_cb = snap_cb;
    g_cmd_cb = cmd_cb;

    pthread_t lth;
    pthread_attr_t lattr;
    pthread_attr_init(&lattr);
    pthread_attr_setdetachstate(&lattr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&lattr, 64 * 1024);
    pthread_create(&lth, &lattr, led_worker, NULL);
    pthread_attr_destroy(&lattr);
    led_pulse_async(0xFFFFFF, 2);

    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 256 * 1024);
    pthread_create(&th, &attr, esp32_worker, NULL);
    pthread_attr_destroy(&attr);
}
