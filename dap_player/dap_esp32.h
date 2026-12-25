#ifndef DAP_ESP32_H
#define DAP_ESP32_H

#include <stdint.h>

#define ESP_MAX_LIST_ITEMS 6

typedef struct {
    char label[64];
    int  is_dir;
    int  is_trash;
} EspListItem;

typedef struct {
    char     current_screen[24]; /* "settings","library","equalizer","stats","player","playlists","mixes","queue","favorites","files" */
    int      nav_dir;            /* -1=up, 0=none, +1=down (for pill/screen animation) */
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
    int      lufs_on;
    int      bg_style;           /* 0=Waves, 1=Aura, 2=Rings, 3=PureDark */
    int      scrub_dir;          /* -1, 0, +1 */
    int      eq_profile;         /* 0..2 (displayed as 1..3) */
    int      eq_band;            /* 0..6 */
    int      eq_edit_track;      /* 0=Master Profile, 1=Per-Track EQ */
    int      track_eq;
    float    eq_vals[7];         /* active displayed 7 bands in dB */
    int      fav;
    int      menu_cursor;
    char     quality[48];
    int      q_bits;
    int      q_cutoff;
    float    lufs_val;
    int      lufs_checked;
    int      repeat_today;
    int      skip_score;
    int      trash_flag;
    int      total_tracks;
    int      total_albums;
    char     usb_health[64];

    /* Settings screen centered item */
    int      set_idx;
    char     set_label[48];
    char     set_val[48];

    /* Library / Files paginated window */
    int      lib_tab;            /* 0=All, 1=Albums, 2=Artists */
    int      list_cursor;        /* global selected index */
    int      list_total;
    int      list_offset;        /* index of items[0] */
    int      list_count;         /* 0..ESP_MAX_LIST_ITEMS */
    EspListItem items[ESP_MAX_LIST_ITEMS];

    char     files_dir[64];
    int      popup_mode;         /* 0=none, 1=file_menu, 2=dir_menu, 3=confirm_del */
    int      popup_cursor;
    char     popup_title[48];

    uint32_t bg_rgb888;
    uint32_t accent_rgb888;
    uint32_t ui_seq;             /* bumped whenever any interactive state changes */
} EspUiSnapshot;

typedef void (*EspSnapshotProvider)(EspUiSnapshot *out);
typedef void (*EspCmdCallback)(const char *cmd_line);

void esp32_link_start(EspSnapshotProvider snap_cb, EspCmdCallback cmd_cb);
void esp32_link_set_enabled(int enabled);
int  esp32_link_is_connected(void);
void esp32_link_force_push(void);
void led_pulse_async(uint32_t rgb888, int count);

#endif /* DAP_ESP32_H */
