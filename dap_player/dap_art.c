#define _FILE_OFFSET_BITS 64
#define _LARGEFILE64_SOURCE
#define _GNU_SOURCE
#include "dap_art.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <math.h>
#include <dirent.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_NO_HDR
#define STBI_NO_LINEAR
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_ONLY_BMP
#include "stb_image.h"

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static uint16_t to_swap565(uint8_t r, uint8_t g, uint8_t b) {
    uint16_t c = (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
    return (uint16_t)((c >> 8) | (c << 8));
}

static void get_dir_of(const char *path, char *out_dir, size_t sz) {
    snprintf(out_dir, sz, "%s", path);
    char *slash = strrchr(out_dir, '/');
    if (slash) *slash = '\0';
    else snprintf(out_dir, sz, ".");
}

static uint8_t *extract_flac_picture(const char *path, int *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    uint8_t hdr[4];
    if (fread(hdr, 1, 4, fp) != 4 || memcmp(hdr, "fLaC", 4) != 0) {
        fclose(fp);
        return NULL;
    }
    uint8_t *img = NULL;
    for (int blk = 0; blk < 24; blk++) {
        uint8_t bh[4];
        if (fread(bh, 1, 4, fp) != 4) break;
        int is_last = (bh[0] & 0x80) != 0;
        int btype = bh[0] & 0x7F;
        uint32_t bsize = ((uint32_t)bh[1] << 16) | ((uint32_t)bh[2] << 8) | (uint32_t)bh[3];

        if (btype == 6 && bsize > 32 && bsize < 4 * 1024 * 1024) {
            uint8_t *buf = (uint8_t *)malloc(bsize);
            if (buf) {
                if (fread(buf, 1, bsize, fp) == bsize) {
                    uint32_t pos = 4; /* skip picture type */
                    if (pos + 4 <= bsize) {
                        uint32_t mime_len = read_be32(buf + pos); pos += 4 + mime_len;
                    }
                    if (pos + 4 <= bsize) {
                        uint32_t desc_len = read_be32(buf + pos); pos += 4 + desc_len + 16; /* skip w,h,depth,colors */
                    }
                    if (pos + 4 <= bsize) {
                        uint32_t pic_len = read_be32(buf + pos); pos += 4;
                        if (pic_len > 16 && pos + pic_len <= bsize) {
                            img = (uint8_t *)malloc(pic_len);
                            if (img) {
                                memcpy(img, buf + pos, pic_len);
                                *out_len = (int)pic_len;
                            }
                        }
                    }
                }
                free(buf);
            }
            if (img) break;
        } else {
            if (fseeko(fp, (off_t)bsize, SEEK_CUR) != 0) break;
        }
        if (is_last) break;
    }
    fclose(fp);
    return img;
}

static uint8_t *extract_mp3_apic(const char *path, int *out_len) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    uint8_t h[10];
    if (fread(h, 1, 10, fp) != 10 || memcmp(h, "ID3", 3) != 0) {
        fclose(fp);
        return NULL;
    }
    uint8_t ver = h[3];
    uint32_t tag_size = ((h[6] & 0x7F) << 21) | ((h[7] & 0x7F) << 14) | ((h[8] & 0x7F) << 7) | (h[9] & 0x7F);
    if (ver < 3 || tag_size < 16 || tag_size > 4 * 1024 * 1024) {
        fclose(fp);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc(tag_size);
    if (!buf) { fclose(fp); return NULL; }
    if (fread(buf, 1, tag_size, fp) != tag_size) {
        free(buf); fclose(fp); return NULL;
    }
    fclose(fp);

    uint8_t *img = NULL;
    uint32_t pos = 0;
    while (pos + 10 <= tag_size) {
        if (buf[pos] == 0) break;
        char fid[5]; memcpy(fid, buf + pos, 4); fid[4] = '\0';
        uint32_t fsz = (ver == 4)
            ? (((buf[pos+4]&0x7F)<<21)|((buf[pos+5]&0x7F)<<14)|((buf[pos+6]&0x7F)<<7)|(buf[pos+7]&0x7F))
            : read_be32(buf + pos + 4);
        pos += 10;
        if (fsz == 0 || pos + fsz > tag_size) break;
        if (strcmp(fid, "APIC") == 0 && fsz > 16) {
            uint32_t p = pos;
            uint8_t enc = buf[p++];
            while (p < pos + fsz && buf[p] != 0) p++; /* MIME */
            p++; /* null */
            if (p < pos + fsz) p++; /* picture type */
            if (enc == 1 || enc == 2) {
                while (p + 1 < pos + fsz && !(buf[p] == 0 && buf[p+1] == 0)) p += 2;
                p += 2;
            } else {
                while (p < pos + fsz && buf[p] != 0) p++;
                p++;
            }
            if (p < pos + fsz) {
                uint32_t pic_len = (pos + fsz) - p;
                img = (uint8_t *)malloc(pic_len);
                if (img) {
                    memcpy(img, buf + p, pic_len);
                    *out_len = (int)pic_len;
                }
            }
            break;
        }
        pos += fsz;
    }
    free(buf);
    return img;
}

static void compute_adaptive_colors(const uint8_t *rgb81, AlbumArt565 *out) {
    uint64_t sum_r = 0, sum_g = 0, sum_b = 0;
    uint32_t n = ART_W * ART_H;

    int best_sat_score = -1;
    uint8_t acc_r = 220, acc_g = 220, acc_b = 220;

    for (uint32_t i = 0; i < n; i++) {
        uint8_t r = rgb81[i * 3 + 0];
        uint8_t g = rgb81[i * 3 + 1];
        uint8_t b = rgb81[i * 3 + 2];
        sum_r += r; sum_g += g; sum_b += b;

        uint8_t mx = r > g ? (r > b ? r : b) : (g > b ? g : b);
        uint8_t mn = r < g ? (r < b ? r : b) : (g < b ? g : b);
        int sat = (int)mx - (int)mn;
        int score = sat * 2 + (int)mx;
        if (mx > 90 && score > best_sat_score) {
            best_sat_score = score;
            acc_r = r; acc_g = g; acc_b = b;
        }
    }

    /* Dark moody background: 14% of average cover color */
    uint8_t avg_r = (uint8_t)(sum_r / n);
    uint8_t avg_g = (uint8_t)(sum_g / n);
    uint8_t avg_b = (uint8_t)(sum_b / n);
    uint8_t bg_r = (uint8_t)(avg_r * 0.14f);
    uint8_t bg_g = (uint8_t)(avg_g * 0.14f);
    uint8_t bg_b = (uint8_t)(avg_b * 0.14f);
    out->bg_rgb888 = ((uint32_t)bg_r << 16) | ((uint32_t)bg_g << 8) | bg_b;

    /* Bright readable accent color */
    uint8_t amax = acc_r > acc_g ? (acc_r > acc_b ? acc_r : acc_b) : (acc_g > acc_b ? acc_g : acc_b);
    if (amax > 0 && amax < 210) {
        float boost = 215.0f / (float)amax;
        int rr = (int)(acc_r * boost); if (rr > 255) rr = 255;
        int gg = (int)(acc_g * boost); if (gg > 255) gg = 255;
        int bb = (int)(acc_b * boost); if (bb > 255) bb = 255;
        acc_r = (uint8_t)rr; acc_g = (uint8_t)gg; acc_b = (uint8_t)bb;
    }
    if (best_sat_score < 40) {
        acc_r = 215; acc_g = 220; acc_b = 225;
    }
    out->accent_rgb888 = ((uint32_t)acc_r << 16) | ((uint32_t)acc_g << 8) | acc_b;
}

int art_load_for_track(const char *track_path, AlbumArt565 *out) {
    memset(out, 0, sizeof(*out));
    out->bg_rgb888 = 0x000000;
    out->accent_rgb888 = 0xFFFFFF;

    char dir[512], cache_path[560];
    get_dir_of(track_path, dir, sizeof(dir));
    int is_root_music = (strcasecmp(dir, "/mnt/exUDISK/Music") == 0);
    if (!is_root_music) {
        snprintf(cache_path, sizeof(cache_path), "%s/.cover_81x81.rgb565", dir);
        FILE *cfp = fopen(cache_path, "rb");
        if (cfp) {
            size_t r1 = fread(out->pixels_swap565, 1, ART_BYTES, cfp);
            size_t r2 = fread(&out->bg_rgb888, 1, 4, cfp);
            size_t r3 = fread(&out->accent_rgb888, 1, 4, cfp);
            fclose(cfp);
            if (r1 == ART_BYTES && r2 == 4 && r3 == 4) {
                out->valid = 1;
                return 1;
            }
        }
    }

    int img_len = 0;
    uint8_t *img_bytes = NULL;
    const char *ext = strrchr(track_path, '.');
    if (ext && strcasecmp(ext, ".flac") == 0) {
        img_bytes = extract_flac_picture(track_path, &img_len);
    } else if (ext && strcasecmp(ext, ".mp3") == 0) {
        img_bytes = extract_mp3_apic(track_path, &img_len);
    }

    int w = 0, h = 0, comp = 0;
    uint8_t *decoded = NULL;
    if (img_bytes && img_len > 0) {
        decoded = stbi_load_from_memory(img_bytes, img_len, &w, &h, &comp, 3);
        free(img_bytes);
    }

    if (!decoded && !is_root_music) {
        const char *names[] = { "cover.jpg", "cover.png", "folder.jpg", "front.jpg", "Cover.jpg", "Telegram-FLACSong.jpg" };
        for (int i = 0; i < 6; i++) {
            char fpath[560];
            snprintf(fpath, sizeof(fpath), "%s/%s", dir, names[i]);
            if (access(fpath, R_OK) == 0) {
                decoded = stbi_load(fpath, &w, &h, &comp, 3);
                if (decoded) break;
            }
        }
        if (!decoded) {
            DIR *dp = opendir(dir);
            if (dp) {
                struct dirent *de;
                while ((de = readdir(dp)) != NULL) {
                    const char *e = strrchr(de->d_name, '.');
                    if (e && (strcasecmp(e, ".jpg") == 0 || strcasecmp(e, ".jpeg") == 0 || strcasecmp(e, ".png") == 0)) {
                        char fpath[560];
                        snprintf(fpath, sizeof(fpath), "%s/%s", dir, de->d_name);
                        decoded = stbi_load(fpath, &w, &h, &comp, 3);
                        if (decoded) break;
                    }
                }
                closedir(dp);
            }
        }
    }

    if (!decoded || w <= 0 || h <= 0) {
        if (decoded) stbi_image_free(decoded);
        return 0;
    }

    /* Box-average resize to 81x81 */
    uint8_t rgb81[ART_W * ART_H * 3];
    for (int dy = 0; dy < ART_H; dy++) {
        int sy0 = (dy * h) / ART_H;
        int sy1 = ((dy + 1) * h) / ART_H;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        if (sy1 > h) sy1 = h;
        for (int dx = 0; dx < ART_W; dx++) {
            int sx0 = (dx * w) / ART_W;
            int sx1 = ((dx + 1) * w) / ART_W;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            if (sx1 > w) sx1 = w;
            uint32_t sr = 0, sg = 0, sb = 0, cnt = 0;
            for (int sy = sy0; sy < sy1; sy++) {
                for (int sx = sx0; sx < sx1; sx++) {
                    const uint8_t *px = decoded + (sy * w + sx) * 3;
                    sr += px[0]; sg += px[1]; sb += px[2];
                    cnt++;
                }
            }
            uint8_t r = (uint8_t)(sr / cnt);
            uint8_t g = (uint8_t)(sg / cnt);
            uint8_t b = (uint8_t)(sb / cnt);
            rgb81[(dy * ART_W + dx) * 3 + 0] = r;
            rgb81[(dy * ART_W + dx) * 3 + 1] = g;
            rgb81[(dy * ART_W + dx) * 3 + 2] = b;
            out->pixels_swap565[dy * ART_W + dx] = to_swap565(r, g, b);
        }
    }
    stbi_image_free(decoded);

    compute_adaptive_colors(rgb81, out);
    out->valid = 1;

    if (!is_root_music) {
        char tmp_path[580];
        snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", cache_path);
        FILE *cfp = fopen(tmp_path, "wb");
        if (cfp) {
            fwrite(out->pixels_swap565, 1, ART_BYTES, cfp);
            fwrite(&out->bg_rgb888, 1, 4, cfp);
            fwrite(&out->accent_rgb888, 1, 4, cfp);
            fflush(cfp);
            fsync(fileno(cfp));
            fclose(cfp);
            unlink(cache_path);
            rename(tmp_path, cache_path);
        }
    }
    return 1;
}
