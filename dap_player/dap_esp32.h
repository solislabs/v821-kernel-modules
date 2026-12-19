#ifndef DAP_ESP32_H
#define DAP_ESP32_H

#include <stdint.h>

typedef struct {
    char     current_screen[24]; /* "player", "stats", "equalizer", "library", "settings", "playlists", "mixes", "queue", "favorites", "files" */
    int      track_idx;
    char     title[128];
    char     artist[96];
    char     album[96];
    char     track_path[512];
    int      state;              /* 0=stopped, 1=playing, 2=paused */
    int      pos_sec;
    int      dur_sec;
    int      vol;
    int      mix_mode;
    int      tape_fx;
    int      eq_profile;
    int      track_eq;
    int      fav;
    int      menu_cursor;
    char     quality[48];
    int      q_bits;
    int      q_cutoff;
    uint32_t bg_rgb888;
    uint32_t accent_rgb888;
} EspUiSnapshot;

typedef void (*EspSnapshotProvider)(EspUiSnapshot *out);
typedef void (*EspCmdCallback)(const char *cmd_line);

void esp32_link_start(EspSnapshotProvider snap_cb, EspCmdCallback cmd_cb);
void esp32_link_set_enabled(int enabled);
int  esp32_link_is_connected(void);
void esp32_link_force_push(void);
void led_pulse_async(uint32_t rgb888, int count);

#endif /* DAP_ESP32_H */
