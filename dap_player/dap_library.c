#define _FILE_OFFSET_BITS 64
#define _LARGEFILE64_SOURCE
#define _GNU_SOURCE
#include "dap_library.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/stat.h>

TrackMeta g_tracks[MAX_TRACKS];
int       g_track_count = 0;
AlbumInfo g_albums[MAX_ALBUMS];
int       g_album_count = 0;
int       g_txt_writes = 0;

static pthread_mutex_t *g_lock = NULL;
static int *g_cur_idx_ptr = NULL;
static volatile int g_scanning = 0;
static char g_scan_root[MAX_PATH] = "/mnt/exUDISK/Music";

void library_init(pthread_mutex_t *lock, int *current_index_ptr) {
    g_lock = lock;
    g_cur_idx_ptr = current_index_ptr;
}

int library_is_scanning(void) {
    return g_scanning;
}

static void trim_crlf(char *s) {
    size_t len = strlen(s);
    while (len > 0 && (s[len - 1] == '\r' || s[len - 1] == '\n' || s[len - 1] == ' ' || s[len - 1] == '\t')) {
        s[--len] = '\0';
    }
}

static int parse_leading_track_num(const char *s) {
    if (!s || !isdigit((unsigned char)s[0])) return -1;
    int val = 0;
    int i = 0;
    while (isdigit((unsigned char)s[i]) && i < 4) {
        val = val * 10 + (s[i] - '0');
        i++;
    }
    char next = s[i];
    if (next == '.' || next == ' ' || next == '-' || next == '_' || next == '\0') {
        return val;
    }
    return -1;
}

void sidecar_path_for(const char *audio_path, char *out_txt, size_t out_sz) {
    snprintf(out_txt, out_sz, "%s", audio_path);
    char *dot = strrchr(out_txt, '.');
    char *slash = strrchr(out_txt, '/');
    if (dot && (!slash || dot > slash)) {
        snprintf(dot, out_sz - (size_t)(dot - out_txt), ".txt");
    } else {
        strncat(out_txt, ".txt", out_sz - strlen(out_txt) - 1);
    }
}

static void init_default_meta(TrackMeta *t, const char *path) {
    memset(t, 0, sizeof(*t));
    snprintf(t->path, sizeof(t->path), "%s", path);
    const char *slash = strrchr(path, '/');
    snprintf(t->filename, sizeof(t->filename), "%s", slash ? slash + 1 : path);
    t->track_num = parse_leading_track_num(t->filename);
    snprintf(t->quality_verdict, sizeof(t->quality_verdict), "UNKNOWN");

    /* Default title = filename without extension */
    snprintf(t->title, sizeof(t->title), "%s", t->filename);
    char *dot = strrchr(t->title, '.');
    if (dot) *dot = '\0';

    /* Default album = parent directory name */
    if (slash && slash > path) {
        const char *p = slash - 1;
        while (p > path && *p != '/') p--;
        if (*p == '/') p++;
        size_t alen = (size_t)(slash - p);
        if (alen > 0 && alen < sizeof(t->album)) {
            if (strncasecmp(p, "Music", alen) != 0 && strncasecmp(p, "exUDISK", alen) != 0) {
                memcpy(t->album, p, alen);
                t->album[alen] = '\0';
            }
        }
    }
    if (!t->album[0]) snprintf(t->album, sizeof(t->album), "Singles");
    if (!t->artist[0]) snprintf(t->artist, sizeof(t->artist), "Unknown Artist");
}

