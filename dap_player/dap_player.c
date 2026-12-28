#define _FILE_OFFSET_BITS 64
#define _LARGEFILE64_SOURCE
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pthread.h>
#include <fcntl.h>
#include <dirent.h>
#include <signal.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sched.h>
#include <math.h>

#define DR_FLAC_IMPLEMENTATION
#include "dr_flac.h"

#define DR_WAV_IMPLEMENTATION
#include "dr_wav.h"

#define MINIMP3_IMPLEMENTATION
#include "minimp3_ex.h"

#include <tinyalsa/pcm.h>
#include <time.h>
#include "dap_library.h"
#include "dap_dsp.h"
#include "dap_esp32.h"

#define SETTINGS_PATH "/mnt/UDISK/dap_settings.cfg"
#define PORT 8888
#define DAC_RATE 192000
#define DAC_CHANNELS 2
#define BUFFER_FRAMES 4096
#define FIFO_MAX_FRAMES 20480

typedef enum {
    STATE_STOPPED,
    STATE_PLAYING,
    STATE_PAUSED
} PlaybackState;

typedef enum {
    ACTION_NONE,
    ACTION_NEXT,
    ACTION_PREV,
    ACTION_PAUSE,
    ACTION_INDEX
} TapeAction;

typedef struct {
    int current_index;
    PlaybackState state;
    int volume; // 0 - 100
    int shuffle;
    int tape_stop_requested;
    TapeAction tape_action;
    int target_index;
    int spin_up_active;
    double tape_speed; // 1.0 = normal, 0.0 = stopped
    uint64_t current_pos_frames;
    uint64_t total_frames;
    uint32_t sample_rate;
    uint32_t channels;
    int eq_dirty;
    int pending_skip_idx;
    char recent_artists[5][96];
    int recent_artist_pos;
    char current_screen[24];
    int menu_cursor;
    int nav_dir;              /* -1=up, 0=none, +1=down */
    int scrub_dir;            /* -1=rew, 0=off, +1=ff */
    int eq_band;              /* 0..6 */
    int eq_edit_track;        /* 0=Master Profile, 1=Track EQ */
    int lib_tab;              /* 0=All, 1=Albums, 2=Artists */
    int lib_cursor;
    char files_dir[MAX_PATH];
    int file_cursor;
    int popup_mode;           /* 0=none, 1=file_menu, 2=dir_menu, 3=confirm_del */
    int popup_cursor;
    char popup_target[MAX_PATH];
    int popup_is_dir;
    time_t sleep_deadline;
    uint32_t ui_seq;
    int seek_requested;
    int seek_is_relative;
    int64_t seek_arg_frames;
    pthread_mutex_t lock;
    pthread_cond_t cond;
} PlayerContext;

static PlayerContext ctx;
static char g_music_root[MAX_PATH] = "/mnt/exUDISK/Music";
static uint32_t g_rng_state = 0x12345678u;
static char g_usb_health[64] = "USB: scanning...";
static int g_trash_count = 0;

/* File Browser entry list */
#define MAX_DIR_ENTRIES 256
typedef struct {
    char name[96];
    char full_path[MAX_PATH];
    int  is_dir;
} DirEntry;
static DirEntry g_dir_entries[MAX_DIR_ENTRIES];
static int g_dir_count = 0;

/* Artist unique list for Library tab 2 */
#define MAX_ARTISTS 256
typedef struct {
    char name[96];
    int  first_track_idx;
    int  track_count;
} ArtistInfo;
static ArtistInfo g_artists[MAX_ARTISTS];
static int g_artist_count = 0;

static const char *SCREEN_LIST[10] = {
    "settings", "library", "equalizer", "stats", "player",
    "playlists", "mixes", "queue", "favorites", "files"
};

static int find_screen_index(const char *s) {
    for (int i = 0; i < 10; i++) {
        if (strcmp(SCREEN_LIST[i], s) == 0) return i;
    }
    return 4; /* player */
}

static void rm_rf_path(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
                char sub[MAX_PATH];
                snprintf(sub, sizeof(sub), "%s/%s", path, e->d_name);
                rm_rf_path(sub);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static void delete_txt_in_dir(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        char sub[MAX_PATH];
        snprintf(sub, sizeof(sub), "%s/%s", dir_path, e->d_name);
        struct stat st;
        if (stat(sub, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            delete_txt_in_dir(sub);
        } else {
            const char *ext = strrchr(e->d_name, '.');
            if (ext && strcasecmp(ext, ".txt") == 0) {
                unlink(sub);
            }
        }
    }
    closedir(d);
}

static void trash_count_refresh(void) {
    char tdir[MAX_PATH];
    snprintf(tdir, sizeof(tdir), "%s/.Trash", g_music_root);
    DIR *d = opendir(tdir);
    int cnt = 0;
    if (d) {
        struct dirent *e;
        while ((e = readdir(d)) != NULL) {
            if (e->d_name[0] == '.') continue;
            cnt++;
        }
        closedir(d);
    }
    g_trash_count = cnt;
}

static void trash_purge_old(int force_all) {
    char tdir[MAX_PATH];
    snprintf(tdir, sizeof(tdir), "%s/.Trash", g_music_root);
    DIR *d = opendir(tdir);
    if (!d) { g_trash_count = 0; return; }
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.') continue;
        int do_del = force_all;
        if (!do_del && e->d_name[0] == 'b') {
            int del_boot = atoi(e->d_name + 1);
            if (g_settings.boot_count - del_boot >= 4) do_del = 1;
        }
        if (do_del) {
            char sub[MAX_PATH];
            snprintf(sub, sizeof(sub), "%s/%s", tdir, e->d_name);
            rm_rf_path(sub);
        }
    }
    closedir(d);
    trash_count_refresh();
}

static void trash_move_item(const char *path, int is_dir) {
    char tdir[MAX_PATH];
    snprintf(tdir, sizeof(tdir), "%s/.Trash", g_music_root);
    mkdir(tdir, 0777);
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    char dst[MAX_PATH];
    snprintf(dst, sizeof(dst), "%s/b%d_%s", tdir, g_settings.boot_count, base);
    if (rename(path, dst) == 0 && !is_dir) {
        char txt_src[MAX_PATH], txt_dst[MAX_PATH];
        sidecar_path_for(path, txt_src, sizeof(txt_src));
        sidecar_path_for(dst, txt_dst, sizeof(txt_dst));
        rename(txt_src, txt_dst);
    }
    trash_count_refresh();
}

static void usb_health_refresh(void) {
    struct statvfs sv;
    int free_gb = 0, tot_gb = 0;
    if (statvfs("/mnt/exUDISK", &sv) == 0 && sv.f_blocks > 0) {
        uint64_t tot = (uint64_t)sv.f_blocks * (uint64_t)sv.f_frsize;
        uint64_t fr  = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
        tot_gb = (int)(tot / (1024ULL * 1024ULL * 1024ULL));
        free_gb = (int)(fr / (1024ULL * 1024ULL * 1024ULL));
    }
    int is_ro = 0;
    FILE *mf = fopen("/proc/mounts", "r");
    if (mf) {
        char line[256];
        while (fgets(line, sizeof(line), mf)) {
            if (strstr(line, "/mnt/exUDISK") && (strstr(line, " ro,") || strstr(line, ",ro,") || strstr(line, ",ro "))) {
                is_ro = 1;
            }
        }
        fclose(mf);
    }
    int io_err = 0;
    FILE *df = popen("dmesg 2>/dev/null | grep -ciE 'I/O error|FAT-fs.*error|Buffer I/O'", "r");
    if (df) {
        char buf[32] = {0};
        if (fgets(buf, sizeof(buf), df)) io_err = atoi(buf);
        pclose(df);
    }
    const char *st = (is_ro || io_err > 0) ? "WARN" : "OK";
    snprintf(g_usb_health, sizeof(g_usb_health), "USB %s: %d/%dGB | %d err | %dw",
             st, free_gb, tot_gb, io_err, g_txt_writes);
}

static int cmp_dir_entry(const void *a, const void *b) {
    const DirEntry *da = (const DirEntry *)a;
    const DirEntry *db = (const DirEntry *)b;
    if (da->is_dir != db->is_dir) return db->is_dir - da->is_dir;
    return strcasecmp(da->name, db->name);
}

static int is_audio_ext(const char *name) {
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return (strcasecmp(ext, ".flac") == 0 || strcasecmp(ext, ".wav") == 0 || strcasecmp(ext, ".mp3") == 0);
}

static void files_load_dir_locked(const char *dir_path) {
    snprintf(ctx.files_dir, sizeof(ctx.files_dir), "%s", dir_path);
    g_dir_count = 0;
    DIR *d = opendir(dir_path);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) != NULL && g_dir_count < MAX_DIR_ENTRIES) {
        if (e->d_name[0] == '.') continue;
        char full[MAX_PATH];
        snprintf(full, sizeof(full), "%s/%s", dir_path, e->d_name);
        struct stat st;
        if (stat(full, &st) != 0) continue;
        int is_d = S_ISDIR(st.st_mode) ? 1 : 0;
        if (!is_d && !is_audio_ext(e->d_name)) continue;
        snprintf(g_dir_entries[g_dir_count].name, sizeof(g_dir_entries[g_dir_count].name), "%s", e->d_name);
        snprintf(g_dir_entries[g_dir_count].full_path, sizeof(g_dir_entries[g_dir_count].full_path), "%s", full);
        g_dir_entries[g_dir_count].is_dir = is_d;
        g_dir_count++;
    }
    closedir(d);
    if (g_dir_count > 1) qsort(g_dir_entries, (size_t)g_dir_count, sizeof(DirEntry), cmp_dir_entry);
    if (ctx.file_cursor >= g_dir_count) ctx.file_cursor = (g_dir_count > 0) ? g_dir_count - 1 : 0;
    if (ctx.file_cursor < 0) ctx.file_cursor = 0;
}

static void rebuild_artists_locked(void) {
    g_artist_count = 0;
    for (int i = 0; i < g_track_count; i++) {
        const char *art = g_tracks[i].artist[0] ? g_tracks[i].artist : "Unknown";
        int found = -1;
        for (int j = 0; j < g_artist_count; j++) {
            if (strcasecmp(g_artists[j].name, art) == 0) { found = j; break; }
        }
        if (found >= 0) {
            g_artists[found].track_count++;
        } else if (g_artist_count < MAX_ARTISTS) {
            snprintf(g_artists[g_artist_count].name, sizeof(g_artists[g_artist_count].name), "%s", art);
            g_artists[g_artist_count].first_track_idx = i;
            g_artists[g_artist_count].track_count = 1;
            g_artist_count++;
        }
    }
}

static int find_track_by_path_locked(const char *path) {
    for (int i = 0; i < g_track_count; i++) {
        if (strcmp(g_tracks[i].path, path) == 0) return i;
    }
    return -1;
}

static void rng_init(void) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        uint32_t s = 0;
        if (read(fd, &s, sizeof(s)) == sizeof(s) && s != 0) {
            g_rng_state = s;
        }
        close(fd);
    } else {
        g_rng_state = (uint32_t)time(NULL) ^ (uint32_t)getpid();
    }
    if (g_rng_state == 0) g_rng_state = 0xA5A55A5Au;
}

static uint32_t rng_next(void) {
    uint32_t x = g_rng_state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng_state = x;
    return x;
}

/* Legacy scan helpers moved to dap_library.c */

