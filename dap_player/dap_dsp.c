#define _GNU_SOURCE
#include "dap_dsp.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

DapSettings g_settings = {
    .active_eq_profile = 0,
    .eq_profiles = {
        { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f }, /* Profile 0: Flat */
        { 3.5f, 2.0f, 0.0f,-1.0f, 0.5f, 2.0f, 3.0f }, /* Profile 1: V-Punch */
        {-1.0f, 0.0f, 1.5f, 2.5f, 2.0f, 0.5f,-0.5f }  /* Profile 2: Vocal/Mid */
    },
    .tape_fx_enabled = 1,
    .mix_mode = 0,
    .master_volume = 30
};

static const float EQ_FREQS[EQ_BANDS] = {
    60.0f, 150.0f, 400.0f, 1000.0f, 2500.0f, 6300.0f, 15000.0f
};

int settings_load(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) return 0;

    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        size_t len = strlen(line);
        while (len > 0 && (line[len-1] == '\n' || line[len-1] == '\r')) line[--len] = '\0';
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        const char *k = line, *v = eq + 1;

        if (strcmp(k, "active_eq_profile") == 0) {
            int p = atoi(v);
            if (p >= 0 && p < 3) g_settings.active_eq_profile = p;
        } else if (strcmp(k, "tape_fx_enabled") == 0) {
            g_settings.tape_fx_enabled = atoi(v) ? 1 : 0;
        } else if (strcmp(k, "mix_mode") == 0) {
            int m = atoi(v);
            if (m >= 0 && m <= 3) g_settings.mix_mode = m;
        } else if (strcmp(k, "master_volume") == 0) {
            int vol = atoi(v);
            if (vol < 0) vol = 0;
            if (vol > 100) vol = 100;
            g_settings.master_volume = vol;
        } else if (strncmp(k, "eq_profile_", 11) == 0) {
            int idx = atoi(k + 11);
            if (idx >= 0 && idx < 3) {
                sscanf(v, "%f,%f,%f,%f,%f,%f,%f",
                       &g_settings.eq_profiles[idx][0], &g_settings.eq_profiles[idx][1],
                       &g_settings.eq_profiles[idx][2], &g_settings.eq_profiles[idx][3],
                       &g_settings.eq_profiles[idx][4], &g_settings.eq_profiles[idx][5],
                       &g_settings.eq_profiles[idx][6]);
            }
        }
    }
    fclose(fp);
    return 1;
}

int settings_save(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    FILE *fp = fopen(tmp, "w");
    if (!fp) return -1;

    fprintf(fp, "active_eq_profile=%d\n", g_settings.active_eq_profile);
    for (int p = 0; p < 3; p++) {
        fprintf(fp, "eq_profile_%d=%.1f,%.1f,%.1f,%.1f,%.1f,%.1f,%.1f\n", p,
                g_settings.eq_profiles[p][0], g_settings.eq_profiles[p][1],
                g_settings.eq_profiles[p][2], g_settings.eq_profiles[p][3],
                g_settings.eq_profiles[p][4], g_settings.eq_profiles[p][5],
                g_settings.eq_profiles[p][6]);
    }
    fprintf(fp, "tape_fx_enabled=%d\n", g_settings.tape_fx_enabled);
    fprintf(fp, "mix_mode=%d\n", g_settings.mix_mode);
    fprintf(fp, "master_volume=%d\n", g_settings.master_volume);

    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    return rename(tmp, path);
}

void eq_init(Equalizer7 *eq) {
    memset(eq, 0, sizeof(*eq));
    eq->preamp = 1.0f;
}

static void calc_peaking_biquad(BiquadFilter *f, float fs, float fc, float gain_db, float Q) {
    if (fc >= fs * 0.45f) fc = fs * 0.45f;
    if (fabsf(gain_db) < 0.05f) {
        f->b0 = 1.0f; f->b1 = 0.0f; f->b2 = 0.0f;
        f->a1 = 0.0f; f->a2 = 0.0f;
        return;
    }
    double A = pow(10.0, (double)gain_db / 40.0);
    double w0 = 2.0 * M_PI * (double)fc / (double)fs;
    double alpha = sin(w0) / (2.0 * (double)Q);
    double cos_w0 = cos(w0);

    double b0 = 1.0 + alpha * A;
    double b1 = -2.0 * cos_w0;
    double b2 = 1.0 - alpha * A;
    double a0 = 1.0 + alpha / A;
    double a1 = -2.0 * cos_w0;
    double a2 = 1.0 - alpha / A;

    f->b0 = (float)(b0 / a0);
    f->b1 = (float)(b1 / a0);
    f->b2 = (float)(b2 / a0);
    f->a1 = (float)(a1 / a0);
    f->a2 = (float)(a2 / a0);
}