int sidecar_load(TrackMeta *t) {
    char txt_path[MAX_PATH];
    sidecar_path_for(t->path, txt_path, sizeof(txt_path));
    FILE *fp = fopen(txt_path, "r");
    if (!fp) return 0;

    char line[512];
    while (fgets(line, sizeof(line), fp)) {
        trim_crlf(line);
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = line;
        const char *v = eq + 1;

        if (strcmp(k, "title") == 0 && v[0]) snprintf(t->title, sizeof(t->title), "%s", v);
        else if (strcmp(k, "artist") == 0 && v[0]) snprintf(t->artist, sizeof(t->artist), "%s", v);
        else if (strcmp(k, "album") == 0 && v[0]) snprintf(t->album, sizeof(t->album), "%s", v);
        else if (strcmp(k, "track_num") == 0) t->track_num = atoi(v);
        else if (strcmp(k, "repeat_today") == 0) t->repeat_today = atoi(v);
        else if (strcmp(k, "repeat_day_stamp") == 0) snprintf(t->repeat_day_stamp, sizeof(t->repeat_day_stamp), "%s", v);
        else if (strcmp(k, "repeat_total") == 0) t->repeat_total = atoi(v);
        else if (strcmp(k, "last_played_ts") == 0) t->last_played_ts = strtoull(v, NULL, 10);
        else if (strcmp(k, "skip_score") == 0) t->skip_score = atoi(v);
        else if (strcmp(k, "favorite") == 0) t->favorite = atoi(v);
        else if (strcmp(k, "trash_candidate") == 0) t->trash_candidate = atoi(v);
        else if (strcmp(k, "eq_custom") == 0) t->eq_custom = atoi(v);
        else if (strcmp(k, "eq_bands") == 0) {
            sscanf(v, "%f,%f,%f,%f,%f,%f,%f",
                   &t->eq_bands[0], &t->eq_bands[1], &t->eq_bands[2],
                   &t->eq_bands[3], &t->eq_bands[4], &t->eq_bands[5], &t->eq_bands[6]);
        }
        else if (strcmp(k, "quality_checked") == 0) t->quality_checked = atoi(v);
        else if (strcmp(k, "quality_verdict") == 0 && v[0]) snprintf(t->quality_verdict, sizeof(t->quality_verdict), "%s", v);
        else if (strcmp(k, "quality_bits_real") == 0) t->quality_bits_real = atoi(v);
        else if (strcmp(k, "quality_cutoff_hz") == 0) t->quality_cutoff_hz = atoi(v);
        else if (strcmp(k, "lufs_checked") == 0) t->lufs_checked = atoi(v);
        else if (strcmp(k, "lufs_integrated") == 0) t->lufs_integrated = (float)atof(v);
        else if (strcmp(k, "peak_db") == 0) t->peak_db = (float)atof(v);
    }
    fclose(fp);
    t->sidecar_loaded = 1;
    return 1;
}

int sidecar_save(const TrackMeta *t) {
    char txt_path[MAX_PATH];
    char tmp_path[MAX_PATH];
    sidecar_path_for(t->path, txt_path, sizeof(txt_path));
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", txt_path);

    FILE *fp = fopen(tmp_path, "w");
    if (!fp) return -1;

    fprintf(fp, "title=%s\n", t->title);
    fprintf(fp, "artist=%s\n", t->artist);
    fprintf(fp, "album=%s\n", t->album);
    fprintf(fp, "track_num=%d\n", t->track_num);
    fprintf(fp, "repeat_today=%d\n", t->repeat_today);
    fprintf(fp, "repeat_day_stamp=%s\n", t->repeat_day_stamp);
    fprintf(fp, "repeat_total=%d\n", t->repeat_total);
    fprintf(fp, "last_played_ts=%llu\n", (unsigned long long)t->last_played_ts);
    fprintf(fp, "skip_score=%d\n", t->skip_score);
    fprintf(fp, "favorite=%d\n", t->favorite);
    fprintf(fp, "trash_candidate=%d\n", t->trash_candidate);
    fprintf(fp, "eq_custom=%d\n", t->eq_custom);
    fprintf(fp, "eq_bands=%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f\n",
            t->eq_bands[0], t->eq_bands[1], t->eq_bands[2],
            t->eq_bands[3], t->eq_bands[4], t->eq_bands[5], t->eq_bands[6]);
    fprintf(fp, "quality_checked=%d\n", t->quality_checked);
    fprintf(fp, "quality_verdict=%s\n", t->quality_verdict);
    fprintf(fp, "quality_bits_real=%d\n", t->quality_bits_real);
    fprintf(fp, "quality_cutoff_hz=%d\n", t->quality_cutoff_hz);
    fprintf(fp, "lufs_checked=%d\n", t->lufs_checked);
    fprintf(fp, "lufs_integrated=%.2f\n", t->lufs_integrated);
    fprintf(fp, "peak_db=%.2f\n", t->peak_db);

    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    g_txt_writes++;
    return rename(tmp_path, txt_path);
}