void init_hardware_and_storage() {
    system("mount -o remount,rw,exec /mnt/UDISK 2>/dev/null");
    system("mount -o remount,rw,noatime /mnt/exUDISK 2>/dev/null");
    system("echo usb_host > /sys/devices/platform/soc@2002000/soc@2002000:usbc0@0/otg_role 2>/dev/null");

    // 1. If Music is already accessible, load audio drivers and return
    if (access("/mnt/exUDISK/Music", F_OK) == 0) {
        system("insmod /mnt/exUDISK/modules/soundcore.ko 2>/dev/null");
        system("insmod /mnt/exUDISK/modules/snd.ko 2>/dev/null");
        system("insmod /mnt/exUDISK/modules/snd-timer.ko 2>/dev/null");
        system("insmod /mnt/exUDISK/modules/snd-pcm.ko 2>/dev/null");
        system("insmod /mnt/exUDISK/modules/snd-hwdep.ko 2>/dev/null");
        system("insmod /mnt/exUDISK/modules/snd-rawmidi.ko 2>/dev/null");
        system("insmod /mnt/exUDISK/modules/snd-usbmidi-lib.ko 2>/dev/null");
        system("insmod /mnt/exUDISK/modules/snd-usb-audio.ko 2>/dev/null");
        return;
    }

    // 2. Load SCSI storage drivers and NLS from flash
    system("insmod /mnt/UDISK/modules/v821_compat.ko 2>/dev/null");
    system("insmod /mnt/UDISK/modules/scsi_mod.ko 2>/dev/null");
    system("insmod /mnt/UDISK/modules/sd_mod.ko 2>/dev/null");
    system("insmod /mnt/UDISK/modules/usb-storage.ko 2>/dev/null");
    system("insmod /mnt/UDISK/modules/nls_utf8.ko 2>/dev/null");
    system("insmod /mnt/UDISK/modules/nls_cp1251.ko 2>/dev/null");

    // 3. Mount USB storage using active /proc/partitions
    system("mkdir -p /mnt/exUDISK");
    for (int i = 0; i < 8; i++) {
        if (access("/mnt/exUDISK/Music", F_OK) == 0) break;
        FILE *fp = popen("awk '/sd[a-z][0-9]/{print $4; exit}' /proc/partitions", "r");
        if (fp) {
            char part[32] = {0};
            if (fgets(part, sizeof(part), fp)) {
                char *nl = strchr(part, '\n'); if (nl) *nl = '\0';
                char *cr = strchr(part, '\r'); if (cr) *cr = '\0';
                if (strlen(part) > 0) {
                    char mcmd[128];
                    snprintf(mcmd, sizeof(mcmd), "mount -t vfat -o ro,utf8 /dev/%s /mnt/exUDISK 2>/dev/null || mount -o ro /dev/%s /mnt/exUDISK 2>/dev/null", part, part);
                    system(mcmd);
                }
            }
            pclose(fp);
        }
        if (access("/mnt/exUDISK/Music", F_OK) == 0) break;
        usleep(500000);
    }

    // 4. Load Audio drivers from USB storage
    system("insmod /mnt/exUDISK/modules/soundcore.ko 2>/dev/null");
    system("insmod /mnt/exUDISK/modules/snd.ko 2>/dev/null");
    system("insmod /mnt/exUDISK/modules/snd-timer.ko 2>/dev/null");
    system("insmod /mnt/exUDISK/modules/snd-pcm.ko 2>/dev/null");
    system("insmod /mnt/exUDISK/modules/snd-hwdep.ko 2>/dev/null");
    system("insmod /mnt/exUDISK/modules/snd-rawmidi.ko 2>/dev/null");
    system("insmod /mnt/exUDISK/modules/snd-usbmidi-lib.ko 2>/dev/null");
    system("insmod /mnt/exUDISK/modules/snd-usb-audio.ko 2>/dev/null");
}

static void get_today_str(char *buf, size_t sz) {
    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    snprintf(buf, sz, "%04d-%02d-%02d", tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday);
}

static void record_recent_artist_locked(int idx) {
    if (idx < 0 || idx >= g_track_count) return;
    snprintf(ctx.recent_artists[ctx.recent_artist_pos], 96, "%s", g_tracks[idx].artist);
    ctx.recent_artist_pos = (ctx.recent_artist_pos + 1) % 5;
}

static int is_recent_artist_locked(const char *artist) {
    if (!artist || !artist[0]) return 0;
    for (int i = 0; i < 5; i++) {
        if (ctx.recent_artists[i][0] && strcasecmp(ctx.recent_artists[i], artist) == 0) return 1;
    }
    return 0;
}

static void commit_pending_skip_locked(void) {
    int idx = ctx.pending_skip_idx;
    ctx.pending_skip_idx = -1;
    if (idx < 0 || idx >= g_track_count) return;
    if (!g_tracks[idx].sidecar_loaded) sidecar_load(&g_tracks[idx]);
    g_tracks[idx].skip_score++;
    if (g_tracks[idx].skip_score >= 5 && g_tracks[idx].skip_score > g_tracks[idx].repeat_total * 2) {
        g_tracks[idx].trash_candidate = 1;
    }
    sidecar_save(&g_tracks[idx]);
    printf("[STATS] Skip committed for '%s' (skip_score=%d, trash=%d)\n",
           g_tracks[idx].title, g_tracks[idx].skip_score, g_tracks[idx].trash_candidate);
    fflush(stdout);
}

static void mark_track_completed_locked(int idx) {
    if (idx < 0 || idx >= g_track_count) return;
    if (!g_tracks[idx].sidecar_loaded) sidecar_load(&g_tracks[idx]);
    char today[16];
    get_today_str(today, sizeof(today));
    if (strcmp(g_tracks[idx].repeat_day_stamp, today) != 0) {
        snprintf(g_tracks[idx].repeat_day_stamp, sizeof(g_tracks[idx].repeat_day_stamp), "%s", today);
        g_tracks[idx].repeat_today = 1;
    } else {
        g_tracks[idx].repeat_today++;
    }
    g_tracks[idx].repeat_total++;
    g_tracks[idx].last_played_ts = (uint64_t)time(NULL);
    if (g_tracks[idx].skip_score > 0) g_tracks[idx].skip_score--;
    g_tracks[idx].trash_candidate = 0;
    sidecar_save(&g_tracks[idx]);
}

/* 20-Track Play History + 10-Track Adaptive Lookahead Queue */
#define HISTORY_MAX 20
#define QUEUE_MAX   10
static int g_history[HISTORY_MAX];
static int g_hist_count = 0;
static int g_queue[QUEUE_MAX];
static int g_queue_count = 0;

static int in_queue_locked(int idx) {
    for (int i = 0; i < g_queue_count; i++) if (g_queue[i] == idx) return 1;
    return 0;
}

static int pick_adaptive_next_locked(int base_idx);

static void queue_refill_locked(void) {
    if (g_track_count <= 0) { g_queue_count = 0; return; }
    int guard = 0;
    while (g_queue_count < QUEUE_MAX && guard++ < 64) {
        int base = (g_queue_count > 0) ? g_queue[g_queue_count - 1] : ctx.current_index;
        if (base < 0 || base >= g_track_count) base = 0;
        int cand = pick_adaptive_next_locked(base);
        if (cand < 0 || cand >= g_track_count) break;
        if (g_track_count > QUEUE_MAX + 2 && (cand == ctx.current_index || in_queue_locked(cand))) {
            continue;
        }
        g_queue[g_queue_count++] = cand;
    }
}

static void queue_rebuild_locked(void) {
    g_queue_count = 0;
    queue_refill_locked();
}

static void history_push_locked(int idx) {
    if (idx < 0 || idx >= g_track_count) return;
    if (g_hist_count > 0 && g_history[g_hist_count - 1] == idx) return;
    if (g_hist_count >= HISTORY_MAX) {
        memmove(&g_history[0], &g_history[1], (HISTORY_MAX - 1) * sizeof(int));
        g_hist_count = HISTORY_MAX - 1;
    }
    g_history[g_hist_count++] = idx;
}

static void queue_push_front_locked(int idx) {
    if (idx < 0 || idx >= g_track_count) return;
    int move_n = (g_queue_count < QUEUE_MAX) ? g_queue_count : (QUEUE_MAX - 1);
    if (move_n > 0) memmove(&g_queue[1], &g_queue[0], (size_t)move_n * sizeof(int));
    g_queue[0] = idx;
    if (g_queue_count < QUEUE_MAX) g_queue_count++;
}

static int pick_adaptive_next_locked(int base_idx) {
    if (g_track_count == 0) return -1;
    int mode = g_settings.mix_mode;
    if (mode == 0 && !ctx.shuffle) {
        return (base_idx + 1) % g_track_count;
    }
    if (mode == 0 && ctx.shuffle) mode = 1;

    /* Weighted smart selection */
    int best_idx = (int)(rng_next() % (uint32_t)g_track_count);
    uint64_t total_w = 0;
    static uint16_t weights[MAX_TRACKS];

    for (int i = 0; i < g_track_count; i++) {
        if (i == base_idx && g_track_count > 1) {
            weights[i] = 0;
            continue;
        }
        TrackMeta *t = &g_tracks[i];
        int w = 100;
        if (mode == 1) { /* Smart Shuffle */
            w -= t->skip_score * 15;
            w -= t->repeat_today * 20;
            if (t->trash_candidate) w = 5;
            if (t->favorite) w += 35;
        } else if (mode == 2) { /* Top Repeats Mix */
            w = 10 + t->repeat_total * 25 + (t->favorite ? 40 : 0) - t->skip_score * 10;
        } else if (mode == 3) { /* Forgotten Mix */
            w = 120 - t->repeat_total * 20 - t->repeat_today * 40;
        }
        if (is_recent_artist_locked(t->artist) && g_track_count > 10) {
            w /= 4;
        }
        if (w < 4) w = 4;
        if (w > 500) w = 500;
        weights[i] = (uint16_t)w;
        total_w += (uint64_t)w;
    }

    if (total_w > 0) {
        uint64_t pick = ((uint64_t)rng_next() * total_w) >> 32;
        uint64_t acc = 0;
        for (int i = 0; i < g_track_count; i++) {
            acc += weights[i];
            if (acc > pick) {
                best_idx = i;
                break;
            }
        }
    }
    return best_idx;
}

int get_next_index() {
    if (g_track_count == 0) return -1;
    if (ctx.current_index >= 0 && ctx.current_index < g_track_count) {
        history_push_locked(ctx.current_index);
    }
    queue_refill_locked();
    if (g_queue_count > 0) {
        int next = g_queue[0];
        g_queue_count--;
        if (g_queue_count > 0) memmove(&g_queue[0], &g_queue[1], (size_t)g_queue_count * sizeof(int));
        queue_refill_locked();
        return next;
    }
    return pick_adaptive_next_locked(ctx.current_index >= 0 ? ctx.current_index : 0);
}

int get_prev_index() {
    if (g_track_count == 0) return -1;
    if (ctx.pending_skip_idx >= 0 && ctx.pending_skip_idx < g_track_count) {
        int back = ctx.pending_skip_idx;
        ctx.pending_skip_idx = -1; /* Cancel skip penalty on return! */
        printf("[STATS] Skip penalty canceled by returning to '%s'\n", g_tracks[back].title);
        fflush(stdout);
        if (ctx.current_index >= 0 && ctx.current_index < g_track_count) {
            queue_push_front_locked(ctx.current_index);
        }
        if (g_hist_count > 0 && g_history[g_hist_count - 1] == back) g_hist_count--;
        return back;
    }
    if (g_hist_count > 0) {
        if (ctx.current_index >= 0 && ctx.current_index < g_track_count) {
            queue_push_front_locked(ctx.current_index);
        }
        return g_history[--g_hist_count];
    }
    if (g_settings.mix_mode > 0 || ctx.shuffle) {
        return pick_adaptive_next_locked(ctx.current_index >= 0 ? ctx.current_index : 0);
    }
    return (ctx.current_index - 1 + g_track_count) % g_track_count;
}