void eq_configure(Equalizer7 *eq, uint32_t sample_rate, const float master_gains[EQ_BANDS],
                  int has_track_eq, const float track_gains[EQ_BANDS]) {
    if (sample_rate < 8000) sample_rate = 44100;
    eq->sample_rate = sample_rate;
    float max_boost = 0.0f;
    int any_active = 0;

    for (int i = 0; i < EQ_BANDS; i++) {
        float g = master_gains[i] + (has_track_eq ? track_gains[i] : 0.0f);
        if (g > 15.0f) g = 15.0f;
        if (g < -15.0f) g = -15.0f;
        if (fabsf(g) >= 0.05f) any_active = 1;
        if (g > max_boost) max_boost = g;
        calc_peaking_biquad(&eq->bands[i], (float)sample_rate, EQ_FREQS[i], g, 1.1f);
    }

    eq->active = any_active;
    eq->preamp = (max_boost > 0.2f) ? powf(10.0f, -max_boost / 20.0f) : 1.0f;
}

void eq_process_stereo(Equalizer7 *eq, float *l, float *r) {
    if (!eq->active) return;
    float xL = *l * eq->preamp;
    float xR = *r * eq->preamp;

    for (int i = 0; i < EQ_BANDS; i++) {
        BiquadFilter *f = &eq->bands[i];
        float yL = f->b0 * xL + f->b1 * f->x1L + f->b2 * f->x2L - f->a1 * f->y1L - f->a2 * f->y2L;
        f->x2L = f->x1L; f->x1L = xL;
        f->y2L = f->y1L; f->y1L = yL;
        xL = yL;

        float yR = f->b0 * xR + f->b1 * f->x1R + f->b2 * f->x2R - f->a1 * f->y1R - f->a2 * f->y2R;
        f->x2R = f->x1R; f->x1R = xR;
        f->y2R = f->y1R; f->y1R = yR;
        xR = yR;
    }
    *l = xL;
    *r = xR;
}

/* =========================================================================
 * 15-Second Audio Quality Analyzer (Bit-Depth + 4096-point Radix-2 FFT)
 * ========================================================================= */
static void fft_radix2(float *re, float *im, int n) {
    int j = 0;
    for (int i = 0; i < n; i++) {
        if (i < j) {
            float tr = re[i]; re[i] = re[j]; re[j] = tr;
            float ti = im[i]; im[i] = im[j]; im[j] = ti;
        }
        int m = n >> 1;
        while (m >= 1 && j >= m) { j -= m; m >>= 1; }
        j += m;
    }

    for (int len = 2; len <= n; len <<= 1) {
        double ang = -2.0 * M_PI / (double)len;
        float wlen_r = (float)cos(ang);
        float wlen_i = (float)sin(ang);
        for (int i = 0; i < n; i += len) {
            float wr = 1.0f, wi = 0.0f;
            int half = len >> 1;
            for (int k = 0; k < half; k++) {
                float ur = re[i + k], ui = im[i + k];
                float vr = re[i + k + half] * wr - im[i + k + half] * wi;
                float vi = re[i + k + half] * wi + im[i + k + half] * wr;
                re[i + k]        = ur + vr;
                im[i + k]        = ui + vi;
                re[i + k + half] = ur - vr;
                im[i + k + half] = ui - vi;
                float nwr = wr * wlen_r - wi * wlen_i;
                wi = wr * wlen_i + wi * wlen_r;
                wr = nwr;
            }
        }
    }
}

void qa_init(QualityAnalyzer *qa, uint32_t sample_rate, int container_bits, int already_checked) {
    memset(qa, 0, sizeof(*qa));
    qa->sample_rate = sample_rate ? sample_rate : 44100;
    qa->container_bits = container_bits ? container_bits : 16;
    qa->target_frames = (uint64_t)qa->sample_rate * 15ULL;
    qa->enabled = (!already_checked);
    qa->finished = already_checked ? 1 : 0;
}

static void qa_run_fft(QualityAnalyzer *qa) {
    static float re[QA_FFT_N];
    static float im[QA_FFT_N];
    for (int i = 0; i < QA_FFT_N; i++) {
        float w = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i / (float)(QA_FFT_N - 1)));
        re[i] = qa->fft_buf[i] * w;
        im[i] = 0.0f;
    }
    fft_radix2(re, im, QA_FFT_N);
    for (int b = 0; b < QA_FFT_N / 2; b++) {
        double p = (double)re[b] * (double)re[b] + (double)im[b] * (double)im[b];
        qa->mag_accum[b] += p;
    }
    qa->fft_frames++;
}