static uint32_t read_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static void parse_flac_tags(FILE *fp, TrackMeta *t) {
    uint8_t hdr[4];
    if (fread(hdr, 1, 4, fp) != 4 || memcmp(hdr, "fLaC", 4) != 0) return;

    for (int blk = 0; blk < 16; blk++) {
        uint8_t bh[4];
        if (fread(bh, 1, 4, fp) != 4) break;
        int is_last = (bh[0] & 0x80) != 0;
        int btype = bh[0] & 0x7F;
        uint32_t bsize = ((uint32_t)bh[1] << 16) | ((uint32_t)bh[2] << 8) | (uint32_t)bh[3];

        if (btype == 4 && bsize > 8 && bsize < 131072) { /* VORBIS_COMMENT */
            uint8_t *buf = (uint8_t *)malloc(bsize);
            if (buf) {
                if (fread(buf, 1, bsize, fp) == bsize) {
                    uint32_t pos = 0;
                    uint32_t vlen = read_le32(buf + pos); pos += 4;
                    if (pos + vlen + 4 <= bsize) {
                        pos += vlen;
                        uint32_t count = read_le32(buf + pos); pos += 4;
                        for (uint32_t i = 0; i < count && pos + 4 <= bsize; i++) {
                            uint32_t clen = read_le32(buf + pos); pos += 4;
                            if (pos + clen > bsize) break;
                            char item[256];
                            uint32_t cpy = clen < sizeof(item) - 1 ? clen : sizeof(item) - 1;
                            memcpy(item, buf + pos, cpy);
                            item[cpy] = '\0';
                            pos += clen;

                            if (strncasecmp(item, "TITLE=", 6) == 0 && item[6])
                                snprintf(t->title, sizeof(t->title), "%s", item + 6);
                            else if (strncasecmp(item, "ARTIST=", 7) == 0 && item[7])
                                snprintf(t->artist, sizeof(t->artist), "%s", item + 7);
                            else if (strncasecmp(item, "ALBUM=", 6) == 0 && item[6])
                                snprintf(t->album, sizeof(t->album), "%s", item + 6);
                            else if (strncasecmp(item, "TRACKNUMBER=", 12) == 0 && item[12])
                                t->track_num = atoi(item + 12);
                        }
                    }
                }
                free(buf);
            }
            break;
        } else {
            if (fseeko(fp, (off_t)bsize, SEEK_CUR) != 0) break;
        }
        if (is_last) break;
    }
}

static void decode_id3_text(const uint8_t *raw, uint32_t len, char *out, size_t out_sz) {
    if (len <= 1) return;
    uint8_t enc = raw[0];
    const uint8_t *p = raw + 1;
    uint32_t plen = len - 1;

    if (enc == 0 || enc == 3) { /* ISO-8859-1 or UTF-8 */
        size_t cpy = plen < out_sz - 1 ? plen : out_sz - 1;
        memcpy(out, p, cpy);
        out[cpy] = '\0';
        trim_crlf(out);
    } else if (enc == 1 || enc == 2) { /* UTF-16 */
        int le = 1;
        if (plen >= 2 && p[0] == 0xFE && p[1] == 0xFF) { le = 0; p += 2; plen -= 2; }
        else if (plen >= 2 && p[0] == 0xFF && p[1] == 0xFE) { le = 1; p += 2; plen -= 2; }
        size_t oi = 0;
        for (uint32_t i = 0; i + 1 < plen && oi + 4 < out_sz; i += 2) {
            uint16_t ch = le ? (p[i] | (p[i + 1] << 8)) : ((p[i] << 8) | p[i + 1]);
            if (ch == 0) break;
            if (ch < 0x80) {
                out[oi++] = (char)ch;
            } else if (ch < 0x800) {
                out[oi++] = (char)(0xC0 | (ch >> 6));
                out[oi++] = (char)(0x80 | (ch & 0x3F));
            } else {
                out[oi++] = (char)(0xE0 | (ch >> 12));
                out[oi++] = (char)(0x80 | ((ch >> 6) & 0x3F));
                out[oi++] = (char)(0x80 | (ch & 0x3F));
            }
        }
        out[oi] = '\0';
        trim_crlf(out);
    }
}