void *audio_playback_thread(void *arg) {
    /* Real-time priority so audio ALWAYS preempts Wi-Fi, ESP32 JPEG decode, and bg scan */
    struct sched_param sp;
    sp.sched_priority = 20;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    struct pcm_config config;
    memset(&config, 0, sizeof(config));
    config.channels = DAC_CHANNELS;
    config.rate = DAC_RATE;
    config.period_size = BUFFER_FRAMES;
    config.period_count = 8;
    config.format = PCM_FORMAT_S32_LE;

    struct pcm *pcm = pcm_open(0, 0, PCM_OUT, &config);
    if (!pcm || !pcm_is_ready(pcm)) {
        printf("[DAP] Failed to open PCM DAC 32-bit/192kHz: %s\n", pcm ? pcm_get_error(pcm) : "null");
        if (pcm) pcm_close(pcm);
        pcm = NULL;
    }

    static int16_t fifo_buf[FIFO_MAX_FRAMES * DAC_CHANNELS];
    static int32_t s32_temp[FIFO_MAX_FRAMES * DAC_CHANNELS];
    static int16_t mono_temp[FIFO_MAX_FRAMES];
    static int32_t dac_buffer[BUFFER_FRAMES * DAC_CHANNELS];
    Equalizer7 eq;
    QualityAnalyzer qa;
    LufsMeter lm;
    eq_init(&eq);

    while (1) {
        pthread_mutex_lock(&ctx.lock);
        while (ctx.state != STATE_PLAYING || ctx.current_index < 0 || ctx.current_index >= g_track_count) {
            pthread_cond_wait(&ctx.cond, &ctx.lock);
        }

        int playing_idx = ctx.current_index;
        char track_path[MAX_PATH];
        strncpy(track_path, g_tracks[playing_idx].path, MAX_PATH - 1);
        track_path[MAX_PATH - 1] = '\0';
        if (!g_tracks[playing_idx].sidecar_loaded) {
            sidecar_load(&g_tracks[playing_idx]);
        }
        record_recent_artist_locked(playing_idx);
        int qa_already = g_tracks[playing_idx].quality_checked;
        int lufs_already = g_tracks[playing_idx].lufs_checked;
        int start_in_scrub = ctx.scrub_dir;
        ctx.tape_stop_requested = 0;
        ctx.tape_action = ACTION_NONE;
        if (start_in_scrub != 0) {
            /* Keep continuous scrub speed across track boundaries — NO Tape-Stop/Spin-Up conflict! */
            ctx.spin_up_active = 0;
            if (ctx.tape_speed < 1.0) ctx.tape_speed = 1.0;
        } else {
            ctx.spin_up_active = g_settings.tape_fx_enabled ? 1 : 0;
            ctx.tape_speed = g_settings.tape_fx_enabled ? 0.15 : 1.0;
        }
        ctx.eq_dirty = 1;
        pthread_mutex_unlock(&ctx.lock);

        printf("[DAP] Opening track: %s\n", track_path);
        fflush(stdout);
        const char *ext = strrchr(track_path, '.');

        drflac *flac = NULL;
        drwav wav;
        int is_wav = 0;
        mp3dec_ex_t mp3;
        int is_mp3 = 0;

        uint32_t srate = 44100;
        uint32_t ch = 2;
        uint64_t total_f = 0;
        int container_bits = 16;

        if (ext && strcasecmp(ext, ".flac") == 0) {
            flac = drflac_open_file(track_path, NULL);
            if (!flac) {
                printf("[DAP] Error opening FLAC: %s\n", track_path);
                fflush(stdout);
                pthread_mutex_lock(&ctx.lock);
                ctx.current_index = get_next_index();
                pthread_mutex_unlock(&ctx.lock);
                continue;
            }
            srate = flac->sampleRate;
            ch = flac->channels;
            total_f = flac->totalPCMFrameCount;
            container_bits = flac->bitsPerSample;
        } else if (ext && strcasecmp(ext, ".wav") == 0) {
            if (!drwav_init_file(&wav, track_path, NULL)) {
                printf("[DAP] Error opening WAV: %s\n", track_path);
                fflush(stdout);
                pthread_mutex_lock(&ctx.lock);
                ctx.current_index = get_next_index();
                pthread_mutex_unlock(&ctx.lock);
                continue;
            }
            is_wav = 1;
            srate = wav.sampleRate;
            ch = wav.channels;
            total_f = wav.totalPCMFrameCount;
            container_bits = wav.bitsPerSample;
        } else if (ext && strcasecmp(ext, ".mp3") == 0) {
            if (mp3dec_ex_open(&mp3, track_path, MP3D_SEEK_TO_SAMPLE)) {
                printf("[DAP] Error opening MP3: %s\n", track_path);
                fflush(stdout);
                pthread_mutex_lock(&ctx.lock);
                ctx.current_index = get_next_index();
                pthread_mutex_unlock(&ctx.lock);
                continue;
            }
            is_mp3 = 1;
            srate = mp3.info.hz;
            ch = mp3.info.channels;
            total_f = mp3.samples / ch;
            container_bits = 16;
        } else {
            continue;
        }

        qa_init(&qa, srate, container_bits, qa_already);
        lufs_init(&lm, srate, lufs_already);
        uint64_t played_1x_frames = 0;
        int lufs_saved = 0;
        float fade_gain = 1.0f;
        int fade_out_steps = 0;

        /* If entering a new track while rewinding (scrub_dir == -1), start near the end of the track */
        uint64_t init_pos = 0;
        if (start_in_scrub < 0 && total_f > (uint64_t)srate * 2ULL) {
            init_pos = total_f - (uint64_t)srate * 2ULL;
            if (flac) drflac_seek_to_pcm_frame(flac, (drflac_uint64)init_pos);
            else if (is_wav) drwav_seek_to_pcm_frame(&wav, (drwav_uint64)init_pos);
            else if (is_mp3) mp3dec_ex_seek(&mp3, init_pos * (uint64_t)ch);
        }

        pthread_mutex_lock(&ctx.lock);
        ctx.sample_rate = srate;
        ctx.channels = ch;
        ctx.total_frames = total_f;
        ctx.current_pos_frames = init_pos;
        ctx.eq_dirty = 1;
        pthread_mutex_unlock(&ctx.lock);

        int completed_marked = 0;
        int skip_committed_this_track = 0;

        if (!pcm) {
            pcm = pcm_open(0, 0, PCM_OUT, &config);
            if (pcm && !pcm_is_ready(pcm)) {
                pcm_close(pcm);
                pcm = NULL;
            }
        }

        int fifo_count = 0;
        double frac_pos = 0.0;
        int playing = 1;
        int rew_tick = 0;

        while (playing) {
            pthread_mutex_lock(&ctx.lock);
            if (ctx.state == STATE_PAUSED && !ctx.spin_up_active && !ctx.tape_stop_requested) {
                pthread_mutex_unlock(&ctx.lock);
                usleep(30000);
                continue;
            }
            if (ctx.state == STATE_STOPPED) {
                playing = 0;
                pthread_mutex_unlock(&ctx.lock);
                break;
            }

            int tape_stop = ctx.tape_stop_requested;
            TapeAction action = ctx.tape_action;
            int target_idx = ctx.target_index;
            int spin_up = ctx.spin_up_active;
            int scrub = ctx.scrub_dir;
            double speed = ctx.tape_speed;
            int vol = ctx.volume;
            int do_seek = ctx.seek_requested;
            int seek_rel = ctx.seek_is_relative;
            int64_t seek_arg = ctx.seek_arg_frames;
            int lufs_on = g_settings.lufs_enabled;
            int tr_lufs_ok = g_tracks[playing_idx].lufs_checked;
            float tr_lufs = g_tracks[playing_idx].lufs_integrated;
            float tr_peak = g_tracks[playing_idx].peak_db;
            if (ctx.sleep_deadline > 0 && time(NULL) >= ctx.sleep_deadline) {
                ctx.sleep_deadline = 0;
                g_settings.sleep_timer_min = 0;
                ctx.tape_action = ACTION_PAUSE;
                ctx.tape_stop_requested = 1;
                tape_stop = 1;
                action = ACTION_PAUSE;
            }
            if (do_seek) ctx.seek_requested = 0;
            if (ctx.eq_dirty) {
                eq_configure(&eq, DAC_RATE, g_settings.eq_profiles[g_settings.active_eq_profile],
                             g_tracks[playing_idx].eq_custom, g_tracks[playing_idx].eq_bands);
                ctx.eq_dirty = 0;
            }
            if (!skip_committed_this_track && ctx.pending_skip_idx >= 0 &&
                srate > 0 && ctx.current_pos_frames >= (uint64_t)srate * 20ULL) {
                commit_pending_skip_locked();
                skip_committed_this_track = 1;
            }
            if (!completed_marked && scrub == 0 && total_f > 0 && played_1x_frames >= (total_f * 4ULL) / 5ULL) {
                mark_track_completed_locked(playing_idx);
                completed_marked = 1;
            }
            pthread_mutex_unlock(&ctx.lock);

            // Handle explicit SEEK / SEEK_REL
            if (do_seek && srate > 0 && total_f > 0) {
                int64_t nf = seek_rel ? ((int64_t)ctx.current_pos_frames + seek_arg) : seek_arg;
                if (nf < 0) nf = 0;
                if ((uint64_t)nf >= total_f) nf = (int64_t)total_f - 1;
                if (flac) drflac_seek_to_pcm_frame(flac, (drflac_uint64)nf);
                else if (is_wav) drwav_seek_to_pcm_frame(&wav, (drwav_uint64)nf);
                else if (is_mp3) mp3dec_ex_seek(&mp3, (uint64_t)nf * (uint64_t)ch);
                fifo_count = 0;
                frac_pos = 0.0;
                pthread_mutex_lock(&ctx.lock);
                ctx.current_pos_frames = (uint64_t)nf;
                pthread_mutex_unlock(&ctx.lock);
                esp32_link_force_push();
            }

            // Smooth 15x Tape Scrub (FF / REW) & Fast Deceleration (ZERO conflict with Tape-Stop!)
            if (scrub != 0) {
                spin_up = 0;
                tape_stop = 0;
                fade_gain = 1.0f;
                speed = (speed < 1.0) ? 1.0 : (speed * 1.08 + 0.08);
                if (speed > 15.0) speed = 15.0;
                pthread_mutex_lock(&ctx.lock);
                ctx.tape_speed = speed;
                ctx.spin_up_active = 0;
                ctx.tape_stop_requested = 0;
                pthread_mutex_unlock(&ctx.lock);

                if (scrub < 0 && srate > 0 && total_f > 0) {
                    /* Seek backward every ~105ms (5 buffers) instead of every 21ms -> eliminates FLAC seek stutter! */
                    if (rew_tick == 0) {
                        int64_t step_back = (int64_t)((double)srate * speed * 0.12);
                        if (step_back < 4096) step_back = 4096;
                        int64_t nf = (int64_t)ctx.current_pos_frames - step_back;
                        if (nf <= 0) {
                            pthread_mutex_lock(&ctx.lock);
                            ctx.current_index = get_prev_index();
                            ctx.tape_speed = speed; /* preserve scrub speed across prev track */
                            pthread_mutex_unlock(&ctx.lock);
                            playing = 0;
                            break;
                        }
                        if (flac) drflac_seek_to_pcm_frame(flac, (drflac_uint64)nf);
                        else if (is_wav) drwav_seek_to_pcm_frame(&wav, (drwav_uint64)nf);
                        else if (is_mp3) mp3dec_ex_seek(&mp3, (uint64_t)nf * (uint64_t)ch);
                        fifo_count = 0;
                        frac_pos = 0.0;
                        pthread_mutex_lock(&ctx.lock);
                        ctx.current_pos_frames = (uint64_t)nf;
                        pthread_mutex_unlock(&ctx.lock);
                    }
                    rew_tick = (rew_tick + 1) % 5;
                } else {
                    rew_tick = 0;
                }
            } else if (speed > 1.0 && !tape_stop) {
                /* Fast smooth deceleration after releasing scrub button: 15.0x -> 1.0x in ~0.25s */
                speed *= 0.72;
                if (speed < 1.05) speed = 1.0;
                pthread_mutex_lock(&ctx.lock);
                ctx.tape_speed = speed;
                pthread_mutex_unlock(&ctx.lock);
            }
            // Spin-up logic (0.15 -> 1.0)
            else if (spin_up) {
                speed = g_settings.tape_fx_enabled ? (speed + 0.05) : 1.0;
                if (speed >= 1.0) {
                    speed = 1.0;
                    spin_up = 0;
                }
                pthread_mutex_lock(&ctx.lock);
                ctx.tape_speed = speed;
                ctx.spin_up_active = spin_up;
                pthread_mutex_unlock(&ctx.lock);
            }
            // Tape-stop OR Soft 40ms Fade-Out (when Tape FX is OFF)
            else if (tape_stop) {
                int finish_stop = 0;
                if (g_settings.tape_fx_enabled) {
                    speed -= 0.05;
                    if (speed <= 0.05) { speed = 0.0; finish_stop = 1; }
                } else {
                    /* Soft 40ms fade-out (2 buffers @ 21ms) to eliminate DAC clicks */
                    fade_out_steps++;
                    fade_gain = (fade_out_steps == 1) ? 0.45f : 0.0f;
                    if (fade_out_steps >= 2) { finish_stop = 1; }
                }
                if (finish_stop) {
                    fade_out_steps = 0;
                    fade_gain = 1.0f;
                    /* Save LUFS only if >= 60% of track was played normally */
                    if (!lufs_saved && lm.enabled && total_f > 0 && played_1x_frames >= (total_f * 6ULL) / 10ULL) {
                        float lv = -14.0f, pk = -1.0f;
                        if (lufs_finalize(&lm, &lv, &pk)) {
                            pthread_mutex_lock(&ctx.lock);
                            g_tracks[playing_idx].lufs_checked = 1;
                            g_tracks[playing_idx].lufs_integrated = lv;
                            g_tracks[playing_idx].peak_db = pk;
                            sidecar_save(&g_tracks[playing_idx]);
                            pthread_mutex_unlock(&ctx.lock);
                            lufs_saved = 1;
                        }
                    }
                    pthread_mutex_lock(&ctx.lock);
                    ctx.tape_stop_requested = 0;
                    ctx.tape_speed = g_settings.tape_fx_enabled ? 0.0 : 1.0;
                    if (action == ACTION_PAUSE) {
                        ctx.state = STATE_PAUSED;
                        ctx.tape_action = ACTION_NONE;
                        pthread_mutex_unlock(&ctx.lock);
                        continue;
                    } else if (action == ACTION_NEXT || action == ACTION_INDEX) {
                        if (srate > 0 && ctx.current_pos_frames < (uint64_t)srate * 20ULL) {
                            if (ctx.pending_skip_idx >= 0 && ctx.pending_skip_idx != playing_idx) {
                                commit_pending_skip_locked();
                            }
                            ctx.pending_skip_idx = playing_idx;
                        }
                        if (action == ACTION_INDEX) {
                            history_push_locked(playing_idx);
                            ctx.current_index = target_idx;
                            queue_rebuild_locked();
                        } else {
                            ctx.current_index = get_next_index();
                        }
                        ctx.tape_action = ACTION_NONE;
                        playing = 0;
                        pthread_mutex_unlock(&ctx.lock);
                        break;
                    } else if (action == ACTION_PREV) {
                        if (srate > 0 && ctx.current_pos_frames > (uint64_t)srate * 15ULL) {
                            /* Played > 15s: restart current track cleanly from 0:00! */
                            ctx.current_pos_frames = 0;
                            ctx.tape_action = ACTION_NONE;
                            ctx.spin_up_active = g_settings.tape_fx_enabled ? 1 : 0;
                            ctx.tape_speed = g_settings.tape_fx_enabled ? 0.15 : 1.0;
                            pthread_mutex_unlock(&ctx.lock);
                            if (flac) drflac_seek_to_pcm_frame(flac, 0);
                            else if (is_wav) drwav_seek_to_pcm_frame(&wav, 0);
                            else if (is_mp3) mp3dec_ex_seek(&mp3, 0);
                            fifo_count = 0;
                            frac_pos = 0.0;
                            esp32_link_force_push();
                            continue;
                        }
                        ctx.current_index = get_prev_index();
                        ctx.tape_action = ACTION_NONE;
                        playing = 0;
                        pthread_mutex_unlock(&ctx.lock);
                        break;
                    } else {
                        ctx.current_index = get_next_index();
                        playing = 0;
                        pthread_mutex_unlock(&ctx.lock);
                        break;
                    }
                } else {
                    pthread_mutex_lock(&ctx.lock);
                    ctx.tape_speed = speed;
                    pthread_mutex_unlock(&ctx.lock);
                }
            }

            // Continuous Fractional Stream Resampler
            double effective_ratio = ((double)srate / (double)DAC_RATE) * speed;
            if (effective_ratio < 0.02) effective_ratio = 0.02;

            int needed_in_fifo = (int)(frac_pos + (double)BUFFER_FRAMES * effective_ratio) + 4;
            if (needed_in_fifo >= fifo_count) {
                int consumed = (int)frac_pos;
                if (consumed > 0) {
                    int remaining = fifo_count - consumed;
                    if (remaining > 0) {
                        memmove(fifo_buf, fifo_buf + consumed * DAC_CHANNELS, remaining * DAC_CHANNELS * sizeof(int16_t));
                    }
                    fifo_count = remaining;
                    frac_pos -= (double)consumed;
                    pthread_mutex_lock(&ctx.lock);
                    ctx.current_pos_frames += consumed;
                    pthread_mutex_unlock(&ctx.lock);
                }

                int to_read = FIFO_MAX_FRAMES - fifo_count;
                /* Cap normal 1x read chunk to 2048 frames (~16KB) so USB flash reads NEVER stall 192kHz DAC! */
                int max_chunk = (scrub != 0) ? 16384 : 2048;
                if (to_read > max_chunk) to_read = max_chunk;
                if (to_read > 0) {
                    int actually_read = 0;
                    uint32_t raw_lsb_mask = 0;
                    if (flac) {
                        if (qa.enabled && container_bits >= 24) {
                            actually_read = (int)drflac_read_pcm_frames_s32(flac, to_read, s32_temp);
                            for (int m = 0; m < actually_read; m++) {
                                if (ch == 1) {
                                    int32_t v = s32_temp[m];
                                    raw_lsb_mask |= (uint32_t)v;
                                    int16_t s = (int16_t)(v >> 16);
                                    fifo_buf[(fifo_count + m) * DAC_CHANNELS + 0] = s;
                                    fifo_buf[(fifo_count + m) * DAC_CHANNELS + 1] = s;
                                } else {
                                    int32_t l32 = s32_temp[m * ch + 0];
                                    int32_t r32 = s32_temp[m * ch + 1];
                                    raw_lsb_mask |= (uint32_t)l32 | (uint32_t)r32;
                                    fifo_buf[(fifo_count + m) * DAC_CHANNELS + 0] = (int16_t)(l32 >> 16);
                                    fifo_buf[(fifo_count + m) * DAC_CHANNELS + 1] = (int16_t)(r32 >> 16);
                                }
                            }
                        } else if (ch == 1) {
                            actually_read = (int)drflac_read_pcm_frames_s16(flac, to_read, mono_temp);
                            for (int m = 0; m < actually_read; m++) {
                                fifo_buf[(fifo_count + m) * DAC_CHANNELS + 0] = mono_temp[m];
                                fifo_buf[(fifo_count + m) * DAC_CHANNELS + 1] = mono_temp[m];
                            }
                        } else {
                            actually_read = (int)drflac_read_pcm_frames_s16(flac, to_read, fifo_buf + fifo_count * DAC_CHANNELS);
                        }
                    } else if (is_wav) {
                        if (ch == 1) {
                            actually_read = (int)drwav_read_pcm_frames_s16(&wav, to_read, mono_temp);
                            for (int m = 0; m < actually_read; m++) {
                                fifo_buf[(fifo_count + m) * DAC_CHANNELS + 0] = mono_temp[m];
                                fifo_buf[(fifo_count + m) * DAC_CHANNELS + 1] = mono_temp[m];
                            }
                        } else {
                            actually_read = (int)drwav_read_pcm_frames_s16(&wav, to_read, fifo_buf + fifo_count * DAC_CHANNELS);
                        }
                    } else if (is_mp3) {
                        if (ch == 1) {
                            actually_read = (int)mp3dec_ex_read(&mp3, mono_temp, to_read);
                            for (int m = 0; m < actually_read; m++) {
                                fifo_buf[(fifo_count + m) * DAC_CHANNELS + 0] = mono_temp[m];
                                fifo_buf[(fifo_count + m) * DAC_CHANNELS + 1] = mono_temp[m];
                            }
                        } else {
                            actually_read = (int)(mp3dec_ex_read(&mp3, fifo_buf + fifo_count * DAC_CHANNELS, to_read * ch) / ch);
                        }
                    }
                    if (actually_read > 0 && scrub == 0 && speed <= 1.05) {
                        played_1x_frames += (uint64_t)actually_read;
                        if (qa.enabled) {
                            qa_feed_frames(&qa, fifo_buf + fifo_count * DAC_CHANNELS, actually_read, raw_lsb_mask);
                            qa_finalize_if_ready(&qa, &g_tracks[playing_idx]);
                        }
                        if (lm.enabled) {
                            lufs_feed_frames(&lm, fifo_buf + fifo_count * DAC_CHANNELS, actually_read);
                        }
                    }
                    fifo_count += actually_read;
                    if (actually_read == 0 && fifo_count <= 2) {
                        if (!lufs_saved && lm.enabled && total_f > 0 && played_1x_frames >= (total_f * 6ULL) / 10ULL) {
                            float lv = -14.0f, pk = -1.0f;
                            if (lufs_finalize(&lm, &lv, &pk)) {
                                pthread_mutex_lock(&ctx.lock);
                                g_tracks[playing_idx].lufs_checked = 1;
                                g_tracks[playing_idx].lufs_integrated = lv;
                                g_tracks[playing_idx].peak_db = pk;
                                sidecar_save(&g_tracks[playing_idx]);
                                pthread_mutex_unlock(&ctx.lock);
                                lufs_saved = 1;
                            }
                        }
                        pthread_mutex_lock(&ctx.lock);
                        if (!completed_marked && scrub == 0 && total_f > 0 && played_1x_frames >= (total_f * 6ULL) / 10ULL) {
                            mark_track_completed_locked(playing_idx);
                            completed_marked = 1;
                        }
                        ctx.current_index = get_next_index();
                        pthread_mutex_unlock(&ctx.lock);
                        playing = 0;
                        break;
                    }
                }
            }

            float lufs_gain = (lufs_on && tr_lufs_ok) ? lufs_compute_linear_gain(tr_lufs, tr_peak) : 1.0f;
            float spd_gain = (speed < 1.0) ? (float)(speed * speed) : ((speed > 1.05) ? 0.85f : 1.0f);
            float vol_factor = ((float)vol / 100.0f) * spd_gain * fade_gain * lufs_gain;
            const float s16_to_s32 = 65536.0f;
            for (int j = 0; j < BUFFER_FRAMES; j++) {
                int idx0 = (int)frac_pos;
                int idx1 = idx0 + 1;
                if (idx1 >= fifo_count) {
                    idx1 = (fifo_count > 0) ? fifo_count - 1 : 0;
                    if (idx0 >= fifo_count) idx0 = idx1;
                }
                double frac = frac_pos - (double)idx0;
                int16_t l0 = fifo_buf[idx0 * DAC_CHANNELS + 0];
                int16_t l1 = fifo_buf[idx1 * DAC_CHANNELS + 0];
                int16_t r0 = fifo_buf[idx0 * DAC_CHANNELS + 1];
                int16_t r1 = fifo_buf[idx1 * DAC_CHANNELS + 1];

                float l = ((float)l0 + (float)(l1 - l0) * (float)frac);
                float r = ((float)r0 + (float)(r1 - r0) * (float)frac);
                eq_process_stereo(&eq, &l, &r);
                l *= vol_factor;
                r *= vol_factor;
                if (l > 32767.0f) l = 32767.0f; else if (l < -32768.0f) l = -32768.0f;
                if (r > 32767.0f) r = 32767.0f; else if (r < -32768.0f) r = -32768.0f;
                dac_buffer[j * DAC_CHANNELS + 0] = (int32_t)(l * s16_to_s32);
                dac_buffer[j * DAC_CHANNELS + 1] = (int32_t)(r * s16_to_s32);

                frac_pos += effective_ratio;
            }

            if (!pcm) {
                pcm = pcm_open(0, 0, PCM_OUT, &config);
                if (pcm && !pcm_is_ready(pcm)) {
                    pcm_close(pcm);
                    pcm = NULL;
                }
            }
            if (pcm) {
                int err = pcm_writei(pcm, dac_buffer, BUFFER_FRAMES);
                if (err < 0) {
                    pcm_close(pcm);
                    pcm = NULL;
                }
            } else {
                usleep(21000);
            }
        }

        if (flac) drflac_close(flac);
        if (is_wav) drwav_uninit(&wav);
        if (is_mp3) mp3dec_ex_close(&mp3);
    }

    if (pcm) pcm_close(pcm);
    return NULL;
}

