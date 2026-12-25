#ifndef DAP_LIBRARY_H
#define DAP_LIBRARY_H

#include <stdint.h>
#include <pthread.h>

#define MAX_TRACKS 2048
#define MAX_PATH 512
#define MAX_ALBUMS 512
#define EQ_BANDS 7

typedef struct {
    char path[MAX_PATH];
    char filename[160];
    char title[128];
    char artist[96];
    char album[96];
    int  track_num;

    /* Sidecar .txt persistent metadata */
    int      repeat_today;
    char     repeat_day_stamp[16];
    int      repeat_total;
    uint64_t last_played_ts;
    int      skip_score;
    int      favorite;
    int      trash_candidate;

    int      eq_custom;
    float    eq_bands[EQ_BANDS];

    int      quality_checked;
    char     quality_verdict[48];
    int      quality_bits_real;
    int      quality_cutoff_hz;
    int      lufs_checked;
    float    lufs_integrated;
    float    peak_db;
    int      sidecar_loaded;
} TrackMeta;

extern int g_txt_writes;

typedef struct {
    char name[96];
    char artist[96];
    int  track_count;
    int  first_track_idx;
} AlbumInfo;

/* Sidecar .txt helpers (atomic write: .tmp -> fsync -> rename) */
void sidecar_path_for(const char *audio_path, char *out_txt, size_t out_sz);
int  sidecar_load(TrackMeta *t);
int  sidecar_save(const TrackMeta *t);

/* Fast audio header tag reader (FLAC Vorbis Comment / MP3 ID3v2 / ID3v1) */
void read_audio_tags(const char *path, TrackMeta *t);

/* Background scanner & instant cache */
void library_init(pthread_mutex_t *lock, int *current_index_ptr);
int  library_load_cache(const char *cache_path);
int  library_save_cache(const char *cache_path);
void library_start_bg_scan(const char *music_root);
int  library_is_scanning(void);

/* Track list accessors (caller holds lock or uses thread-safe helpers) */
extern TrackMeta g_tracks[MAX_TRACKS];
extern int       g_track_count;
extern AlbumInfo g_albums[MAX_ALBUMS];
extern int       g_album_count;

void library_rebuild_albums_locked(void);
void library_sort_locked(void);

#endif /* DAP_LIBRARY_H */