static void parse_mp3_tags(FILE *fp, TrackMeta *t) {
    uint8_t h[10];
    if (fread(h, 1, 10, fp) == 10 && memcmp(h, "ID3", 3) == 0) {
        uint8_t ver = h[3];
        uint32_t tag_size = ((h[6] & 0x7F) << 21) | ((h[7] & 0x7F) << 14) | ((h[8] & 0x7F) << 7) | (h[9] & 0x7F);
        if (ver >= 3 && tag_size > 10 && tag_size < 262144) {
            uint8_t *buf = (uint8_t *)malloc(tag_size);
            if (buf) {
                if (fread(buf, 1, tag_size, fp) == tag_size) {
                    uint32_t pos = 0;
                    while (pos + 10 <= tag_size) {
                        if (buf[pos] == 0) break;
                        char fid[5];
                        memcpy(fid, buf + pos, 4); fid[4] = '\0';
                        uint32_t fsz = (ver == 4)
                            ? (((buf[pos+4]&0x7F)<<21)|((buf[pos+5]&0x7F)<<14)|((buf[pos+6]&0x7F)<<7)|(buf[pos+7]&0x7F))
                            : read_be32(buf + pos + 4);
                        pos += 10;
                        if (fsz == 0 || pos + fsz > tag_size) break;
                        if (strcmp(fid, "TIT2") == 0) decode_id3_text(buf + pos, fsz, t->title, sizeof(t->title));
                        else if (strcmp(fid, "TPE1") == 0) decode_id3_text(buf + pos, fsz, t->artist, sizeof(t->artist));
                        else if (strcmp(fid, "TALB") == 0) decode_id3_text(buf + pos, fsz, t->album, sizeof(t->album));
                        else if (strcmp(fid, "TRCK") == 0) {
                            char trk[16] = {0};
                            decode_id3_text(buf + pos, fsz, trk, sizeof(trk));
                            if (trk[0]) t->track_num = atoi(trk);
                        }
                        pos += fsz;
                    }
                }
                free(buf);
                return;
            }
        }
    }
    /* ID3v1 fallback */
    if (fseeko(fp, -128, SEEK_END) == 0) {
        uint8_t v1[128];
        if (fread(v1, 1, 128, fp) == 128 && memcmp(v1, "TAG", 3) == 0) {
            char tmp[32];
            memcpy(tmp, v1 + 3, 30); tmp[30] = '\0'; trim_crlf(tmp);
            if (tmp[0]) snprintf(t->title, sizeof(t->title), "%s", tmp);
            memcpy(tmp, v1 + 33, 30); tmp[30] = '\0'; trim_crlf(tmp);
            if (tmp[0]) snprintf(t->artist, sizeof(t->artist), "%s", tmp);
            memcpy(tmp, v1 + 63, 30); tmp[30] = '\0'; trim_crlf(tmp);
            if (tmp[0]) snprintf(t->album, sizeof(t->album), "%s", tmp);
        }
    }
}

void read_audio_tags(const char *path, TrackMeta *t) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    const char *ext = strrchr(path, '.');
    if (ext && strcasecmp(ext, ".flac") == 0) parse_flac_tags(fp, t);
    else if (ext && strcasecmp(ext, ".mp3") == 0) parse_mp3_tags(fp, t);
    fclose(fp);
}

static int track_cmp(const void *a, const void *b) {
    const TrackMeta *ta = (const TrackMeta *)a;
    const TrackMeta *tb = (const TrackMeta *)b;
    int acmp = strcasecmp(ta->album, tb->album);
    if (acmp != 0) return acmp;
    if (ta->track_num >= 0 && tb->track_num >= 0 && ta->track_num != tb->track_num) {
        return ta->track_num - tb->track_num;
    }
    return strcasecmp(ta->filename, tb->filename);
}

void library_sort_locked(void) {
    if (g_track_count > 1) {
        qsort(g_tracks, g_track_count, sizeof(TrackMeta), track_cmp);
    }
}

void library_rebuild_albums_locked(void) {
    g_album_count = 0;
    for (int i = 0; i < g_track_count; i++) {
        int found = -1;
        for (int a = 0; a < g_album_count; a++) {
            if (strcasecmp(g_albums[a].name, g_tracks[i].album) == 0) {
                found = a;
                break;
            }
        }
        if (found >= 0) {
            g_albums[found].track_count++;
        } else if (g_album_count < MAX_ALBUMS) {
            AlbumInfo *al = &g_albums[g_album_count++];
            snprintf(al->name, sizeof(al->name), "%s", g_tracks[i].album);
            snprintf(al->artist, sizeof(al->artist), "%s", g_tracks[i].artist);
            al->track_count = 1;
            al->first_track_idx = i;
        }
    }
}

int library_load_cache(const char *cache_path) {
    FILE *fp = fopen(cache_path, "r");
    if (!fp) return 0;

    char line[1024];
    int loaded = 0;
    pthread_mutex_lock(g_lock);
    g_track_count = 0;
    while (fgets(line, sizeof(line), fp) && g_track_count < MAX_TRACKS) {
        trim_crlf(line);
        if (!line[0]) continue;
        /* Format: path|title|artist|album|track_num */
        char *p1 = strchr(line, '|');
        char *p2 = p1 ? strchr(p1 + 1, '|') : NULL;
        char *p3 = p2 ? strchr(p2 + 1, '|') : NULL;
        char *p4 = p3 ? strchr(p3 + 1, '|') : NULL;
        if (!p1 || !p2 || !p3 || !p4) continue;
        *p1 = *p2 = *p3 = *p4 = '\0';

        TrackMeta *t = &g_tracks[g_track_count++];
        init_default_meta(t, line);
        if (p1[1]) snprintf(t->title, sizeof(t->title), "%s", p1 + 1);
        if (p2[1]) snprintf(t->artist, sizeof(t->artist), "%s", p2 + 1);
        if (p3[1]) snprintf(t->album, sizeof(t->album), "%s", p3 + 1);
        t->track_num = atoi(p4 + 1);
        loaded++;
    }
    library_sort_locked();
    library_rebuild_albums_locked();
    pthread_mutex_unlock(g_lock);
    fclose(fp);
    return loaded;
}