static void adjust_setting_locked(int idx, int dir) {
    if (idx == 0) {
        g_settings.tape_fx_enabled = !g_settings.tape_fx_enabled;
    } else if (idx == 1) {
        g_settings.lufs_enabled = !g_settings.lufs_enabled;
    } else if (idx == 2) {
        g_settings.bg_style = (g_settings.bg_style + (dir >= 0 ? 1 : 3)) % 4;
    } else if (idx == 3) {
        const int opts[4] = { 0, 15, 30, 60 };
        int cur = 0;
        for (int i = 0; i < 4; i++) if (opts[i] == g_settings.sleep_timer_min) cur = i;
        cur = (cur + (dir >= 0 ? 1 : 3)) % 4;
        g_settings.sleep_timer_min = opts[cur];
        ctx.sleep_deadline = (opts[cur] > 0) ? (time(NULL) + opts[cur] * 60) : 0;
    } else if (idx == 4) {
        trash_purge_old(1);
    }
    settings_save(SETTINGS_PATH);
}

static void handle_physical_cmd_locked(const char *cmd) {
    const char *scr = ctx.current_screen[0] ? ctx.current_screen : "player";

    if (strncmp(cmd, "SCRUB_START ", 12) == 0) {
        int dir = atoi(cmd + 12);
        ctx.scrub_dir = (dir > 0) ? 1 : (dir < 0 ? -1 : 0);
        if (ctx.scrub_dir != 0 && ctx.state != STATE_PLAYING && g_track_count > 0) {
            ctx.state = STATE_PLAYING;
            if (ctx.current_index < 0) ctx.current_index = 0;
            ctx.tape_speed = 1.0;
            ctx.spin_up_active = 0;
            pthread_cond_signal(&ctx.cond);
        }
        ctx.ui_seq++;
        return;
    }
    if (strncmp(cmd, "SCRUB_STOP", 10) == 0) {
        ctx.scrub_dir = 0;
        ctx.ui_seq++;
        return;
    }

    if (strcmp(cmd, "BTN_UP") == 0) {
        if (ctx.popup_mode != 0) { ctx.popup_mode = 0; ctx.ui_seq++; return; }
        int si = find_screen_index(scr);
        if (si > 0) {
            snprintf(ctx.current_screen, sizeof(ctx.current_screen), "%s", SCREEN_LIST[si - 1]);
            ctx.nav_dir = -1;
            if (strcmp(ctx.current_screen, "files") == 0 && g_dir_count == 0) files_load_dir_locked(g_music_root);
            if (strcmp(ctx.current_screen, "library") == 0) rebuild_artists_locked();
            if (strcmp(ctx.current_screen, "stats") == 0) usb_health_refresh();
            ctx.ui_seq++;
        }
        return;
    }
    if (strcmp(cmd, "BTN_DOWN") == 0) {
        if (ctx.popup_mode != 0) { ctx.popup_mode = 0; ctx.ui_seq++; return; }
        int si = find_screen_index(scr);
        if (si < 9) {
            snprintf(ctx.current_screen, sizeof(ctx.current_screen), "%s", SCREEN_LIST[si + 1]);
            ctx.nav_dir = 1;
            if (strcmp(ctx.current_screen, "files") == 0 && g_dir_count == 0) files_load_dir_locked(g_music_root);
            if (strcmp(ctx.current_screen, "library") == 0) rebuild_artists_locked();
            if (strcmp(ctx.current_screen, "stats") == 0) usb_health_refresh();
            ctx.ui_seq++;
        }
        return;
    }

    if (strncmp(cmd, "ENC_DELTA ", 10) == 0 || strncmp(cmd, "ENCODER ", 8) == 0) {
        int delta = atoi(cmd + (cmd[0] == 'E' && cmd[3] == '_' ? 10 : 8));
        if (delta == 0) return;
        ctx.nav_dir = 0;
        if (strcmp(scr, "player") == 0) {
            int v = ctx.volume + delta;
            if (v < 0) v = 0; if (v > 40) v = 40;
            ctx.volume = v;
            g_settings.master_volume = v;
            settings_save(SETTINGS_PATH);
        } else if (strcmp(scr, "settings") == 0) {
            /* Infinite wrap-around scroll: 1 step per scroll event */
            int step = (delta > 0) ? 1 : -1;
            ctx.menu_cursor = (ctx.menu_cursor + step + 6) % 6;
        } else if (strcmp(scr, "equalizer") == 0) {
            int b = ctx.eq_band;
            if (b >= 0 && b < EQ_BANDS) {
                if (ctx.eq_edit_track && ctx.current_index >= 0 && ctx.current_index < g_track_count) {
                    TrackMeta *t = &g_tracks[ctx.current_index];
                    if (!t->sidecar_loaded) sidecar_load(t);
                    t->eq_custom = 1;
                    t->eq_bands[b] += (float)delta * 1.0f;
                    if (t->eq_bands[b] > 12.0f) t->eq_bands[b] = 12.0f;
                    if (t->eq_bands[b] < -12.0f) t->eq_bands[b] = -12.0f;
                    sidecar_save(t);
                } else {
                    int p = g_settings.active_eq_profile;
                    if (p < 0 || p > 2) p = 0;
                    g_settings.eq_profiles[p][b] += (float)delta * 1.0f;
                    if (g_settings.eq_profiles[p][b] > 12.0f) g_settings.eq_profiles[p][b] = 12.0f;
                    if (g_settings.eq_profiles[p][b] < -12.0f) g_settings.eq_profiles[p][b] = -12.0f;
                    settings_save(SETTINGS_PATH);
                }
                ctx.eq_dirty = 1;
            }
        } else if (strcmp(scr, "library") == 0) {
            int max_n = (ctx.lib_tab == 0) ? g_track_count : (ctx.lib_tab == 1 ? g_album_count : g_artist_count);
            if (max_n > 0) {
                int c = ctx.lib_cursor + delta;
                if (c < 0) c = 0; if (c >= max_n) c = max_n - 1;
                ctx.lib_cursor = c;
            }
        } else if (strcmp(scr, "files") == 0) {
            if (ctx.popup_mode == 1) {
                int c = ctx.popup_cursor + delta;
                if (c < 0) c = 0; if (c > 4) c = 4;
                ctx.popup_cursor = c;
            } else if (ctx.popup_mode == 2) {
                int c = ctx.popup_cursor + delta;
                if (c < 0) c = 0; if (c > 3) c = 3;
                ctx.popup_cursor = c;
            } else if (ctx.popup_mode == 3) {
                ctx.popup_cursor = (delta > 0) ? 1 : 0;
            } else if (g_dir_count > 0) {
                int c = ctx.file_cursor + delta;
                if (c < 0) c = 0; if (c >= g_dir_count) c = g_dir_count - 1;
                ctx.file_cursor = c;
            }
        }
        ctx.ui_seq++;
        return;
    }

    if (strcmp(cmd, "BTN_LEFT") == 0 || strcmp(cmd, "BTN_RIGHT") == 0) {
        int dir = (strcmp(cmd, "BTN_RIGHT") == 0) ? 1 : -1;
        ctx.nav_dir = 0;
        if (strcmp(scr, "player") == 0) {
            ctx.tape_action = (dir > 0) ? ACTION_NEXT : ACTION_PREV;
            ctx.tape_stop_requested = 1;
            pthread_cond_signal(&ctx.cond);
        } else if (strcmp(scr, "settings") == 0) {
            adjust_setting_locked(ctx.menu_cursor, dir);
        } else if (strcmp(scr, "equalizer") == 0) {
            /* 0..6 = 7 bands, 7 = RESET button */
            ctx.eq_band = (ctx.eq_band + dir + (EQ_BANDS + 1)) % (EQ_BANDS + 1);
        } else if (strcmp(scr, "library") == 0) {
            ctx.lib_tab = (ctx.lib_tab + dir + 3) % 3;
            ctx.lib_cursor = 0;
            if (ctx.lib_tab == 2) rebuild_artists_locked();
        } else if (strcmp(scr, "files") == 0) {
            if (ctx.popup_mode != 0) {
                if (dir < 0) ctx.popup_mode = 0;
                else if (ctx.popup_mode == 3) ctx.popup_cursor = 1;
            } else if (dir > 0) {
                if (ctx.file_cursor >= 0 && ctx.file_cursor < g_dir_count && g_dir_entries[ctx.file_cursor].is_dir) {
                    char next_dir[MAX_PATH];
                    snprintf(next_dir, sizeof(next_dir), "%s", g_dir_entries[ctx.file_cursor].full_path);
                    ctx.file_cursor = 0;
                    files_load_dir_locked(next_dir);
                }
            } else {
                if (strcmp(ctx.files_dir, g_music_root) != 0) {
                    char *sl = strrchr(ctx.files_dir, '/');
                    if (sl && sl > ctx.files_dir) {
                        *sl = '\0';
                        if (strlen(ctx.files_dir) < strlen(g_music_root)) {
                            snprintf(ctx.files_dir, sizeof(ctx.files_dir), "%s", g_music_root);
                        }
                        ctx.file_cursor = 0;
                        files_load_dir_locked(ctx.files_dir);
                    }
                }
            }
        }
        ctx.ui_seq++;
        return;
    }

    if (strcmp(cmd, "BTN_OK_LONG") == 0) {
        ctx.nav_dir = 0;
        if (strcmp(scr, "equalizer") == 0) {
            ctx.eq_edit_track = !ctx.eq_edit_track;
            ctx.eq_dirty = 1;
        } else if (strcmp(scr, "files") == 0 && ctx.popup_mode == 0 && ctx.file_cursor >= 0 && ctx.file_cursor < g_dir_count) {
            snprintf(ctx.popup_target, sizeof(ctx.popup_target), "%s", g_dir_entries[ctx.file_cursor].full_path);
            ctx.popup_is_dir = g_dir_entries[ctx.file_cursor].is_dir;
            ctx.popup_mode = ctx.popup_is_dir ? 2 : 1;
            ctx.popup_cursor = 0;
        }
        ctx.ui_seq++;
        return;
    }

    if (strcmp(cmd, "BTN_OK_SHORT") == 0 || strcmp(cmd, "NAV_OK") == 0) {
        ctx.nav_dir = 0;
        if (strcmp(scr, "player") == 0) {
            if (ctx.state == STATE_PLAYING) {
                ctx.tape_action = ACTION_PAUSE;
                ctx.tape_stop_requested = 1;
            } else {
                ctx.state = STATE_PLAYING;
                ctx.spin_up_active = g_settings.tape_fx_enabled ? 1 : 0;
                ctx.tape_speed = g_settings.tape_fx_enabled ? 0.15 : 1.0;
                ctx.tape_stop_requested = 0;
                if (ctx.current_index < 0 && g_track_count > 0) ctx.current_index = get_next_index();
            }
            pthread_cond_signal(&ctx.cond);
        } else if (strcmp(scr, "settings") == 0) {
            adjust_setting_locked(ctx.menu_cursor, 1);
        } else if (strcmp(scr, "equalizer") == 0) {
            if (ctx.eq_band == EQ_BANDS) {
                /* RESET button pressed! Zero all 7 bands of active Master or Track EQ */
                if (ctx.eq_edit_track && ctx.current_index >= 0 && ctx.current_index < g_track_count) {
                    TrackMeta *t = &g_tracks[ctx.current_index];
                    if (!t->sidecar_loaded) sidecar_load(t);
                    for (int i = 0; i < EQ_BANDS; i++) t->eq_bands[i] = 0.0f;
                    t->eq_custom = 0;
                    sidecar_save(t);
                } else {
                    int p = g_settings.active_eq_profile;
                    if (p < 0 || p > 2) p = 0;
                    for (int i = 0; i < EQ_BANDS; i++) g_settings.eq_profiles[p][i] = 0.0f;
                    settings_save(SETTINGS_PATH);
                }
                ctx.eq_dirty = 1;
            } else {
                g_settings.active_eq_profile = (g_settings.active_eq_profile + 1) % 3;
                ctx.eq_dirty = 1;
                settings_save(SETTINGS_PATH);
            }
        } else if (strcmp(scr, "library") == 0) {
            int tidx = -1;
            if (ctx.lib_tab == 0 && ctx.lib_cursor < g_track_count) tidx = ctx.lib_cursor;
            else if (ctx.lib_tab == 1 && ctx.lib_cursor < g_album_count) tidx = g_albums[ctx.lib_cursor].first_track_idx;
            else if (ctx.lib_tab == 2 && ctx.lib_cursor < g_artist_count) tidx = g_artists[ctx.lib_cursor].first_track_idx;
            if (tidx >= 0 && tidx < g_track_count) {
                ctx.target_index = tidx;
                if (ctx.state == STATE_PLAYING) {
                    ctx.tape_action = ACTION_INDEX;
                    ctx.tape_stop_requested = 1;
                } else {
                    ctx.current_index = tidx;
                    ctx.state = STATE_PLAYING;
                    ctx.spin_up_active = g_settings.tape_fx_enabled ? 1 : 0;
                    ctx.tape_speed = g_settings.tape_fx_enabled ? 0.15 : 1.0;
                }
                pthread_cond_signal(&ctx.cond);
            }
        } else if (strcmp(scr, "files") == 0) {
            if (ctx.popup_mode == 1) { /* File action menu */
                int tidx = find_track_by_path_locked(ctx.popup_target);
                if (ctx.popup_cursor == 0) { /* Delete -> Confirm */
                    ctx.popup_mode = 3;
                    ctx.popup_cursor = 0;
                } else if (ctx.popup_cursor == 1 && tidx >= 0) { /* Toggle trash_candidate */
                    if (!g_tracks[tidx].sidecar_loaded) sidecar_load(&g_tracks[tidx]);
                    g_tracks[tidx].trash_candidate = !g_tracks[tidx].trash_candidate;
                    sidecar_save(&g_tracks[tidx]);
                    ctx.popup_mode = 0;
                } else if (ctx.popup_cursor == 2) { /* Delete .txt properties */
                    char txt[MAX_PATH];
                    sidecar_path_for(ctx.popup_target, txt, sizeof(txt));
                    unlink(txt);
                    if (tidx >= 0) {
                        g_tracks[tidx].quality_checked = 0;
                        g_tracks[tidx].lufs_checked = 0;
                        g_tracks[tidx].eq_custom = 0;
                        g_tracks[tidx].trash_candidate = 0;
                        g_tracks[tidx].skip_score = 0;
                    }
                    ctx.popup_mode = 0;
                } else if (ctx.popup_cursor == 3 && tidx >= 0) { /* Toggle Favorite */
                    if (!g_tracks[tidx].sidecar_loaded) sidecar_load(&g_tracks[tidx]);
                    g_tracks[tidx].favorite = !g_tracks[tidx].favorite;
                    sidecar_save(&g_tracks[tidx]);
                    ctx.popup_mode = 0;
                } else {
                    ctx.popup_mode = 0;
                }
            } else if (ctx.popup_mode == 2) { /* Folder action menu */
                if (ctx.popup_cursor == 0) { /* Play first track in folder */
                    size_t plen = strlen(ctx.popup_target);
                    for (int i = 0; i < g_track_count; i++) {
                        if (strncmp(g_tracks[i].path, ctx.popup_target, plen) == 0) {
                            ctx.target_index = i;
                            if (ctx.state == STATE_PLAYING) { ctx.tape_action = ACTION_INDEX; ctx.tape_stop_requested = 1; }
                            else { ctx.current_index = i; ctx.state = STATE_PLAYING; }
                            pthread_cond_signal(&ctx.cond);
                            break;
                        }
                    }
                    ctx.popup_mode = 0;
                } else if (ctx.popup_cursor == 1) { /* Delete all .txt in folder */
                    delete_txt_in_dir(ctx.popup_target);
                    ctx.popup_mode = 0;
                } else if (ctx.popup_cursor == 3) { /* Delete folder -> Confirm */
                    ctx.popup_mode = 3;
                    ctx.popup_cursor = 0;
                } else {
                    ctx.popup_mode = 0;
                }
            } else if (ctx.popup_mode == 3) { /* Confirm delete */
                if (ctx.popup_cursor == 1) {
                    trash_move_item(ctx.popup_target, ctx.popup_is_dir);
                    files_load_dir_locked(ctx.files_dir);
                }
                ctx.popup_mode = 0;
            } else if (ctx.file_cursor >= 0 && ctx.file_cursor < g_dir_count) {
                if (g_dir_entries[ctx.file_cursor].is_dir) {
                    char next_dir[MAX_PATH];
                    snprintf(next_dir, sizeof(next_dir), "%s", g_dir_entries[ctx.file_cursor].full_path);
                    ctx.file_cursor = 0;
                    files_load_dir_locked(next_dir);
                } else {
                    int tidx = find_track_by_path_locked(g_dir_entries[ctx.file_cursor].full_path);
                    if (tidx >= 0) {
                        ctx.target_index = tidx;
                        if (ctx.state == STATE_PLAYING) { ctx.tape_action = ACTION_INDEX; ctx.tape_stop_requested = 1; }
                        else { ctx.current_index = tidx; ctx.state = STATE_PLAYING; }
                        pthread_cond_signal(&ctx.cond);
                    }
                }
            }
        }
        ctx.ui_seq++;
    }
}

