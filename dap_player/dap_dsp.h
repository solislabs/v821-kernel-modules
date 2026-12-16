#ifndef DAP_DSP_H
#define DAP_DSP_H

#include <stdint.h>
#include "dap_library.h"

/* Global Settings (/mnt/UDISK/dap_settings.cfg) */
typedef struct {
    int   active_eq_profile; /* 0, 1, 2 */
    float eq_profiles[3][EQ_BANDS];
    int   tape_fx_enabled;   /* 0 or 1 */
    int   mix_mode;          /* 0=Seq, 1=SmartShuffle, 2=TopMix, 3=ForgottenMix */
    int   master_volume;     /* 0..100 */
} DapSettings;

extern DapSettings g_settings;

int  settings_load(const char *path);
int  settings_save(const char *path);

/* 7-Band Cascaded Biquad Equalizer */
typedef struct {
    float b0, b1, b2, a1, a2;
    float x1L, x2L, y1L, y2L;
    float x1R, x2R, y1R, y2R;
} BiquadFilter;

typedef struct {
    BiquadFilter bands[EQ_BANDS];
    float preamp;
    int   active;
    uint32_t sample_rate;
} Equalizer7;

void eq_init(Equalizer7 *eq);
void eq_configure(Equalizer7 *eq, uint32_t sample_rate, const float master_gains[EQ_BANDS],
                  int has_track_eq, const float track_gains[EQ_BANDS]);
void eq_process_stereo(Equalizer7 *eq, float *l, float *r);

/* 15-Second Audio Quality Analyzer (Bit-Depth + 4096-pt FFT Spectral Cutoff) */
#define QA_FFT_N 4096

typedef struct {
    int      enabled;
    int      finished;
    uint32_t sample_rate;
    int      container_bits;

    uint64_t active_frames;     /* non-silent frames counted toward 15s */
    uint64_t target_frames;     /* 15 * sample_rate */
    uint32_t bit_or_mask;       /* OR of lower bits to detect fake 24-bit */
    int      has_24bit_lsb;

    float    fft_buf[QA_FFT_N];
    int      fft_pos;
    double   mag_accum[QA_FFT_N / 2];
    int      fft_frames;
} QualityAnalyzer;

void qa_init(QualityAnalyzer *qa, uint32_t sample_rate, int container_bits, int already_checked);
void qa_feed_frames(QualityAnalyzer *qa, const int16_t *stereo_s16, int frames, uint32_t raw_lsb_mask);
int  qa_finalize_if_ready(QualityAnalyzer *qa, TrackMeta *t);

#endif /* DAP_DSP_H */