int library_save_cache(const char *cache_path) {
    char tmp[MAX_PATH];
    snprintf(tmp, sizeof(tmp), "%s.tmp", cache_path);
    FILE *fp = fopen(tmp, "w");
    if (!fp) return -1;

    pthread_mutex_lock(g_lock);
    for (int i = 0; i < g_track_count; i++) {
        TrackMeta *t = &g_tracks[i];
        fprintf(fp, "%s|%s|%s|%s|%d\n", t->path, t->title, t->artist, t->album, t->track_num);
    }
    pthread_mutex_unlock(g_lock);

    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    return rename(tmp, cache_path);
}

static int is_audio_file(const char *name) {
    const char *ext = strrchr(name, '.');
    if (!ext) return 0;
    return (strcasecmp(ext, ".flac") == 0 || strcasecmp(ext, ".wav") == 0 || strcasecmp(ext, ".mp3") == 0);
}

static int path_exists_in_library(const char *path) {
    int found = 0;
    pthread_mutex_lock(g_lock);
    for (int i = 0; i < g_track_count; i++) {
        if (strcmp(g_tracks[i].path, path) == 0) {
            found = 1;
            break;
        }
    }
    pthread_mutex_unlock(g_lock);
    return found;
}

static void bg_scan_dir(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        if (strcasecmp(ent->d_name, "System Volume Information") == 0) continue;
        if (strcasecmp(ent->d_name, "modules") == 0) continue;
        if (strcasecmp(ent->d_name, "_Trash") == 0) continue;

        char full_path[MAX_PATH];
        snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, ent->d_name);

        struct stat st;
        if (stat(full_path, &st) != 0) continue;

        if (S_ISDIR(st.st_mode)) {
            bg_scan_dir(full_path);
        } else if (S_ISREG(st.st_mode) && is_audio_file(ent->d_name)) {
            if (!path_exists_in_library(full_path)) {
                TrackMeta t;
                init_default_meta(&t, full_path);
                if (!sidecar_load(&t)) {
                    read_audio_tags(full_path, &t);
                    sidecar_save(&t);
                }
                pthread_mutex_lock(g_lock);
                if (g_track_count < MAX_TRACKS) {
                    g_tracks[g_track_count++] = t;
                }
                pthread_mutex_unlock(g_lock);
                /* Yield CPU briefly so audio playback & TCP stay responsive */
                usleep(2000);
            }
        }
    }
    closedir(d);
}

static void *bg_scanner_worker(void *arg) {
    (void)arg;
    nice(5);
    g_scanning = 1;
    printf("[LIB] Background scan started: %s\n", g_scan_root);
    fflush(stdout);

    bg_scan_dir(g_scan_root);

    pthread_mutex_lock(g_lock);
    char cur_path[MAX_PATH] = "";
    if (g_cur_idx_ptr && *g_cur_idx_ptr >= 0 && *g_cur_idx_ptr < g_track_count) {
        snprintf(cur_path, sizeof(cur_path), "%s", g_tracks[*g_cur_idx_ptr].path);
    }
    library_sort_locked();
    library_rebuild_albums_locked();
    if (cur_path[0] && g_cur_idx_ptr) {
        for (int i = 0; i < g_track_count; i++) {
            if (strcmp(g_tracks[i].path, cur_path) == 0) {
                *g_cur_idx_ptr = i;
                break;
            }
        }
    }
    int total = g_track_count;
    int albums = g_album_count;
    pthread_mutex_unlock(g_lock);

    char cache_path[MAX_PATH];
    snprintf(cache_path, sizeof(cache_path), "%s/.library_index.cache", g_scan_root);
    library_save_cache(cache_path);

    g_scanning = 0;
    printf("[LIB] Background scan finished: %d tracks, %d albums\n", total, albums);
    fflush(stdout);
    return NULL;
}

void library_start_bg_scan(const char *music_root) {
    if (g_scanning) return;
    if (music_root && music_root[0]) {
        snprintf(g_scan_root, sizeof(g_scan_root), "%s", music_root);
    }
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_setstacksize(&attr, 512 * 1024);
    pthread_create(&th, &attr, bg_scanner_worker, NULL);
    pthread_attr_destroy(&attr);
}
