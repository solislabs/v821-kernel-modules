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
#define DAC_RATE 48000
#define DAC_CHANNELS 2
#define BUFFER_FRAMES 1024
#define FIFO_MAX_FRAMES 8192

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
    int seek_requested;
    int seek_is_relative;
    int64_t seek_arg_frames;
    pthread_mutex_t lock;
    pthread_cond_t cond;
} PlayerContext;

static PlayerContext ctx;
static char g_music_root[MAX_PATH] = "/mnt/exUDISK/Music";
static uint32_t g_rng_state = 0x12345678u;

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

int get_next_index() {
    if (g_track_count == 0) return -1;
    int mode = g_settings.mix_mode;
    if (mode == 0 && !ctx.shuffle) {
        return (ctx.current_index + 1) % g_track_count;
    }
    if (mode == 0 && ctx.shuffle) mode = 1;

    /* Weighted smart selection */
    int best_idx = (int)(rng_next() % (uint32_t)g_track_count);
    uint64_t total_w = 0;
    static uint16_t weights[MAX_TRACKS];

    for (int i = 0; i < g_track_count; i++) {
        if (i == ctx.current_index && g_track_count > 1) {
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

int get_prev_index() {
    if (g_track_count == 0) return -1;
    if (ctx.pending_skip_idx >= 0 && ctx.pending_skip_idx < g_track_count) {
        int back = ctx.pending_skip_idx;
        ctx.pending_skip_idx = -1; /* Cancel skip penalty on return! */
        printf("[STATS] Skip penalty canceled by returning to '%s'\n", g_tracks[back].title);
        fflush(stdout);
        return back;
    }
    if (g_settings.mix_mode > 0 || ctx.shuffle) {
        return get_next_index();
    }
    return (ctx.current_index - 1 + g_track_count) % g_track_count;
}

void *audio_playback_thread(void *arg) {
    struct pcm_config config;
    memset(&config, 0, sizeof(config));
    config.channels = DAC_CHANNELS;
    config.rate = DAC_RATE;
    config.period_size = BUFFER_FRAMES;
    config.period_count = 4;
    config.format = PCM_FORMAT_S16_LE;

    struct pcm *pcm = pcm_open(0, 0, PCM_OUT, &config);
    if (!pcm || !pcm_is_ready(pcm)) {
        printf("[DAP] Failed to open PCM DAC card 0 device 0: %s\n", pcm ? pcm_get_error(pcm) : "null");
        if (pcm) pcm_close(pcm);
        pcm = NULL;
    }

    static int16_t fifo_buf[FIFO_MAX_FRAMES * DAC_CHANNELS];
    static int32_t s32_temp[FIFO_MAX_FRAMES * DAC_CHANNELS];
    static int16_t mono_temp[FIFO_MAX_FRAMES];
    static int16_t dac_buffer[BUFFER_FRAMES * DAC_CHANNELS];
    Equalizer7 eq;
    QualityAnalyzer qa;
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
        ctx.tape_stop_requested = 0;
        ctx.tape_action = ACTION_NONE;
        ctx.spin_up_active = g_settings.tape_fx_enabled ? 1 : 0;
        ctx.tape_speed = g_settings.tape_fx_enabled ? 0.15 : 1.0;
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

        pthread_mutex_lock(&ctx.lock);
        ctx.sample_rate = srate;
        ctx.channels = ch;
        ctx.total_frames = total_f;
        ctx.current_pos_frames = 0;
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
            double speed = ctx.tape_speed;
            int vol = ctx.volume;
            int do_seek = ctx.seek_requested;
            int seek_rel = ctx.seek_is_relative;
            int64_t seek_arg = ctx.seek_arg_frames;
            if (do_seek) ctx.seek_requested = 0;
            if (ctx.eq_dirty) {
                eq_configure(&eq, srate, g_settings.eq_profiles[g_settings.active_eq_profile],
                             g_tracks[playing_idx].eq_custom, g_tracks[playing_idx].eq_bands);
                ctx.eq_dirty = 0;
            }
            if (!skip_committed_this_track && ctx.pending_skip_idx >= 0 &&
                srate > 0 && ctx.current_pos_frames >= (uint64_t)srate * 20ULL) {
                commit_pending_skip_locked();
                skip_committed_this_track = 1;
            }
            if (!completed_marked && total_f > 0 && ctx.current_pos_frames >= (total_f * 4ULL) / 5ULL) {
                mark_track_completed_locked(playing_idx);
                completed_marked = 1;
            }
            pthread_mutex_unlock(&ctx.lock);

            // Handle tape-scrub SEEK / SEEK_REL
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
                if (g_settings.tape_fx_enabled) {
                    ctx.tape_speed = 0.35;
                    ctx.spin_up_active = 1;
                    speed = 0.35;
                    spin_up = 1;
                }
                pthread_mutex_unlock(&ctx.lock);
                esp32_link_force_push();
            }

            // Spin-up logic (0.15 -> 1.0)
            if (spin_up) {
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
            // Tape-stop logic (1.0 -> 0.0)
            else if (tape_stop) {
                speed = g_settings.tape_fx_enabled ? (speed - 0.05) : 0.0;
                if (speed <= 0.05) {
                    speed = 0.0;
                    pthread_mutex_lock(&ctx.lock);
                    ctx.tape_stop_requested = 0;
                    ctx.tape_speed = 0.0;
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
                        ctx.current_index = (action == ACTION_INDEX) ? target_idx : get_next_index();
                        ctx.tape_action = ACTION_NONE;
                        playing = 0;
                        pthread_mutex_unlock(&ctx.lock);
                        break;
                    } else if (action == ACTION_PREV) {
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
                    if (actually_read > 0 && qa.enabled) {
                        qa_feed_frames(&qa, fifo_buf + fifo_count * DAC_CHANNELS, actually_read, raw_lsb_mask);
                        if (qa_finalize_if_ready(&qa, &g_tracks[playing_idx])) {
                            /* Quality saved to .txt */
                        }
                    }
                    fifo_count += actually_read;
                    if (actually_read == 0 && fifo_count <= 2) {
                        pthread_mutex_lock(&ctx.lock);
                        if (!completed_marked) {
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

            float vol_factor = ((float)vol / 100.0f) * (float)(speed * speed);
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
                dac_buffer[j * DAC_CHANNELS + 0] = (int16_t)l;
                dac_buffer[j * DAC_CHANNELS + 1] = (int16_t)r;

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
            settings_save(SETTINGS_PATH);
            snprintf(resp, sizeof(resp), "{\"shuffle\": %d, \"mix\": %d}\n", ctx.shuffle, g_settings.mix_mode);
            pthread_mutex_unlock(&ctx.lock);
        } else if (strncmp(buf, "MIX ", 4) == 0) {
            int m = atoi(buf + 4);
            if (m < 0) m = 0; if (m > 3) m = 3;
            pthread_mutex_lock(&ctx.lock);
            g_settings.mix_mode = m;
            ctx.shuffle = (m > 0) ? 1 : 0;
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
        } else if (strncmp(buf, "ENCODER ", 8) == 0) {
            int delta = atoi(buf + 8);
            int cur_val = 0;
            pthread_mutex_lock(&ctx.lock);
            if (strcmp(ctx.current_screen, "player") == 0 || ctx.current_screen[0] == '\0') {
                int v = ctx.volume + delta;
                if (v < 0) v = 0;
                if (v > 40) v = 40;
                ctx.volume = v;
                g_settings.master_volume = v;
                settings_save(&g_settings);
                cur_val = v;
            } else {
                int max_items = 4;
                if (strcmp(ctx.current_screen, "settings") == 0) max_items = 3;
                else if (strcmp(ctx.current_screen, "equalizer") == 0) max_items = 3;
                else if (strcmp(ctx.current_screen, "mixes") == 0) max_items = 4;
                int c = ctx.menu_cursor + delta;
                if (c < 0) c = 0;
                if (c >= max_items) c = max_items - 1;
                ctx.menu_cursor = c;
                cur_val = c;
            }
            pthread_mutex_unlock(&ctx.lock);
            esp32_link_force_push();
            snprintf(resp, sizeof(resp), "{\"encoder_val\": %d}\n", cur_val);
        } else if (strncmp(buf, "NAV_OK", 6) == 0) {
            pthread_mutex_lock(&ctx.lock);
            if (strcmp(ctx.current_screen, "player") == 0 || ctx.current_screen[0] == '\0') {
                if (ctx.state == STATE_PLAYING) {
                    ctx.tape_action = ACTION_PAUSE;
                    ctx.tape_stop_requested = 1;
                } else {
                    ctx.state = STATE_PLAYING;
                    ctx.spin_up_active = g_settings.tape_fx_enabled ? 1 : 0;
                    ctx.tape_speed = g_settings.tape_fx_enabled ? 0.15 : 1.0;
                    ctx.tape_stop_requested = 0;
                }
                pthread_cond_signal(&ctx.cond);
            } else if (strcmp(ctx.current_screen, "settings") == 0) {
                if (ctx.menu_cursor == 0) {
                    g_settings.tape_fx_enabled = !g_settings.tape_fx_enabled;
                    settings_save(&g_settings);
                } else if (ctx.menu_cursor == 2) {
                    g_settings.active_eq_profile = (g_settings.active_eq_profile % 3) + 1;
                    ctx.eq_dirty = 1;
                    settings_save(&g_settings);
                }
            } else if (strcmp(ctx.current_screen, "mixes") == 0) {
                g_settings.mix_mode = ctx.menu_cursor % 4;
                ctx.shuffle = (g_settings.mix_mode != 0) ? 1 : 0;
                settings_save(&g_settings);
            } else if (strcmp(ctx.current_screen, "equalizer") == 0) {
                g_settings.active_eq_profile = (ctx.menu_cursor % 3) + 1;
                ctx.eq_dirty = 1;
                settings_save(&g_settings);
            } else if (strcmp(ctx.current_screen, "favorites") == 0) {
                if (ctx.current_index >= 0 && ctx.current_index < g_track_count) {
                    if (!g_tracks[ctx.current_index].sidecar_loaded) sidecar_load(&g_tracks[ctx.current_index]);
                    g_tracks[ctx.current_index].favorite = !g_tracks[ctx.current_index].favorite;
                    sidecar_save(&g_tracks[ctx.current_index]);
                }
            }
            pthread_mutex_unlock(&ctx.lock);
            esp32_link_force_push();
            snprintf(resp, sizeof(resp), "{\"nav_ok\": 1}\n");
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
    out->eq_profile = g_settings.active_eq_profile;
    out->menu_cursor = ctx.menu_cursor;
    pthread_mutex_unlock(&ctx.lock);
}

static void esp_cmd_cb(const char *cmd) {
    pthread_mutex_lock(&ctx.lock);
    if (strstr(cmd, "\"next\"")) {
        ctx.tape_action = ACTION_NEXT; ctx.tape_stop_requested = 1; pthread_cond_signal(&ctx.cond);
    } else if (strstr(cmd, "\"prev\"")) {
        ctx.tape_action = ACTION_PREV; ctx.tape_stop_requested = 1; pthread_cond_signal(&ctx.cond);
    } else if (strstr(cmd, "\"toggle\"") || strstr(cmd, "\"play\"") || strstr(cmd, "\"pause\"")) {
        if (ctx.state == STATE_PLAYING) {
            ctx.tape_action = ACTION_PAUSE; ctx.tape_stop_requested = 1;
        } else {
            ctx.state = STATE_PLAYING;
            ctx.spin_up_active = g_settings.tape_fx_enabled ? 1 : 0;
            ctx.tape_speed = g_settings.tape_fx_enabled ? 0.15 : 1.0;
            if (ctx.current_index < 0 && g_track_count > 0) ctx.current_index = get_next_index();
            pthread_cond_signal(&ctx.cond);
        }
    }
    pthread_mutex_unlock(&ctx.lock);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);

    printf("=== Allwinner V821 Autonomous Hi-Fi DAP Engine ===\n");
    fflush(stdout);
    rng_init();
    settings_load(SETTINGS_PATH);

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
