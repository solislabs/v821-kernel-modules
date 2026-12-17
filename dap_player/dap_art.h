#ifndef DAP_ART_H
#define DAP_ART_H

#include <stdint.h>
#include <stddef.h>

#define ART_W 81
#define ART_H 81
#define ART_BYTES (ART_W * ART_H * 2)

typedef struct {
    uint16_t pixels_swap565[ART_W * ART_H]; /* Big-endian RGB565 for LovyanGFX DMA */
    uint32_t bg_rgb888;                     /* Dark adaptive background color */
    uint32_t accent_rgb888;                 /* Bright adaptive accent color */
    int      valid;
} AlbumArt565;

/* Extracts cover art from FLAC PICTURE, MP3 APIC, or folder cover.jpg/png,
   resizes to 81x81 swap565, computes adaptive bg/accent colors, and caches to .cover_81x81.rgb565 */
int art_load_for_track(const char *track_path, AlbumArt565 *out);

#endif /* DAP_ART_H */