static void json_escape(const char *src, char *dst, size_t dst_sz) {
    size_t j = 0;
    for (size_t i = 0; src && src[i] && j + 2 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c >= 0x20) {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

void *tcp_server_thread(void *arg) {
    int server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd < 0) return NULL;
    fcntl(server_fd, F_SETFD, FD_CLOEXEC);

    int opt = 1;
    setsockopt(server_fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(PORT);

    int bound = 0;
    for (int retry = 0; retry < 15; retry++) {
        if (bind(server_fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            bound = 1;
            break;
        }
        usleep(500000);
    }
    if (!bound) {
        close(server_fd);
        return NULL;
    }

    listen(server_fd, 5);
    printf("[DAP] Remote server listening on 0.0.0.0:%d\n", PORT);
    fflush(stdout);

    char buf[1024];
    while (1) {
        int client = accept(server_fd, NULL, NULL);
        if (client < 0) continue;

        struct timeval tv = { .tv_sec = 2, .tv_usec = 0 };
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(client, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        int n = read(client, buf, sizeof(buf) - 1);
        if (n <= 0) { close(client); continue; }
        buf[n] = '\0';

        while (n > 0 && (buf[n - 1] == '\r' || buf[n - 1] == '\n')) {
            buf[--n] = '\0';
        }

        char resp[2048] = "OK\n";

        if (strncmp(buf, "PLAY_INDEX ", 11) == 0) {
            int target = atoi(buf + 11) - 1;
            pthread_mutex_lock(&ctx.lock);
            if (target >= 0 && target < g_track_count) {
                ctx.target_index = target;
                ctx.tape_action = ACTION_INDEX;
                ctx.tape_stop_requested = 1;
                if (ctx.state != STATE_PLAYING) {
                    ctx.state = STATE_PLAYING;
                    ctx.current_index = target;
                    ctx.spin_up_active = 1;
                    ctx.tape_speed = 0.15;
                    ctx.tape_stop_requested = 0;
                }
                pthread_cond_signal(&ctx.cond);
            }
            pthread_mutex_unlock(&ctx.lock);
            snprintf(resp, sizeof(resp), "{\"status\": \"index_tape_stop\", \"target\": %d}\n", target + 1);
        } else if (strncmp(buf, "PLAY", 4) == 0) {
            pthread_mutex_lock(&ctx.lock);
            if (ctx.state == STATE_PAUSED) {
                ctx.state = STATE_PLAYING;
                ctx.spin_up_active = g_settings.tape_fx_enabled ? 1 : 0;
                ctx.tape_speed = g_settings.tape_fx_enabled ? 0.15 : 1.0;
            } else if (ctx.state == STATE_STOPPED) {
                ctx.state = STATE_PLAYING;
                ctx.spin_up_active = g_settings.tape_fx_enabled ? 1 : 0;
                ctx.tape_speed = g_settings.tape_fx_enabled ? 0.15 : 1.0;
                if (g_track_count > 0) {
                    if (g_settings.mix_mode > 0 || ctx.shuffle) {
                        ctx.current_index = get_next_index();
                    } else if (ctx.current_index < 0) {
                        ctx.current_index = 0;
                    }
                }
            }
            pthread_cond_signal(&ctx.cond);
            pthread_mutex_unlock(&ctx.lock);
            snprintf(resp, sizeof(resp), "{\"status\": \"playing\"}\n");
        } else if (strncmp(buf, "PAUSE", 5) == 0) {
            pthread_mutex_lock(&ctx.lock);
            if (ctx.state == STATE_PLAYING) {
                ctx.tape_action = ACTION_PAUSE;
                ctx.tape_stop_requested = 1;
            } else if (ctx.state == STATE_PAUSED) {
                ctx.state = STATE_PLAYING;
                ctx.spin_up_active = g_settings.tape_fx_enabled ? 1 : 0;
                ctx.tape_speed = g_settings.tape_fx_enabled ? 0.15 : 1.0;
                pthread_cond_signal(&ctx.cond);
            }
            pthread_mutex_unlock(&ctx.lock);
            snprintf(resp, sizeof(resp), "{\"status\": \"pause_tape_stop\"}\n");
        } else if (strncmp(buf, "NEXT", 4) == 0) {
            pthread_mutex_lock(&ctx.lock);
            ctx.tape_action = ACTION_NEXT;
            ctx.tape_stop_requested = 1;
            pthread_cond_signal(&ctx.cond);
            pthread_mutex_unlock(&ctx.lock);
            snprintf(resp, sizeof(resp), "{\"status\": \"next_tape_stop\"}\n");
        } else if (strncmp(buf, "PREV", 4) == 0) {
            pthread_mutex_lock(&ctx.lock);
            ctx.tape_action = ACTION_PREV;
            ctx.tape_stop_requested = 1;
            pthread_cond_signal(&ctx.cond);
            pthread_mutex_unlock(&ctx.lock);
            snprintf(resp, sizeof(resp), "{\"status\": \"prev_tape_stop\"}\n");
        } else if (strncmp(buf, "SHUFFLE", 7) == 0) {
            pthread_mutex_lock(&ctx.lock);
            ctx.shuffle = !ctx.shuffle;
            g_settings.mix_mode = ctx.shuffle ? 1 : 0;
            queue_rebuild_locked();
            settings_save(SETTINGS_PATH);
            snprintf(resp, sizeof(resp), "{\"shuffle\": %d, \"mix\": %d}\n", ctx.shuffle, g_settings.mix_mode);
            pthread_mutex_unlock(&ctx.lock);
        } else if (strncmp(buf, "MIX ", 4) == 0) {
            int m = atoi(buf + 4);
            if (m < 0) m = 0; if (m > 3) m = 3;
            pthread_mutex_lock(&ctx.lock);
            g_settings.mix_mode = m;
            ctx.shuffle = (m > 0) ? 1 : 0;
            queue_rebuild_locked();
            settings_save(SETTINGS_PATH);
            snprintf(resp, sizeof(resp), "{\"mix\": %d, \"shuffle\": %d}\n", m, ctx.shuffle);
            pthread_mutex_unlock(&ctx.lock);
        } else if (strncmp(buf, "TAPE_FX ", 8) == 0) {
            int en = atoi(buf + 8) ? 1 : 0;
            pthread_mutex_lock(&ctx.lock);
            g_settings.tape_fx_enabled = en;
            settings_save(SETTINGS_PATH);
            snprintf(resp, sizeof(resp), "{\"tape_fx\": %d}\n", en);
            pthread_mutex_unlock(&ctx.lock);
        } else if (strncmp(buf, "EQ_PROFILE ", 11) == 0) {
            int p = atoi(buf + 11);
            if (p < 0) p = 0; if (p > 2) p = 2;
            pthread_mutex_lock(&ctx.lock);
            g_settings.active_eq_profile = p;
            ctx.eq_dirty = 1;
            settings_save(SETTINGS_PATH);
            snprintf(resp, sizeof(resp), "{\"eq_profile\": %d}\n", p);
            pthread_mutex_unlock(&ctx.lock);
        } else if (strncmp(buf, "EQ_SET ", 7) == 0) {
            int p = 0;
            float b[7] = {0};
            if (sscanf(buf + 7, "%d %f %f %f %f %f %f %f", &p, &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &b[6]) == 8 && p >= 0 && p <= 2) {
                pthread_mutex_lock(&ctx.lock);
                for (int i = 0; i < 7; i++) g_settings.eq_profiles[p][i] = b[i];
                ctx.eq_dirty = 1;
                settings_save(SETTINGS_PATH);
                pthread_mutex_unlock(&ctx.lock);
                snprintf(resp, sizeof(resp), "{\"eq_profile\": %d, \"saved\": 1}\n", p);
            } else {
                snprintf(resp, sizeof(resp), "{\"error\": \"usage: EQ_SET <0..2> <7 bands>\"}\n");
            }
        } else if (strncmp(buf, "EQ_TRACK ", 9) == 0) {
            int idx = 0, en = 0;
            float b[7] = {0};
            int parsed = sscanf(buf + 9, "%d %d %f %f %f %f %f %f %f", &idx, &en, &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &b[6]);
            if (parsed >= 2 && idx >= 1 && idx <= g_track_count) {
                pthread_mutex_lock(&ctx.lock);
                TrackMeta *t = &g_tracks[idx - 1];
                if (!t->sidecar_loaded) sidecar_load(t);
                t->eq_custom = en ? 1 : 0;
                if (parsed == 9) {
                    for (int i = 0; i < 7; i++) t->eq_bands[i] = b[i];
                }
                sidecar_save(t);
                if (idx - 1 == ctx.current_index) ctx.eq_dirty = 1;
                pthread_mutex_unlock(&ctx.lock);
                snprintf(resp, sizeof(resp), "{\"index\": %d, \"eq_custom\": %d}\n", idx, en ? 1 : 0);
            } else {
                snprintf(resp, sizeof(resp), "{\"error\": \"usage: EQ_TRACK <idx> <0|1> [7 bands]\"}\n");
            }
        } else if (strncmp(buf, "TRASH_LIST", 10) == 0) {
            char big[16384];
            int pos = 0;
            pos += snprintf(big + pos, sizeof(big) - pos, "{\"trash_candidates\":[");
            int first = 1;
            char e_title[256];
            pthread_mutex_lock(&ctx.lock);
            for (int i = 0; i < g_track_count && pos < (int)sizeof(big) - 256; i++) {
                if (g_tracks[i].trash_candidate) {
                    json_escape(g_tracks[i].title, e_title, sizeof(e_title));
                    pos += snprintf(big + pos, sizeof(big) - pos,
                        "%s{\"idx\":%d,\"title\":\"%s\",\"skip\":%d,\"repeat\":%d}",
                        first ? "" : ",", i + 1, e_title, g_tracks[i].skip_score, g_tracks[i].repeat_total);
                    first = 0;
                }
            }
            pthread_mutex_unlock(&ctx.lock);
            pos += snprintf(big + pos, sizeof(big) - pos, "]}\n");
            write(client, big, pos);
            close(client);
            continue;
        } else if (strncmp(buf, "VOL ", 4) == 0) {
            int v = atoi(buf + 4);
            if (v < 0) v = 0;
            if (v > 100) v = 100;
            pthread_mutex_lock(&ctx.lock);
            ctx.volume = v;
            g_settings.master_volume = v;
            settings_save(SETTINGS_PATH);
            pthread_mutex_unlock(&ctx.lock);
            snprintf(resp, sizeof(resp), "{\"volume\": %d}\n", v);
        } else if (strncmp(buf, "SCAN", 4) == 0) {
            library_start_bg_scan(g_music_root);
            pthread_mutex_lock(&ctx.lock);
            snprintf(resp, sizeof(resp), "{\"total_tracks\": %d, \"albums\": %d, \"scanning\": %d}\n",
                     g_track_count, g_album_count, library_is_scanning());
            pthread_mutex_unlock(&ctx.lock);
        } else if (strncmp(buf, "FAV ", 4) == 0) {
            int target = atoi(buf + 4) - 1;
            int fav_val = 0;
            pthread_mutex_lock(&ctx.lock);
            if (target >= 0 && target < g_track_count) {
                if (!g_tracks[target].sidecar_loaded) sidecar_load(&g_tracks[target]);
                g_tracks[target].favorite = !g_tracks[target].favorite;
                fav_val = g_tracks[target].favorite;
                sidecar_save(&g_tracks[target]);
            }
            pthread_mutex_unlock(&ctx.lock);
            snprintf(resp, sizeof(resp), "{\"index\": %d, \"favorite\": %d}\n", target + 1, fav_val);
        } else if (strncmp(buf, "SCREEN ", 7) == 0) {
            pthread_mutex_lock(&ctx.lock);
            snprintf(ctx.current_screen, sizeof(ctx.current_screen), "%s", buf + 7);
            ctx.menu_cursor = 0;
            pthread_mutex_unlock(&ctx.lock);
            esp32_link_force_push();
            snprintf(resp, sizeof(resp), "{\"screen\": \"%s\", \"cursor\": 0}\n", ctx.current_screen);
        } else if (strncmp(buf, "SEEK_REL ", 9) == 0) {
            int dsec = atoi(buf + 9);
            pthread_mutex_lock(&ctx.lock);
            if (ctx.sample_rate > 0) {
                ctx.seek_is_relative = 1;
                ctx.seek_arg_frames = (int64_t)dsec * (int64_t)ctx.sample_rate;
                ctx.seek_requested = 1;
                pthread_cond_signal(&ctx.cond);
            }
            pthread_mutex_unlock(&ctx.lock);
            snprintf(resp, sizeof(resp), "{\"seek_rel\": %d}\n", dsec);
        } else if (strncmp(buf, "SEEK ", 5) == 0) {
            double pct = atof(buf + 5);
            if (pct < 0.0) pct = 0.0;
            if (pct > 100.0) pct = 100.0;
            pthread_mutex_lock(&ctx.lock);
            if (ctx.total_frames > 0) {
                ctx.seek_is_relative = 0;
                ctx.seek_arg_frames = (int64_t)((pct / 100.0) * (double)ctx.total_frames);
                ctx.seek_requested = 1;
                pthread_cond_signal(&ctx.cond);
            }
            pthread_mutex_unlock(&ctx.lock);
            snprintf(resp, sizeof(resp), "{\"seek_pct\": %.1f}\n", pct);
        } else if (strncmp(buf, "BTN_", 4) == 0 || strncmp(buf, "ENC_DELTA ", 10) == 0 ||
                   strncmp(buf, "ENCODER ", 8) == 0 || strncmp(buf, "NAV_OK", 6) == 0 ||
                   strncmp(buf, "SCRUB_START ", 12) == 0 || strncmp(buf, "SCRUB_STOP", 10) == 0) {
            pthread_mutex_lock(&ctx.lock);
            handle_physical_cmd_locked(buf);
            pthread_mutex_unlock(&ctx.lock);
            esp32_link_force_push();
            snprintf(resp, sizeof(resp), "{\"ok\": 1}\n");
        } else if (strncmp(buf, "ESP_LINK ", 9) == 0) {
            int en = atoi(buf + 9) ? 1 : 0;
            esp32_link_set_enabled(en);
            snprintf(resp, sizeof(resp), "{\"esp_link\": %d, \"connected\": %d}\n", en, esp32_link_is_connected());
        } else if (strncmp(buf, "FAVORITES", 9) == 0) {
            char big[16384];
            int pos = 0;
            pos += snprintf(big + pos, sizeof(big) - pos, "{\"favorites\":[");
            int first = 1;
            char e_title[256], e_art[192];
            pthread_mutex_lock(&ctx.lock);
            for (int i = 0; i < g_track_count && pos < (int)sizeof(big) - 300; i++) {
                if (g_tracks[i].favorite) {
                    json_escape(g_tracks[i].title, e_title, sizeof(e_title));
                    json_escape(g_tracks[i].artist, e_art, sizeof(e_art));
                    pos += snprintf(big + pos, sizeof(big) - pos,
                        "%s{\"idx\":%d,\"title\":\"%s\",\"artist\":\"%s\"}",
                        first ? "" : ",", i + 1, e_title, e_art);
                    first = 0;
                }
            }
            pthread_mutex_unlock(&ctx.lock);
            pos += snprintf(big + pos, sizeof(big) - pos, "]}\n");
            write(client, big, pos);
            close(client);
            continue;
        } else if (strncmp(buf, "ALBUMS", 6) == 0) {
            char big[16384];
            int pos = 0;
            pos += snprintf(big + pos, sizeof(big) - pos, "{\"albums\":[");
            char e_name[192], e_art[192];
            pthread_mutex_lock(&ctx.lock);
            for (int a = 0; a < g_album_count && pos < (int)sizeof(big) - 256; a++) {
                json_escape(g_albums[a].name, e_name, sizeof(e_name));
                json_escape(g_albums[a].artist, e_art, sizeof(e_art));
                pos += snprintf(big + pos, sizeof(big) - pos,
                    "%s{\"name\":\"%s\",\"artist\":\"%s\",\"count\":%d,\"first\":%d}",
                    a > 0 ? "," : "", e_name, e_art,
                    g_albums[a].track_count, g_albums[a].first_track_idx + 1);
            }
            pthread_mutex_unlock(&ctx.lock);
            pos += snprintf(big + pos, sizeof(big) - pos, "]}\n");
            write(client, big, pos);
            close(client);
            continue;
        } else if (strncmp(buf, "LIST", 4) == 0) {
            int off = 0, lim = 30;
            sscanf(buf + 4, "%d %d", &off, &lim);
            if (off < 0) off = 0;
            if (lim <= 0 || lim > 100) lim = 30;
            char big[16384];
            int pos = 0;
            pthread_mutex_lock(&ctx.lock);
            pos += snprintf(big + pos, sizeof(big) - pos, "{\"total\":%d,\"offset\":%d,\"tracks\":[", g_track_count, off);
            int end = off + lim;
            if (end > g_track_count) end = g_track_count;
            char e_title[256], e_art[192], e_alb[192];
            for (int i = off; i < end && pos < (int)sizeof(big) - 300; i++) {
                json_escape(g_tracks[i].title, e_title, sizeof(e_title));
                json_escape(g_tracks[i].artist, e_art, sizeof(e_art));
                json_escape(g_tracks[i].album, e_alb, sizeof(e_alb));
                pos += snprintf(big + pos, sizeof(big) - pos,
                    "%s{\"idx\":%d,\"num\":%d,\"title\":\"%s\",\"artist\":\"%s\",\"album\":\"%s\",\"fav\":%d}",
                    i > off ? "," : "", i + 1, g_tracks[i].track_num,
                    e_title, e_art, e_alb, g_tracks[i].favorite);
            }
            pthread_mutex_unlock(&ctx.lock);
            pos += snprintf(big + pos, sizeof(big) - pos, "]}\n");
            write(client, big, pos);
            close(client);
            continue;
        } else if (strncmp(buf, "EXEC ", 5) == 0) {
            const char *cmd = buf + 5;
            char exec_buf[16384];
            char full_cmd[1024];
            snprintf(full_cmd, sizeof(full_cmd), "( %s ) 2>&1", cmd);
            FILE *fp = popen(full_cmd, "r");
            if (fp) {
                size_t bytes = fread(exec_buf, 1, sizeof(exec_buf) - 1, fp);
                exec_buf[bytes] = '\0';
                pclose(fp);
                write(client, exec_buf, bytes);
                close(client);
                continue;
            } else {
                snprintf(resp, sizeof(resp), "ERROR: popen failed\n");
            }
        } else if (strncmp(buf, "STATUS", 6) == 0) {
            pthread_mutex_lock(&ctx.lock);
            if (ctx.current_index < 0 && g_track_count > 0) ctx.current_index = 0;
            const char *st = (ctx.state == STATE_PLAYING) ? "playing" : (ctx.state == STATE_PAUSED) ? "paused" : "stopped";
            int valid = (ctx.current_index >= 0 && ctx.current_index < g_track_count);
            char e_fn[256] = "", e_art[192] = "", e_alb[192] = "";
            if (valid) {
                json_escape(g_tracks[ctx.current_index].title, e_fn, sizeof(e_fn));
                json_escape(g_tracks[ctx.current_index].artist, e_art, sizeof(e_art));
                json_escape(g_tracks[ctx.current_index].album, e_alb, sizeof(e_alb));
            }
            const char *qual = valid ? g_tracks[ctx.current_index].quality_verdict : "UNKNOWN";
            int qbits = valid ? g_tracks[ctx.current_index].quality_bits_real : 0;
            int qcut = valid ? g_tracks[ctx.current_index].quality_cutoff_hz : 0;
            int fav = valid ? g_tracks[ctx.current_index].favorite : 0;
            int teq = valid ? g_tracks[ctx.current_index].eq_custom : 0;
            int rep_t = valid ? g_tracks[ctx.current_index].repeat_today : 0;
            int skp = valid ? g_tracks[ctx.current_index].skip_score : 0;
            int trsh = valid ? g_tracks[ctx.current_index].trash_candidate : 0;
            double pos_sec = ctx.sample_rate ? (double)ctx.current_pos_frames / ctx.sample_rate : 0.0;
            double dur_sec = ctx.sample_rate ? (double)ctx.total_frames / ctx.sample_rate : 0.0;

            snprintf(resp, sizeof(resp),
                "{\"state\":\"%s\",\"track\":\"%s\",\"artist\":\"%s\",\"album\":\"%s\",\"index\":%d,\"total\":%d,\"albums\":%d,\"scanning\":%d,\"pos\":%.1f,\"dur\":%.1f,\"vol\":%d,\"shuffle\":%d,\"mix\":%d,\"tape_fx\":%d,\"eq_profile\":%d,\"track_eq\":%d,\"fav\":%d,\"repeat_today\":%d,\"skip\":%d,\"trash\":%d,\"quality\":\"%s\",\"q_bits\":%d,\"q_cutoff\":%d}\n",
                st, e_fn, e_art, e_alb, ctx.current_index + 1, g_track_count, g_album_count, library_is_scanning(), pos_sec, dur_sec, ctx.volume, ctx.shuffle, g_settings.mix_mode, g_settings.tape_fx_enabled, g_settings.active_eq_profile, teq, fav, rep_t, skp, trsh, qual, qbits, qcut);
            pthread_mutex_unlock(&ctx.lock);
        }

        write(client, resp, strlen(resp));
        close(client);
    }
    close(server_fd);
    return NULL;
}

static void esp_snapshot_cb(EspUiSnapshot *out) {
    pthread_mutex_lock(&ctx.lock);
    snprintf(out->current_screen, sizeof(out->current_screen), "%s", ctx.current_screen[0] ? ctx.current_screen : "player");
    out->nav_dir = ctx.nav_dir;
    ctx.nav_dir = 0; /* consume animation trigger once */
    out->track_idx = ctx.current_index;
    if (ctx.current_index >= 0 && ctx.current_index < g_track_count) {
        TrackMeta *t = &g_tracks[ctx.current_index];
        snprintf(out->title, sizeof(out->title), "%s", t->title);
        snprintf(out->artist, sizeof(out->artist), "%s", t->artist);
        snprintf(out->album, sizeof(out->album), "%s", t->album);
        snprintf(out->track_path, sizeof(out->track_path), "%s", t->path);
        snprintf(out->quality, sizeof(out->quality), "%s", t->quality_verdict);
        out->q_bits = t->quality_bits_real;
        out->q_cutoff = t->quality_cutoff_hz;
        out->lufs_checked = t->lufs_checked;
        out->lufs_val = t->lufs_integrated;
        out->repeat_today = t->repeat_today;
        out->skip_score = t->skip_score;
        out->trash_flag = t->trash_candidate;
        out->track_eq = t->eq_custom;
        out->fav = t->favorite;
    } else {
        snprintf(out->title, sizeof(out->title), "Reflect DAP");
        snprintf(out->quality, sizeof(out->quality), "READY");
    }
    out->state = (ctx.state == STATE_PLAYING) ? 1 : (ctx.state == STATE_PAUSED) ? 2 : 0;
    out->pos_sec = ctx.sample_rate ? (int)(ctx.current_pos_frames / ctx.sample_rate) : 0;
    out->dur_sec = ctx.sample_rate ? (int)(ctx.total_frames / ctx.sample_rate) : 0;
    out->vol = ctx.volume;
    out->mix_mode = g_settings.mix_mode;
    out->tape_fx = g_settings.tape_fx_enabled;
    out->lufs_on = g_settings.lufs_enabled;
    out->bg_style = g_settings.bg_style;
    out->scrub_dir = ctx.scrub_dir;
    out->eq_profile = g_settings.active_eq_profile;
    out->eq_band = ctx.eq_band;
    out->eq_edit_track = ctx.eq_edit_track;
    int p = g_settings.active_eq_profile;
    if (p < 0 || p > 2) p = 0;
    for (int i = 0; i < 7; i++) {
        if (ctx.eq_edit_track && ctx.current_index >= 0 && ctx.current_index < g_track_count) {
            out->eq_vals[i] = g_tracks[ctx.current_index].eq_bands[i];
        } else {
            out->eq_vals[i] = g_settings.eq_profiles[p][i];
        }
    }
    out->menu_cursor = ctx.menu_cursor;
    out->total_tracks = g_track_count;
    out->total_albums = g_album_count;
    snprintf(out->usb_health, sizeof(out->usb_health), "%s", g_usb_health);
    out->ui_seq = ctx.ui_seq;

    /* Settings screen centered item */
    if (strcmp(out->current_screen, "settings") == 0) {
        int si = ctx.menu_cursor;
        if (si < 0) si = 0; if (si > 5) si = 5;
        out->set_idx = si;
        const char *bg_names[4] = { "Waves", "Aura", "Rings", "Pure Dark" };
        if (si == 0) {
            snprintf(out->set_label, sizeof(out->set_label), "Тейп стоп");
            snprintf(out->set_val, sizeof(out->set_val), "%s", g_settings.tape_fx_enabled ? "On" : "Off");
        } else if (si == 1) {
            snprintf(out->set_label, sizeof(out->set_label), "LUFS авто-громкость");
            snprintf(out->set_val, sizeof(out->set_val), "%s", g_settings.lufs_enabled ? "On" : "Off");
        } else if (si == 2) {
            snprintf(out->set_label, sizeof(out->set_label), "Фон интерфейса");
            snprintf(out->set_val, sizeof(out->set_val), "%s", bg_names[g_settings.bg_style & 3]);
        } else if (si == 3) {
            snprintf(out->set_label, sizeof(out->set_label), "Таймер сна");
            if (g_settings.sleep_timer_min > 0) snprintf(out->set_val, sizeof(out->set_val), "%d мин", g_settings.sleep_timer_min);
            else snprintf(out->set_val, sizeof(out->set_val), "Off");
        } else if (si == 4) {
            snprintf(out->set_label, sizeof(out->set_label), "Корзина (.Trash)");
            snprintf(out->set_val, sizeof(out->set_val), "Очистить (%d)", g_trash_count);
        } else {
            snprintf(out->set_label, sizeof(out->set_label), "Wi-Fi сеть");
            snprintf(out->set_val, sizeof(out->set_val), "192.168.5.1");
        }
    }
    /* Library paginated window */
    else if (strcmp(out->current_screen, "library") == 0) {
        out->lib_tab = ctx.lib_tab;
        int tot = (ctx.lib_tab == 0) ? g_track_count : (ctx.lib_tab == 1 ? g_album_count : g_artist_count);
        if (ctx.lib_cursor >= tot && tot > 0) ctx.lib_cursor = tot - 1;
        out->list_cursor = ctx.lib_cursor;
        out->list_total = tot;
        int off = ctx.lib_cursor - 2;
        if (off < 0) off = 0;
        if (tot > ESP_MAX_LIST_ITEMS && off > tot - ESP_MAX_LIST_ITEMS) off = tot - ESP_MAX_LIST_ITEMS;
        out->list_offset = off;
        out->list_count = 0;
        for (int i = off; i < tot && out->list_count < ESP_MAX_LIST_ITEMS; i++) {
            EspListItem *it = &out->items[out->list_count++];
            it->is_dir = (ctx.lib_tab != 0) ? 1 : 0;
            it->is_trash = 0;
            if (ctx.lib_tab == 0) {
                snprintf(it->label, sizeof(it->label), "%s", g_tracks[i].title);
                it->is_trash = g_tracks[i].trash_candidate ? 1 : 0;
            } else if (ctx.lib_tab == 1) {
                snprintf(it->label, sizeof(it->label), "%s (%d)", g_albums[i].name, g_albums[i].track_count);
            } else {
                snprintf(it->label, sizeof(it->label), "%s (%d)", g_artists[i].name, g_artists[i].track_count);
            }
        }
    }
    /* Files paginated window */
    else if (strcmp(out->current_screen, "files") == 0) {
        const char *rel = ctx.files_dir;
        if (strncmp(rel, g_music_root, strlen(g_music_root)) == 0) {
            rel += strlen(g_music_root);
            if (*rel == '/') rel++;
        }
        snprintf(out->files_dir, sizeof(out->files_dir), "/%s", rel);
        out->list_cursor = ctx.file_cursor;
        out->list_total = g_dir_count;
        int off = ctx.file_cursor - 2;
        if (off < 0) off = 0;
        if (g_dir_count > ESP_MAX_LIST_ITEMS && off > g_dir_count - ESP_MAX_LIST_ITEMS) off = g_dir_count - ESP_MAX_LIST_ITEMS;
        out->list_offset = off;
        out->list_count = 0;
        for (int i = off; i < g_dir_count && out->list_count < ESP_MAX_LIST_ITEMS; i++) {
            EspListItem *it = &out->items[out->list_count++];
            snprintf(it->label, sizeof(it->label), "%s", g_dir_entries[i].name);
            it->is_dir = g_dir_entries[i].is_dir;
            it->is_trash = 0;
        }
        out->popup_mode = ctx.popup_mode;
        out->popup_cursor = ctx.popup_cursor;
        const char *pt = strrchr(ctx.popup_target, '/');
        snprintf(out->popup_title, sizeof(out->popup_title), "%s", pt ? pt + 1 : ctx.popup_target);
    }
    pthread_mutex_unlock(&ctx.lock);
}

static void esp_cmd_cb(const char *cmd) {
    pthread_mutex_lock(&ctx.lock);
    handle_physical_cmd_locked(cmd);
    pthread_mutex_unlock(&ctx.lock);
    esp32_link_force_push();
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);

    printf("=== Allwinner V821 Autonomous Hi-Fi DAP Engine ===\n");
    fflush(stdout);
    rng_init();
    settings_load(SETTINGS_PATH);
    g_settings.boot_count++;
    settings_save(SETTINGS_PATH);

    memset(&ctx, 0, sizeof(ctx));
    ctx.current_index = -1;
    ctx.pending_skip_idx = -1;
    ctx.volume = g_settings.master_volume;
    ctx.shuffle = (g_settings.mix_mode > 0) ? 1 : 0;
    ctx.tape_speed = 1.0;
    ctx.eq_dirty = 1;
    snprintf(ctx.current_screen, sizeof(ctx.current_screen), "player");
    pthread_mutex_init(&ctx.lock, NULL);
    pthread_cond_init(&ctx.cond, NULL);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1024 * 1024); // 1 MB stack
    pthread_t th_audio, th_tcp;
    pthread_create(&th_tcp, &attr, tcp_server_thread, NULL);
    pthread_create(&th_audio, &attr, audio_playback_thread, NULL);
    pthread_attr_destroy(&attr);

    // Initialize hardware drivers & storage
    init_hardware_and_storage();
    library_init(&ctx.lock, &ctx.current_index);
    esp32_link_start(esp_snapshot_cb, esp_cmd_cb);

    if (access("/mnt/exUDISK/Music", F_OK) == 0) {
        snprintf(g_music_root, sizeof(g_music_root), "/mnt/exUDISK/Music");
    } else {
        snprintf(g_music_root, sizeof(g_music_root), "/mnt/exUDISK");
    }

    trash_purge_old(0);
    usb_health_refresh();
    pthread_mutex_lock(&ctx.lock);
    files_load_dir_locked(g_music_root);
    pthread_mutex_unlock(&ctx.lock);

    char cache_path[MAX_PATH];
    snprintf(cache_path, sizeof(cache_path), "%s/.library_index.cache", g_music_root);
    int cached = library_load_cache(cache_path);
    printf("[DAP] Loaded %d cached tracks (%d albums). Starting background scan...\n", cached, g_album_count);
    fflush(stdout);

    library_start_bg_scan(g_music_root);

    pthread_mutex_lock(&ctx.lock);
    if (g_track_count > 0) {
        ctx.current_index = 0;
    }
    ctx.state = STATE_STOPPED;
    pthread_mutex_unlock(&ctx.lock);

    pthread_join(th_audio, NULL);
    pthread_join(th_tcp, NULL);
    return 0;
}