void qa_feed_frames(QualityAnalyzer *qa, const int16_t *stereo_s16, int frames, uint32_t raw_lsb_mask) {
    if (!qa->enabled || qa->finished) return;
    qa->bit_or_mask |= raw_lsb_mask;
    if (qa->container_bits >= 24 && (raw_lsb_mask & 0x0000FF00u) != 0) {
        /* Note: for 32-bit left-aligned FLAC s32, bits 8..15 are the bottom 8 bits of 24-bit audio */
        qa->has_24bit_lsb = 1;
    }

    int non_silent = 0;
    for (int i = 0; i < frames; i++) {
        int16_t l = stereo_s16[i * 2];
        int16_t r = stereo_s16[i * 2 + 1];
        if (abs(l) > 60 || abs(r) > 60) non_silent++;

        if (qa->fft_pos < QA_FFT_N) {
            qa->fft_buf[qa->fft_pos++] = ((float)l + (float)r) / 65536.0f;
            if (qa->fft_pos == QA_FFT_N) {
                qa_run_fft(qa);
                /* Skip ahead by setting fft_pos negative so we run ~2 FFTs/sec */
                qa->fft_pos = -(int)(qa->sample_rate / 2);
            }
        } else {
            qa->fft_pos++;
        }
    }
    qa->active_frames += (uint64_t)non_silent;
}

int qa_finalize_if_ready(QualityAnalyzer *qa, TrackMeta *t) {
    if (!qa->enabled || qa->finished) return 0;
    if (qa->active_frames < qa->target_frames || qa->fft_frames < 5) return 0;

    qa->finished = 1;
    qa->enabled = 0;

    double hz_per_bin = (double)qa->sample_rate / (double)QA_FFT_N;
    int bin_1k  = (int)(1000.0 / hz_per_bin);
    int bin_10k = (int)(10000.0 / hz_per_bin);
    if (bin_10k >= QA_FFT_N / 2) bin_10k = QA_FFT_N / 2 - 1;

    /* Baseline average energy in 1 kHz .. 10 kHz */
    double base_sum = 0.0;
    int base_cnt = 0;
    for (int b = bin_1k; b <= bin_10k; b++) {
        base_sum += qa->mag_accum[b] / (double)qa->fft_frames;
        base_cnt++;
    }
    double base_avg = (base_cnt > 0) ? (base_sum / (double)base_cnt) : 1e-12;
    double thresh = base_avg * 1e-5; /* -50 dB below mid-band average */

    /* Scan downward from Nyquist to find real spectral energy ceiling */
    int cutoff_bin = bin_10k;
    int win = 8;
    for (int b = (QA_FFT_N / 2) - win - 1; b > bin_10k; b--) {
        double avg = 0.0;
        for (int k = 0; k < win; k++) {
            avg += qa->mag_accum[b + k] / (double)qa->fft_frames;
        }
        avg /= (double)win;
        if (avg > thresh) {
            cutoff_bin = b + win / 2;
            break;
        }
    }

    int cutoff_hz = (int)((double)cutoff_bin * hz_per_bin);
    int real_bits = (qa->container_bits >= 24 && qa->has_24bit_lsb) ? 24 : 16;

    if (qa->sample_rate >= 44100 && cutoff_hz < 16500) {
        snprintf(t->quality_verdict, sizeof(t->quality_verdict), "MP3_128_TRANSCODE");
    } else if (qa->sample_rate >= 44100 && cutoff_hz < 20100) {
        snprintf(t->quality_verdict, sizeof(t->quality_verdict), "MP3_320_TRANSCODE");
    } else if (qa->sample_rate >= 88200 && cutoff_hz < 23000) {
        snprintf(t->quality_verdict, sizeof(t->quality_verdict), "UPSAMPLED_CD_44K");
    } else if (qa->container_bits >= 24 && !qa->has_24bit_lsb) {
        snprintf(t->quality_verdict, sizeof(t->quality_verdict), "FAKE_24BIT_16PCM");
    } else {
        snprintf(t->quality_verdict, sizeof(t->quality_verdict), "TRUE_%d_%uk",
                 real_bits, (unsigned)(qa->sample_rate / 1000));
    }

    t->quality_checked = 1;
    t->quality_bits_real = real_bits;
    t->quality_cutoff_hz = cutoff_hz;
    sidecar_save(t);

    printf("[QA] Track '%s': %s (real=%d-bit, cutoff=%d Hz)\n",
           t->title, t->quality_verdict, real_bits, cutoff_hz);
    fflush(stdout);
    return 1;
}
