#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "vmupro_sdk.h"
#include "libretro.h"
#include <streams/file_stream.h>
#include "bg_assets.h"

#define ROM_DIR      "/sdcard/roms/ngpc"
#define SAVES_ROOT   "/sdcard/saves"
#define STATE_DIR    "/sdcard/saves/ngpc"
#define CFG_PATH     "/sdcard/saves/ngpc/ngpc.cfg"
#define LAST_PATH    "/sdcard/saves/ngpc/last.txt"
#define CFG_MAGIC    0x4E475036u

/* =========================================================================
 * Options Menu Tiled Background Scroll Settings (tile.jpg)
 * - MENU_SCROLL_US_PER_PX: Microseconds per 1-pixel step (HIGHER = SLOWER)
 *     e.g. 75000 = ~13 px/sec (slow), 40000 = ~25 px/sec, 120000 = very slow
 * - MENU_SCROLL_DIR_X: +1 = scroll LEFT, -1 = scroll RIGHT, 0 = no X scroll
 * - MENU_SCROLL_DIR_Y: +1 = scroll UP,   -1 = scroll DOWN,  0 = no Y scroll
 * ========================================================================= */
#define MENU_SCROLL_US_PER_PX 75000ULL
#define MENU_SCROLL_DIR_X     1
#define MENU_SCROLL_DIR_Y     1

extern unsigned char *mainram;
extern unsigned char *mainrom;
extern unsigned char *cpurom;
extern unsigned char *mame4all_cz80_rom;
extern unsigned char *mame4all_cz80_ram;
extern uint16_t *dacBufferL;
extern int *totalpalette;

size_t g_mainrom_capacity = 0;

/* Keep hot framebuffer and DAC ringbuffer in aligned static RAM */
static uint16_t s_screen_pixels[160 * 152] __attribute__((aligned(4)));
static uint16_t s_dac_buf[8192] __attribute__((aligned(4)));

typedef struct {
    uint32_t magic;
    int scale_mode;
    int lcd_filter;
    int frameskip_mode;
    uint8_t volume;
    uint8_t brightness;
    uint8_t native_bg;
    uint8_t show_fps;
    uint8_t quick_resume;
    uint8_t smooth_audio;
} ngpc_cfg_t;

static bool g_running = true;
static bool g_reload_rom = false;
static bool g_quick_resume_pending = false;
static char g_quick_resume_rom[256] = {0};
static char g_cur_rom_path[256] = {0};

static int  g_scale_mode = 0;     /* 0=1.5X, 1=1:1, 2=2X Crop */
static int  g_lcd_filter = 0;     /* 0=OFF, 1=Scanlines, 2=LCD Grid */
static bool g_native_bg = true;   /* background.jpg bezel in 1:1 Native mode */
static bool g_show_fps = false;
static bool g_quick_resume = false;
static bool g_smooth_audio = true;/* Dynamic audio rate cushion prevents crackles */
static uint8_t g_volume = 80;     /* 0..100 in steps of 10 */
static uint8_t g_brightness = 80; /* 10..100 in steps of 10 */
static int  g_frameskip_mode = 1; /* 0=Off, 1=Auto, 2=30fps (1/2), 3=20fps (1/3) */
static bool g_vars_dirty = false;
static uint32_t g_frame_toggle = 0;
static int  g_audio_fill_pct = 0;

static int  g_clear_frames = 4;
static uint16_t g_input_bits = 0;
static struct retro_game_info_ext g_game_ext;
static struct retro_audio_buffer_status_callback g_audio_status_cb = { NULL };

static uint64_t g_scale_us_accum = 0;
static uint64_t g_push_us_accum = 0;
static uint32_t g_vid_frames = 0;
static char g_fps_str[56] = "FPS:--.-";

/* Perceptual 10-step volume curve in Q8 (0..256) */
static const uint16_t k_vol_q8[11] = {
    0, 4, 8, 14, 24, 40, 64, 100, 148, 200, 256
};

/* Allocator wrappers for RACE */
void *race_malloc(size_t sz) {
    if (sz == 0) sz = 1;
    uint8_t *raw = (uint8_t *)malloc(sz + 16);
    if (!raw) return NULL;
    ((size_t *)raw)[0] = sz;
    return raw + 16;
}

void *race_calloc(size_t n, size_t s) {
    size_t tot = n * s;
    if (tot == sizeof(s_screen_pixels)) {
        memset(s_screen_pixels, 0, sizeof(s_screen_pixels));
        return s_screen_pixels;
    }
    void *p = race_malloc(tot);
    if (p) memset(p, 0, tot);
    return p;
}

void race_free(void *ptr) {
    if (!ptr || ptr == s_screen_pixels || ptr == s_dac_buf) return;
    free((uint8_t *)ptr - 16);
}

void *race_realloc(void *ptr, size_t new_sz) {
    if (!ptr) return race_malloc(new_sz);
    if (new_sz == 0) { race_free(ptr); return NULL; }
    size_t old_sz = ((size_t *)((uint8_t *)ptr - 16))[0];
    void *np = race_malloc(new_sz);
    if (!np) return NULL;
    memcpy(np, ptr, (old_sz < new_sz) ? old_sz : new_sz);
    race_free(ptr);
    return np;
}

/* Standard C library implementations */
long strtol(const char *s, char **endptr, int base) {
    const char *p = s;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
    int sign = 1;
    if (*p == '-') { sign = -1; p++; }
    else if (*p == '+') p++;
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        base = 16; p += 2;
    } else if (base == 0 && p[0] == '0') {
        base = 8; p++;
    } else if (base == 0) {
        base = 10;
    }
    long val = 0;
    const char *start = p;
    while (*p) {
        int d = -1;
        if (*p >= '0' && *p <= '9') d = *p - '0';
        else if (*p >= 'a' && *p <= 'z') d = *p - 'a' + 10;
        else if (*p >= 'A' && *p <= 'Z') d = *p - 'A' + 10;
        if (d < 0 || d >= base) break;
        val = val * base + d;
        p++;
    }
    if (endptr) *endptr = (char *)((p == start) ? s : p);
    return val * sign;
}

int atoi(const char *s) {
    return (int)strtol(s, NULL, 10);
}

char *strcpy(char *dest, const char *src) {
    char *d = dest;
    while ((*d++ = *src++));
    return dest;
}

char *strcat(char *dest, const char *src) {
    char *d = dest;
    while (*d) d++;
    while ((*d++ = *src++));
    return dest;
}

int strncmp(const char *s1, const char *s2, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s1[i] != s2[i]) return (unsigned char)s1[i] - (unsigned char)s2[i];
        if (!s1[i]) return 0;
    }
    return 0;
}

void *memmove(void *dest, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dest;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) {
        for (size_t i = 0; i < n; i++) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0; i--) d[i - 1] = s[i - 1];
    }
    return dest;
}

ldiv_t ldiv(long numer, long denom) {
    ldiv_t r;
    r.quot = (denom != 0) ? (numer / denom) : 0;
    r.rem  = (denom != 0) ? (numer % denom) : 0;
    return r;
}

time_t time(time_t *tloc) {
    time_t t = 1700000000LL;
    if (tloc) *tloc = t;
    return t;
}

struct tm *localtime(const time_t *timep) {
    (void)timep;
    static struct tm t = {
        .tm_sec = 0, .tm_min = 0, .tm_hour = 12,
        .tm_mday = 1, .tm_mon = 0, .tm_year = 126,
        .tm_wday = 0, .tm_yday = 0, .tm_isdst = 0
    };
    return &t;
}

/* Filestream implementation for Libretro VFS */
void filestream_vfs_init(const struct retro_vfs_interface_info *vfs_info) {
    (void)vfs_info;
}

struct RFILE {
    FILE *fp;
};

RFILE *filestream_open(const char *path, unsigned mode, unsigned hints) {
    (void)hints;
    const char *m = "rb";
    if ((mode & RETRO_VFS_FILE_ACCESS_READ_WRITE) == RETRO_VFS_FILE_ACCESS_READ_WRITE) m = "r+b";
    else if (mode & RETRO_VFS_FILE_ACCESS_WRITE) m = "wb";
    FILE *fp = fopen(path, m);
    if (!fp) return NULL;
    RFILE *rf = (RFILE *)malloc(sizeof(RFILE));
    if (!rf) { fclose(fp); return NULL; }
    rf->fp = fp;
    return rf;
}

int filestream_close(RFILE *stream) {
    if (!stream) return -1;
    int r = fclose(stream->fp);
    free(stream);
    return r;
}

int64_t filestream_read(RFILE *stream, void *s, int64_t len) {
    if (!stream || len <= 0) return 0;
    return (int64_t)fread(s, 1, (size_t)len, stream->fp);
}

int64_t filestream_write(RFILE *stream, const void *s, int64_t len) {
    if (!stream || len <= 0) return 0;
    return (int64_t)fwrite(s, 1, (size_t)len, stream->fp);
}

int64_t filestream_seek(RFILE *stream, int64_t offset, int seek_position) {
    if (!stream) return -1;
    int w = SEEK_SET;
    if (seek_position == RETRO_VFS_SEEK_POSITION_CURRENT) w = SEEK_CUR;
    else if (seek_position == RETRO_VFS_SEEK_POSITION_END) w = SEEK_END;
    return (int64_t)fseek(stream->fp, (long)offset, w);
}

int64_t filestream_tell(RFILE *stream) {
    if (!stream) return -1;
    return (int64_t)ftell(stream->fp);
}

int64_t filestream_get_size(RFILE *stream) {
    if (!stream) return -1;
    long cur = ftell(stream->fp);
    fseek(stream->fp, 0, SEEK_END);
    long end = ftell(stream->fp);
    fseek(stream->fp, cur, SEEK_SET);
    return (int64_t)end;
}

int filestream_eof(RFILE *stream) {
    if (!stream) return 1;
    return (ftell(stream->fp) >= filestream_get_size(stream)) ? 1 : 0;
}

/* Settings & Save State Helpers */
static void load_settings(void) {
    uint8_t os_vol = vmupro_get_global_volume();
    if (os_vol <= 100) {
        g_volume = (uint8_t)(((os_vol + 5) / 10) * 10);
    }
    uint8_t os_br = vmupro_get_global_brightness();
    if (os_br >= 10 && os_br <= 100) {
        g_brightness = (uint8_t)(((os_br + 5) / 10) * 10);
    } else {
        g_brightness = 80;
    }

    FILE *fp = fopen(CFG_PATH, "rb");
    if (!fp) return;
    ngpc_cfg_t cfg;
    size_t rd = fread(&cfg, 1, sizeof(cfg), fp);
    fclose(fp);
    if (rd == sizeof(cfg) && cfg.magic == CFG_MAGIC) {
        if (cfg.scale_mode >= 0 && cfg.scale_mode <= 2) g_scale_mode = cfg.scale_mode;
        if (cfg.lcd_filter >= 0 && cfg.lcd_filter <= 2) g_lcd_filter = cfg.lcd_filter;
        if (cfg.frameskip_mode >= 0 && cfg.frameskip_mode <= 3) g_frameskip_mode = cfg.frameskip_mode;
        if (cfg.volume <= 100) g_volume = (uint8_t)(((cfg.volume + 5) / 10) * 10);
        if (cfg.brightness >= 10 && cfg.brightness <= 100) {
            g_brightness = (uint8_t)(((cfg.brightness + 5) / 10) * 10);
            vmupro_set_global_brightness(g_brightness);
        }
        g_native_bg = (cfg.native_bg != 0);
        g_show_fps = (cfg.show_fps != 0);
        g_quick_resume = (cfg.quick_resume != 0);
        g_smooth_audio = (cfg.smooth_audio != 0);
    }
}

static bool save_settings(void) {
    ngpc_cfg_t cfg = {
        .magic = CFG_MAGIC,
        .scale_mode = g_scale_mode,
        .lcd_filter = g_lcd_filter,
        .frameskip_mode = g_frameskip_mode,
        .volume = g_volume,
        .brightness = g_brightness,
        .native_bg = g_native_bg ? 1 : 0,
        .show_fps = g_show_fps ? 1 : 0,
        .quick_resume = g_quick_resume ? 1 : 0,
        .smooth_audio = g_smooth_audio ? 1 : 0
    };
    FILE *fp = fopen(CFG_PATH, "wb");
    if (!fp) return false;
    size_t wr = fwrite(&cfg, 1, sizeof(cfg), fp);
    fclose(fp);
    return (wr == sizeof(cfg));
}

static void restore_default_settings(void) {
    g_scale_mode = 0;
    g_lcd_filter = 0;
    g_frameskip_mode = 1;
    g_native_bg = true;
    g_show_fps = false;
    g_quick_resume = false;
    g_smooth_audio = true;
    g_volume = 80;
    g_brightness = 80;
    g_vars_dirty = true;
    vmupro_set_global_brightness(g_brightness);
    save_settings();
}

static void build_state_path(const char *rom_path, char *out, size_t out_sz) {
    const char *base = rom_path;
    for (const char *p = rom_path; *p; p++) {
        if (*p == '/') base = p + 1;
    }
    vmupro_snprintf(out, out_sz, "%s/%s.sta", STATE_DIR, base);
}

static bool state_exists_for_rom(const char *rom_path) {
    char st_path[300];
    build_state_path(rom_path, st_path, sizeof(st_path));
    FILE *fp = fopen(st_path, "rb");
    if (!fp) return false;
    fclose(fp);
    return true;
}

static bool save_state_for_rom(const char *rom_path) {
    if (!vmupro_folder_exists(SAVES_ROOT)) vmupro_create_folder(SAVES_ROOT);
    if (!vmupro_folder_exists(STATE_DIR)) vmupro_create_folder(STATE_DIR);

    size_t sz = retro_serialize_size();
    if (sz == 0) return false;
    void *buf = race_malloc(sz);
    if (!buf) return false;

    bool ok = retro_serialize(buf, sz);
    if (ok) {
        char st_path[300];
        build_state_path(rom_path, st_path, sizeof(st_path));
        FILE *fp = fopen(st_path, "wb");
        if (fp) {
            ok = (fwrite(buf, 1, sz, fp) == sz);
            fclose(fp);
        } else {
            ok = false;
        }
    }
    race_free(buf);

    if (ok) {
        FILE *lfp = fopen(LAST_PATH, "wb");
        if (lfp) {
            size_t len = strlen(rom_path);
            fwrite(rom_path, 1, len, lfp);
            fclose(lfp);
        }
    }
    return ok;
}

static bool load_state_for_rom(const char *rom_path) {
    char st_path[300];
    build_state_path(rom_path, st_path, sizeof(st_path));
    FILE *fp = fopen(st_path, "rb");
    if (!fp) return false;

    size_t sz = retro_serialize_size();
    if (sz == 0) { fclose(fp); return false; }
    void *buf = race_malloc(sz);
    if (!buf) { fclose(fp); return false; }

    size_t rd = fread(buf, 1, sz, fp);
    fclose(fp);

    bool ok = false;
    if (rd == sz) {
        ok = retro_unserialize(buf, sz);
    }
    race_free(buf);
    return ok;
}

static bool read_last_state_rom(char *out, size_t out_sz) {
    FILE *fp = fopen(LAST_PATH, "rb");
    if (!fp) return false;
    size_t rd = fread(out, 1, out_sz - 1, fp);
    fclose(fp);
    if (rd == 0) return false;
    out[rd] = '\0';
    while (rd > 0 && (out[rd - 1] == '\n' || out[rd - 1] == '\r')) {
        out[--rd] = '\0';
    }
    return (rd > 0);
}

/* Libretro Callbacks */
static bool env_cb(unsigned cmd, void *data) {
    switch (cmd) {
        case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
            enum retro_pixel_format *fmt = (enum retro_pixel_format *)data;
            return (*fmt == RETRO_PIXEL_FORMAT_RGB565);
        }
        case RETRO_ENVIRONMENT_GET_CAN_DUPE:
            if (data) *(bool *)data = true;
            return true;
        case RETRO_ENVIRONMENT_GET_INPUT_BITMASKS:
            return true;
        case RETRO_ENVIRONMENT_GET_GAME_INFO_EXT:
            if (data) *(const struct retro_game_info_ext **)data = &g_game_ext;
            return true;
        case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
        case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
            if (data) *(const char **)data = ROM_DIR;
            return true;
        case RETRO_ENVIRONMENT_SET_AUDIO_BUFFER_STATUS_CALLBACK:
            if (data) g_audio_status_cb = *(const struct retro_audio_buffer_status_callback *)data;
            else g_audio_status_cb.callback = NULL;
            return true;
        case RETRO_ENVIRONMENT_SET_MINIMUM_AUDIO_LATENCY:
            return true;
        case RETRO_ENVIRONMENT_GET_AUDIO_VIDEO_ENABLE:
            if (data) {
                if (g_frameskip_mode == 2) {
                    *(int *)data = (g_frame_toggle & 1u) ? 0x2 : 0x3;
                } else if (g_frameskip_mode == 3) {
                    *(int *)data = ((g_frame_toggle % 3u) == 0) ? 0x3 : 0x2;
                } else {
                    *(int *)data = 0x3;
                }
            }
            return true;
        case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:
            if (data) {
                *(bool *)data = g_vars_dirty;
                g_vars_dirty = false;
            }
            return true;
        case RETRO_ENVIRONMENT_GET_VARIABLE: {
            struct retro_variable *var = (struct retro_variable *)data;
            if (var && var->key) {
                if (strcmp(var->key, "race_language") == 0) {
                    var->value = "english";
                    return true;
                }
                if (strcmp(var->key, "race_audio_quality") == 0) {
                    var->value = "fast";
                    return true;
                }
                if (strcmp(var->key, "race_audio_samplerate") == 0) {
                    var->value = "44100";
                    return true;
                }
                if (strcmp(var->key, "race_frameskip") == 0) {
                    var->value = (g_frameskip_mode == 1) ? "auto" : "disabled";
                    return true;
                }
                if (strcmp(var->key, "race_frameskip_threshold") == 0) {
                    var->value = "40";
                    return true;
                }
            }
            return false;
        }
        default:
            return false;
    }
}

/* 50% dim for Big-Endian RGB565 */
static inline uint16_t dim50_be16(uint16_t v) {
    return (uint16_t)(((v >> 1) & 0x6F7Bu) | ((v & 1u) << 15));
}

static inline uint32_t dim50_be32(uint32_t v) {
    return ((v >> 1) & 0x6F7B6F7Bu) | ((v & 0x00010001u) << 15);
}

static inline uint16_t rgb_to_be565(uint8_t r, uint8_t g, uint8_t b) {
    uint16_t le = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
    return (uint16_t)((le >> 8) | (le << 8));
}

static void video_cb(const void *data, unsigned width, unsigned height, size_t pitch) {
    if (!data) return;
    uint64_t t0 = vmupro_get_time_us();

    uint16_t *dst_fb = (uint16_t *)vmupro_get_back_buffer();
    if (!dst_fb) return;

    if (g_clear_frames > 0) {
        if (g_scale_mode == 1 && g_native_bg && width == 160 && height == 152) {
            memcpy(dst_fb, k_native_bg, 240 * 240 * sizeof(uint16_t));
        } else {
            memset(dst_fb, 0, 240 * 240 * sizeof(uint16_t));
        }
        g_clear_frames--;
    }

    const uint8_t *src_bytes = (const uint8_t *)data;
    uint32_t line_buf[120];
    uint32_t line_buf_dim[120];

    if (g_scale_mode == 1 || width != 160 || height != 152) {
        int sx = (240 - (int)width) / 2;
        int sy = (240 - (int)height) / 2;
        if (sx < 0) sx = 0;
        if (sy < 0) sy = 0;
        unsigned cw = (width > 240) ? 240 : width;
        unsigned ch = (height > 240) ? 240 : height;
        size_t copy_bytes = cw * sizeof(uint16_t);

        for (unsigned y = 0; y < ch; y++) {
            const uint8_t *row = src_bytes + y * pitch;
            uint16_t *d = dst_fb + (sy + y) * 240 + sx;
            if (g_lcd_filter != 0 && (y & 1u) && (((uintptr_t)row & 3u) == 0) && (cw & 1u) == 0) {
                const uint32_t *s32 = (const uint32_t *)row;
                unsigned pairs = cw >> 1;
                for (unsigned i = 0; i < pairs; i++) line_buf[i] = dim50_be32(s32[i]);
                memcpy(d, line_buf, copy_bytes);
            } else {
                memcpy(d, row, copy_bytes);
            }
        }
    } else if (g_scale_mode == 2) {
        /* 2X Integer Scale Cropped: center 120x120 -> 240x240 */
        for (int y = 0; y < 120; y++) {
            const uint32_t *s32 = (const uint32_t *)(src_bytes + (size_t)(y + 16) * pitch) + 10;
            uint32_t *lb = line_buf;

            if (g_lcd_filter == 2) {
                for (int i = 0; i < 60; i++) {
                    uint32_t ab = s32[i];
                    uint32_t p0 = ab & 0xFFFFu;
                    uint32_t p1 = ab >> 16;
                    uint32_t p0d = dim50_be16((uint16_t)p0);
                    uint32_t p1d = dim50_be16((uint16_t)p1);
                    lb[0] = p0 | (p0d << 16);
                    lb[1] = p1 | (p1d << 16);
                    lb += 2;
                }
                for (int k = 0; k < 120; k++) line_buf_dim[k] = dim50_be32(line_buf[k]);
                uint16_t *d = dst_fb + (y * 2) * 240;
                memcpy(d, line_buf, 480);
                memcpy(d + 240, line_buf_dim, 480);
            } else {
                for (int i = 0; i < 60; i++) {
                    uint32_t ab = s32[i];
                    uint32_t p0 = ab & 0xFFFFu;
                    uint32_t p1 = ab >> 16;
                    lb[0] = p0 | (p0 << 16);
                    lb[1] = p1 | (p1 << 16);
                    lb += 2;
                }
                uint16_t *d = dst_fb + (y * 2) * 240;
                memcpy(d, line_buf, 480);
                if (g_lcd_filter == 0) {
                    memcpy(d + 240, line_buf, 480);
                }
            }
        }
    } else {
        /* 1.5X Full Width: 160x152 -> 240x228 centered at sy=6 */
        const int sy = 6;
        bool aligned = (((uintptr_t)src_bytes & 3u) == 0 && (pitch & 3u) == 0);

        for (int y = 0; y < 152; y++) {
            const uint8_t *row = src_bytes + (size_t)y * pitch;

            if (aligned) {
                const uint32_t *s32 = (const uint32_t *)row;
                uint32_t *lb = line_buf;
                if (g_lcd_filter == 2) {
                    for (int i = 0; i < 80; i += 2) {
                        uint32_t ab = s32[i];
                        uint32_t cd = s32[i + 1];
                        uint32_t p0 = ab & 0xFFFFu;
                        uint32_t p1 = ab >> 16;
                        uint32_t p2 = cd & 0xFFFFu;
                        uint32_t p3 = cd >> 16;
                        uint32_t p0d = dim50_be16((uint16_t)p0);
                        uint32_t p2d = dim50_be16((uint16_t)p2);
                        lb[0] = p0 | (p0d << 16);
                        lb[1] = p1 | (p2 << 16);
                        lb[2] = p2d | (p3 << 16);
                        lb += 3;
                    }
                } else {
                    for (int i = 0; i < 80; i += 2) {
                        uint32_t ab = s32[i];
                        uint32_t cd = s32[i + 1];
                        uint32_t p0 = ab & 0xFFFFu;
                        uint32_t p1 = ab >> 16;
                        uint32_t p2 = cd & 0xFFFFu;
                        uint32_t p3 = cd >> 16;
                        lb[0] = p0 | (p0 << 16);
                        lb[1] = p1 | (p2 << 16);
                        lb[2] = p2 | (p3 << 16);
                        lb += 3;
                    }
                }
            } else {
                const uint16_t *s = (const uint16_t *)row;
                uint16_t *lb16 = (uint16_t *)line_buf;
                int dx = 0;
                for (int x = 0; x < 160; x += 2) {
                    uint16_t p0 = s[x];
                    uint16_t p1 = s[x + 1];
                    lb16[dx] = p0;
                    lb16[dx + 1] = (g_lcd_filter == 2) ? dim50_be16(p0) : p0;
                    lb16[dx + 2] = p1;
                    dx += 3;
                }
            }

            int y1 = sy + ((y * 3) >> 1);
            memcpy(dst_fb + y1 * 240, line_buf, 480);

            if (y & 1) {
                int y2 = y1 + 1;
                if (y2 < 240) {
                    if (g_lcd_filter == 0) {
                        memcpy(dst_fb + y2 * 240, line_buf, 480);
                    } else if (g_lcd_filter == 2) {
                        for (int k = 0; k < 120; k++) line_buf_dim[k] = dim50_be32(line_buf[k]);
                        memcpy(dst_fb + y2 * 240, line_buf_dim, 480);
                    }
                }
            }
        }
    }

    uint64_t t1 = vmupro_get_time_us();

    if (g_show_fps) {
        vmupro_set_font(VMUPRO_FONT_SMALL);
        vmupro_draw_text(g_fps_str, 4, 2, VMUPRO_COLOR_VMUGREEN, VMUPRO_COLOR_BLACK);
    }

    uint64_t t_push0 = vmupro_get_time_us();
    vmupro_push_double_buffer_frame();
    uint64_t t2 = vmupro_get_time_us();

    g_scale_us_accum += (t1 - t0);
    g_push_us_accum += (t2 - t_push0);
    g_vid_frames++;
}

static void audio_sample_cb(int16_t left, int16_t right) {
    (void)right;
    int step = g_volume / 10;
    if (step <= 0) return;
    if (step > 10) step = 10;
    int16_t s = (int16_t)(((int32_t)left * k_vol_q8[step]) >> 8);
    vmupro_audio_add_stream_samples(&s, 1, VMUPRO_AUDIO_MONO, false);
}

static size_t audio_batch_cb(const int16_t *data, size_t frames) {
    int step = g_volume / 10;
    if (step <= 0 || !data || frames == 0) return frames;
    if (step > 10) step = 10;

    static int16_t mono_buf[1024];
    int32_t gain = k_vol_q8[step];

    /* Dynamic audio rate cushion: keep ring buffer near ~35% so Auto/30fps never underruns */
    if (g_smooth_audio && frames > 16 && frames <= 900) {
        size_t out_frames = frames;
        if (g_audio_fill_pct < 35) {
            size_t add = (size_t)((35 - g_audio_fill_pct) * 2);
            if (add > 80) add = 80;
            out_frames = frames + add;
        } else if (g_audio_fill_pct > 70) {
            size_t sub = (size_t)((g_audio_fill_pct - 70) / 2);
            if (sub > 24) sub = 24;
            if (frames > sub + 16) out_frames = frames - sub;
        }

        if (out_frames != frames && out_frames <= 1024) {
            uint32_t pos_step = (uint32_t)(((uint32_t)(frames - 1) << 16) / (uint32_t)(out_frames - 1));
            uint32_t pos = 0;
            for (size_t j = 0; j < out_frames; j++) {
                uint32_t idx = pos >> 16;
                uint32_t frac = (pos & 0xFFFFu) >> 8;
                int32_t s0 = data[idx * 2];
                int32_t s1 = (idx + 1 < frames) ? data[(idx + 1) * 2] : s0;
                int32_t samp = s0 + (((s1 - s0) * (int32_t)frac) >> 8);
                mono_buf[j] = (int16_t)((samp * gain) >> 8);
                pos += pos_step;
            }
            vmupro_audio_add_stream_samples(mono_buf, (int)out_frames, VMUPRO_AUDIO_MONO, false);
            return frames;
        }
    }

    size_t remaining = frames;
    const int16_t *src = data;
    while (remaining > 0) {
        size_t chunk = (remaining > 1024) ? 1024 : remaining;
        for (size_t i = 0; i < chunk; i++) {
            mono_buf[i] = (int16_t)(((int32_t)src[i * 2] * gain) >> 8);
        }
        vmupro_audio_add_stream_samples(mono_buf, (int)chunk, VMUPRO_AUDIO_MONO, false);
        src += chunk * 2;
        remaining -= chunk;
    }
    return frames;
}

static void input_poll_cb(void) {
    vmupro_btn_read();
    uint16_t bits = 0;
    if (vmupro_btn_held(DPad_Up))    bits |= (1 << RETRO_DEVICE_ID_JOYPAD_UP);
    if (vmupro_btn_held(DPad_Down))  bits |= (1 << RETRO_DEVICE_ID_JOYPAD_DOWN);
    if (vmupro_btn_held(DPad_Left))  bits |= (1 << RETRO_DEVICE_ID_JOYPAD_LEFT);
    if (vmupro_btn_held(DPad_Right)) bits |= (1 << RETRO_DEVICE_ID_JOYPAD_RIGHT);
    if (vmupro_btn_held(Btn_A))      bits |= (1 << RETRO_DEVICE_ID_JOYPAD_A);
    if (vmupro_btn_held(Btn_B))      bits |= (1 << RETRO_DEVICE_ID_JOYPAD_B);
    if (vmupro_btn_held(Btn_Mode))   bits |= (1 << RETRO_DEVICE_ID_JOYPAD_START);
    g_input_bits = bits;
}

static int16_t input_state_cb(unsigned port, unsigned device, unsigned index, unsigned id) {
    (void)index;
    if (port != 0 || device != RETRO_DEVICE_JOYPAD) return 0;
    if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return (int16_t)g_input_bits;
    return (g_input_bits & (1 << id)) ? 1 : 0;
}

static void show_step(const char *msg, vmupro_color_t col) {
    vmupro_display_clear(VMUPRO_COLOR_BLACK);
    vmupro_set_font(VMUPRO_FONT_SMALL);
    vmupro_draw_text(msg, 10, 110, col, VMUPRO_COLOR_BLACK);
    vmupro_push_double_buffer_frame();
}

void vmu_dbg_step(const char *msg) {
    show_step(msg, VMUPRO_COLOR_WHITE);
    vmupro_sleep_ms(50);
}

/* =========================================================================
 * NGPC "POCKET MENU" UI & 5x7 Pixel Font
 * ========================================================================= */

typedef struct { char ch; uint8_t col[5]; } glyph5x7_t;
static const glyph5x7_t k_font5x7[] = {
    {' ', {0x00,0x00,0x00,0x00,0x00}},
    {'0', {0x3E,0x51,0x49,0x45,0x3E}}, {'1', {0x00,0x42,0x7F,0x40,0x00}},
    {'2', {0x42,0x61,0x51,0x49,0x46}}, {'3', {0x21,0x41,0x45,0x4B,0x31}},
    {'4', {0x18,0x14,0x12,0x7F,0x10}}, {'5', {0x27,0x45,0x45,0x45,0x39}},
    {'6', {0x3C,0x4A,0x49,0x49,0x30}}, {'7', {0x01,0x71,0x09,0x05,0x03}},
    {'8', {0x36,0x49,0x49,0x49,0x36}}, {'9', {0x06,0x49,0x49,0x29,0x1E}},
    {':', {0x00,0x36,0x36,0x00,0x00}}, {'.', {0x00,0x60,0x60,0x00,0x00}},
    {'%', {0x23,0x13,0x08,0x64,0x62}}, {'/', {0x20,0x10,0x08,0x04,0x02}},
    {'-', {0x08,0x08,0x08,0x08,0x08}}, {'+', {0x08,0x08,0x3E,0x08,0x08}},
    {'!', {0x00,0x00,0x5F,0x00,0x00}}, {'&', {0x36,0x49,0x55,0x22,0x50}},
    {'(', {0x00,0x1C,0x22,0x41,0x00}}, {')', {0x00,0x41,0x22,0x1C,0x00}},
    {'A', {0x7E,0x11,0x11,0x11,0x7E}}, {'B', {0x7F,0x49,0x49,0x49,0x36}},
    {'C', {0x3E,0x41,0x41,0x41,0x22}}, {'D', {0x7F,0x41,0x41,0x22,0x1C}},
    {'E', {0x7F,0x49,0x49,0x49,0x41}}, {'F', {0x7F,0x09,0x09,0x09,0x01}},
    {'G', {0x3E,0x41,0x49,0x49,0x7A}}, {'H', {0x7F,0x08,0x08,0x08,0x7F}},
    {'I', {0x00,0x41,0x7F,0x41,0x00}}, {'J', {0x20,0x40,0x41,0x3F,0x01}},
    {'K', {0x7F,0x08,0x14,0x22,0x41}}, {'L', {0x7F,0x40,0x40,0x40,0x40}},
    {'M', {0x7F,0x02,0x0C,0x02,0x7F}}, {'N', {0x7F,0x04,0x08,0x10,0x7F}},
    {'O', {0x3E,0x41,0x41,0x41,0x3E}}, {'P', {0x7F,0x09,0x09,0x09,0x06}},
    {'Q', {0x3E,0x41,0x51,0x21,0x5E}}, {'R', {0x7F,0x09,0x19,0x29,0x46}},
    {'S', {0x46,0x49,0x49,0x49,0x31}}, {'T', {0x01,0x01,0x7F,0x01,0x01}},
    {'U', {0x3F,0x40,0x40,0x40,0x3F}}, {'V', {0x1F,0x20,0x40,0x20,0x1F}},
    {'W', {0x3F,0x40,0x38,0x40,0x3F}}, {'X', {0x63,0x14,0x08,0x14,0x63}},
    {'Y', {0x07,0x08,0x70,0x08,0x07}}, {'Z', {0x61,0x51,0x49,0x45,0x43}},
};

static const uint8_t *find_glyph(char c) {
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    for (size_t i = 0; i < sizeof(k_font5x7) / sizeof(k_font5x7[0]); i++) {
        if (k_font5x7[i].ch == c) return k_font5x7[i].col;
    }
    return k_font5x7[0].col;
}

static void fb_put_px(uint16_t *fb, int x, int y, uint16_t col) {
    if ((unsigned)x < 240u && (unsigned)y < 240u) fb[y * 240 + x] = col;
}

static void fb_fill_rect(uint16_t *fb, int x, int y, int w, int h, uint16_t col) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > 240) w = 240 - x;
    if (y + h > 240) h = 240 - y;
    for (int yy = y; yy < y + h; yy++) {
        uint16_t *row = fb + yy * 240 + x;
        for (int xx = 0; xx < w; xx++) row[xx] = col;
    }
}

static void fb_draw_text5x7(uint16_t *fb, int x, int y, const char *str, uint16_t col, int scale) {
    int cx = x;
    while (*str) {
        const uint8_t *g = find_glyph(*str++);
        for (int c = 0; c < 5; c++) {
            uint8_t bits = g[c];
            for (int r = 0; r < 7; r++) {
                if (bits & (1u << r)) {
                    if (scale == 1) {
                        fb_put_px(fb, cx + c, y + r, col);
                    } else {
                        fb_fill_rect(fb, cx + c * scale, y + r * scale, scale, scale, col);
                    }
                }
            }
        }
        cx += 6 * scale;
    }
}

static void fb_draw_text5x7_centered(uint16_t *fb, int box_x, int box_w, int y,
                                     const char *str, uint16_t col, int scale) {
    int len = (int)strlen(str);
    if (len <= 0) return;
    int text_w = len * (6 * scale) - scale;
    int x = box_x + (box_w - text_w) / 2;
    fb_draw_text5x7(fb, x, y, str, col, scale);
}

static void fb_draw_pocket_card(uint16_t *fb, int x, int y, int w, int h,
                                uint16_t fill, uint16_t border, uint16_t screw_col) {
    fb_fill_rect(fb, x + 2, y + 1, w - 4, h - 2, fill);
    fb_fill_rect(fb, x + 1, y + 2, w - 2, h - 4, fill);

    fb_fill_rect(fb, x + 2, y, w - 4, 2, border);
    fb_fill_rect(fb, x + 2, y + h - 2, w - 4, 2, border);
    fb_fill_rect(fb, x, y + 2, 2, h - 4, border);
    fb_fill_rect(fb, x + w - 2, y + 2, 2, h - 4, border);

    fb_put_px(fb, x + 1, y + 1, border);
    fb_put_px(fb, x + w - 2, y + 1, border);
    fb_put_px(fb, x + 1, y + h - 2, border);
    fb_put_px(fb, x + w - 2, y + h - 2, border);

    fb_fill_rect(fb, x + 5, y + 4, 3, 3, border);
    fb_put_px(fb, x + 6, y + 5, screw_col);
    fb_fill_rect(fb, x + w - 8, y + 4, 3, 3, border);
    fb_put_px(fb, x + w - 7, y + 5, screw_col);
}

static void fb_draw_pointer_tri(uint16_t *fb, int x, int y, uint16_t fill, uint16_t outline) {
    for (int row = 0; row < 11; row++) {
        int half = (row <= 5) ? row : (10 - row);
        for (int dx = 0; dx <= half + 1; dx++) {
            uint16_t c = (dx == 0 || dx == half + 1) ? outline : fill;
            fb_put_px(fb, x + dx, y + row, c);
        }
    }
}

static void fb_draw_seg_bar(uint16_t *fb, int cx, int cy, int val_0_to_100,
                            uint16_t fill_col, uint16_t empty_col) {
    int filled_segs = (val_0_to_100 + 5) / 10;
    if (filled_segs > 10) filled_segs = 10;
    int seg_x0 = cx + 16;
    for (int s = 0; s < 10; s++) {
        uint16_t sc = (s < filled_segs) ? fill_col : empty_col;
        fb_fill_rect(fb, seg_x0 + s * 7, cy, 5, 7, sc);
    }
}

static void draw_pocket_background(uint16_t *fb, int scroll_x, int scroll_y) {
    for (int y = 0; y < 240; y++) {
        unsigned ty = (unsigned)(y + scroll_y) & 63u;
        const uint16_t *trow = &k_menu_tile[ty * 64u];
        uint16_t *row = fb + y * 240;
        for (int x = 0; x < 240; x++) {
            unsigned tx = (unsigned)(x + scroll_x) & 63u;
            row[x] = trow[tx];
        }
    }
}

static void run_sleep_standby(void) {
    uint8_t prev_bright = vmupro_get_global_brightness();
    vmupro_audio_clear_ring_buffer();
    vmupro_set_global_brightness(0);

    for (int i = 0; i < 4; i++) {
        uint16_t *fb = (uint16_t *)vmupro_get_back_buffer();
        if (fb) memset(fb, 0, 240 * 240 * 2);
        vmupro_push_double_buffer_frame();
        vmupro_sleep_ms(35);
    }

    while (vmupro_btn_held(Btn_Power)) {
        vmupro_btn_read();
        vmupro_sleep_ms(30);
    }

    while (1) {
        vmupro_btn_read();
        if (vmupro_btn_pressed(Btn_Power)) {
            break;
        }
        vmupro_sleep_ms(100);
    }

    vmupro_set_global_brightness(prev_bright);
    while (vmupro_btn_held(Btn_Power)) {
        vmupro_btn_read();
        vmupro_sleep_ms(20);
    }
    g_clear_frames = 4;
}

static void run_pause_menu(void) {
    int page = 0; /* 0 = POCKET MENU (8 cards), 1 = SETTINGS (10 cards) */
    int sel = 0;
    bool in_menu = true;
    char status_msg[28] = "";
    uint64_t status_until_us = 0;

    const char *scale_names[3]  = { "1.5X FULL", "1:1 NATIV", "2X CROP" };
    const char *filter_names[3] = { "OFF", "SCANLINE", "LCD GRID" };
    const char *skip_names[4]   = { "AUTO", "30FPS", "20FPS", "OFF" };

    const uint16_t col_navy     = rgb_to_be565(24, 36, 136);
    const uint16_t col_white    = rgb_to_be565(250, 250, 252);
    const uint16_t col_yellow   = rgb_to_be565(248, 228, 48);
    const uint16_t col_pink     = rgb_to_be565(248, 168, 176);
    const uint16_t col_red      = rgb_to_be565(192, 40, 40);
    const uint16_t col_blue     = rgb_to_be565(32, 112, 248);
    const uint16_t col_black    = rgb_to_be565(0, 0, 0);
    const uint16_t col_seg_dim  = rgb_to_be565(196, 206, 224);
    const uint16_t col_seg_dimp = rgb_to_be565(224, 132, 140);

    vmupro_audio_clear_ring_buffer();

    while (in_menu) {
        uint64_t now_us = vmupro_get_time_us();
        if (status_until_us > 0 && now_us > status_until_us) {
            status_msg[0] = '\0';
            status_until_us = 0;
        }

        int num_items = (page == 0) ? 8 : 10;
        int card_h    = (page == 0) ? 32 : 28;
        int row_pitch = (page == 0) ? 36 : 32;
        int grid_y0   = (page == 0) ? 36 : 33;

        uint32_t scroll_step = (uint32_t)(now_us / MENU_SCROLL_US_PER_PX);
        int scroll_x = (int)scroll_step * MENU_SCROLL_DIR_X;
        int scroll_y = (int)scroll_step * MENU_SCROLL_DIR_Y;

        uint16_t *fb = (uint16_t *)vmupro_get_back_buffer();
        if (fb) {
            draw_pocket_background(fb, scroll_x, scroll_y);

            /* Top yellow banner centered */
            fb_draw_pocket_card(fb, 16, 6, 208, 24, col_yellow, col_navy, col_white);
            fb_draw_text5x7_centered(fb, 16, 208, 11,
                                     (page == 0) ? "POCKET MENU" : "SETTINGS",
                                     col_navy, 2);

            /* Card Grid */
            for (int i = 0; i < num_items; i++) {
                int col_idx = i & 1;
                int row_idx = i >> 1;
                int cx = (col_idx == 0) ? 14 : 128;
                int cy = grid_y0 + row_idx * row_pitch;
                bool active = (i == sel);

                uint16_t card_fill   = active ? col_pink : col_white;
                uint16_t card_border = active ? col_red  : col_navy;
                uint16_t text_col    = active ? col_red  : col_navy;

                fb_draw_pocket_card(fb, cx, cy, 100, card_h, card_fill, card_border, col_yellow);
                if (active) {
                    fb_draw_pointer_tri(fb, cx - 10, cy + (card_h - 11) / 2, col_blue, col_black);
                }

                if (page == 0) {
                    char l1[16] = {0};
                    char l2[16] = {0};
                    switch (i) {
                        case 0: vmupro_snprintf(l1, sizeof(l1), "RESUME"); break;
                        case 1: vmupro_snprintf(l1, sizeof(l1), "SAVE STATE"); break;
                        case 2: vmupro_snprintf(l1, sizeof(l1), "LOAD STATE"); break;
                        case 3: vmupro_snprintf(l1, sizeof(l1), "RESET GAME"); break;
                        case 4: vmupro_snprintf(l1, sizeof(l1), "SETTINGS"); break;
                        case 5:
                            vmupro_snprintf(l1, sizeof(l1), "SAVE &");
                            vmupro_snprintf(l2, sizeof(l2), "EXIT");
                            break;
                        case 6: vmupro_snprintf(l1, sizeof(l1), "LOAD ROM"); break;
                        case 7: vmupro_snprintf(l1, sizeof(l1), "EXIT OS"); break;
                    }
                    if (l2[0]) {
                        fb_draw_text5x7_centered(fb, cx, 100, cy + 7,  l1, text_col, 1);
                        fb_draw_text5x7_centered(fb, cx, 100, cy + 18, l2, text_col, 1);
                    } else {
                        fb_draw_text5x7_centered(fb, cx, 100, cy + 12, l1, text_col, 1);
                    }
                } else {
                    if (i == 4) {
                        /* VOLUME: 10-segment indicator moving UP (0..100) */
                        fb_draw_text5x7_centered(fb, cx, 100, cy + 5, "VOLUME", text_col, 1);
                        fb_draw_seg_bar(fb, cx, cy + 15, g_volume, text_col,
                                        active ? col_seg_dimp : col_seg_dim);
                    } else if (i == 5) {
                        /* BRIGHTNESS: 10-segment indicator moving UP (10..100) */
                        fb_draw_text5x7_centered(fb, cx, 100, cy + 5, "BRIGHTNESS", text_col, 1);
                        fb_draw_seg_bar(fb, cx, cy + 15, g_brightness, text_col,
                                        active ? col_seg_dimp : col_seg_dim);
                    } else {
                        char l1[16] = {0};
                        char l2[16] = {0};
                        switch (i) {
                            case 0:
                                vmupro_snprintf(l1, sizeof(l1), "SCALE");
                                vmupro_snprintf(l2, sizeof(l2), "%s", scale_names[g_scale_mode]);
                                break;
                            case 1:
                                vmupro_snprintf(l1, sizeof(l1), "FILTER");
                                vmupro_snprintf(l2, sizeof(l2), "%s", filter_names[g_lcd_filter]);
                                break;
                            case 2:
                                vmupro_snprintf(l1, sizeof(l1), "FRAMESKIP");
                                vmupro_snprintf(l2, sizeof(l2), "%s", skip_names[g_frameskip_mode]);
                                break;
                            case 3:
                                vmupro_snprintf(l1, sizeof(l1), "SMOOTH AUD");
                                vmupro_snprintf(l2, sizeof(l2), "%s", g_smooth_audio ? "ON" : "OFF");
                                break;
                            case 6:
                                vmupro_snprintf(l1, sizeof(l1), "NATIVE BG");
                                vmupro_snprintf(l2, sizeof(l2), "%s", g_native_bg ? "ON" : "OFF");
                                break;
                            case 7:
                                vmupro_snprintf(l1, sizeof(l1), "QUICK RES");
                                vmupro_snprintf(l2, sizeof(l2), "%s", g_quick_resume ? "ON" : "OFF");
                                break;
                            case 8:
                                vmupro_snprintf(l1, sizeof(l1), "SAVE CFG");
                                break;
                            case 9:
                                vmupro_snprintf(l1, sizeof(l1), "DEFAULTS");
                                break;
                        }
                        if (l2[0]) {
                            fb_draw_text5x7_centered(fb, cx, 100, cy + 5,  l1, text_col, 1);
                            fb_draw_text5x7_centered(fb, cx, 100, cy + 16, l2, text_col, 1);
                        } else {
                            fb_draw_text5x7_centered(fb, cx, 100, cy + 10, l1, text_col, 1);
                        }
                    }
                }
            }

            /* Bottom centered yellow SELECT / Status bar */
            fb_draw_pocket_card(fb, 14, 196, 212, 34, col_yellow, col_navy, col_white);
            if (status_msg[0]) {
                fb_draw_text5x7_centered(fb, 14, 212, 209, status_msg, col_red, 1);
            } else if (g_show_fps) {
                fb_draw_text5x7_centered(fb, 14, 212, 202, g_fps_str, col_red, 1);
                fb_draw_text5x7_centered(fb, 14, 212, 215, "A:OK  B:BACK  MODE:FPS", col_navy, 1);
            } else {
                fb_draw_text5x7_centered(fb, 14, 212, 202, "SELECT", col_red, 1);
                fb_draw_text5x7_centered(fb, 14, 212, 215, "A:OK  B:BACK  MODE:FPS", col_navy, 1);
            }
        }

        vmupro_push_double_buffer_frame();

        vmupro_btn_read();
        if (vmupro_btn_pressed(DPad_Left) || vmupro_btn_pressed(DPad_Right)) {
            sel ^= 1;
        } else if (vmupro_btn_pressed(DPad_Up)) {
            sel = (sel + num_items - 2) % num_items;
        } else if (vmupro_btn_pressed(DPad_Down)) {
            sel = (sel + 2) % num_items;
        } else if (vmupro_btn_pressed(Btn_Mode)) {
            g_show_fps = !g_show_fps;
            vmupro_snprintf(status_msg, sizeof(status_msg), "FPS HUD %s", g_show_fps ? "ON" : "OFF");
            status_until_us = now_us + 1000000ULL;
        } else if (vmupro_btn_pressed(Btn_Bottom)) {
            in_menu = false;
        } else if (vmupro_btn_pressed(Btn_B)) {
            if (page == 1) {
                page = 0;
                sel = 4;
            } else {
                in_menu = false;
            }
        } else if (vmupro_btn_pressed(Btn_A)) {
            if (page == 0) {
                switch (sel) {
                    case 0: /* RESUME */
                        in_menu = false;
                        break;
                    case 1: /* SAVE STATE */
                        if (save_state_for_rom(g_cur_rom_path)) {
                            vmupro_snprintf(status_msg, sizeof(status_msg), "STATE SAVED!");
                        } else {
                            vmupro_snprintf(status_msg, sizeof(status_msg), "SAVE FAILED");
                        }
                        status_until_us = now_us + 1500000ULL;
                        break;
                    case 2: /* LOAD STATE */
                        if (load_state_for_rom(g_cur_rom_path)) {
                            in_menu = false;
                        } else {
                            vmupro_snprintf(status_msg, sizeof(status_msg), "NO STATE FOUND");
                            status_until_us = now_us + 1500000ULL;
                        }
                        break;
                    case 3: /* RESET GAME */
                        retro_reset();
                        in_menu = false;
                        break;
                    case 4: /* SETTINGS */
                        page = 1;
                        sel = 0;
                        break;
                    case 5: /* SAVE & EXIT */
                        if (save_state_for_rom(g_cur_rom_path)) {
                            vmupro_display_clear(VMUPRO_COLOR_BLACK);
                            vmupro_set_font(VMUPRO_FONT_SMALL);
                            vmupro_draw_text("State saved! Exiting...", 16, 110,
                                             VMUPRO_COLOR_VMUGREEN, VMUPRO_COLOR_BLACK);
                            vmupro_push_double_buffer_frame();
                            vmupro_sleep_ms(500);
                        }
                        g_reload_rom = false;
                        g_running = false;
                        in_menu = false;
                        break;
                    case 6: /* LOAD ROM */
                        g_reload_rom = true;
                        g_running = false;
                        in_menu = false;
                        break;
                    case 7: /* EXIT OS */
                        g_reload_rom = false;
                        g_running = false;
                        in_menu = false;
                        break;
                }
            } else {
                switch (sel) {
                    case 0: /* SCALE */
                        g_scale_mode = (g_scale_mode + 1) % 3;
                        break;
                    case 1: /* FILTER */
                        g_lcd_filter = (g_lcd_filter + 1) % 3;
                        break;
                    case 2: /* FRAMESKIP */
                        g_frameskip_mode = (g_frameskip_mode + 1) % 4;
                        g_vars_dirty = true;
                        break;
                    case 3: /* SMOOTH AUD */
                        g_smooth_audio = !g_smooth_audio;
                        break;
                    case 4: /* VOLUME (moves UP: 0..100 in steps of 10) */
                        g_volume = (uint8_t)((g_volume + 10) % 110);
                        if (g_volume == 0) vmupro_audio_clear_ring_buffer();
                        break;
                    case 5: /* BRIGHTNESS (moves UP: 10..100 in steps of 10) */
                        g_brightness = (g_brightness >= 100) ? 10 : (uint8_t)(g_brightness + 10);
                        vmupro_set_global_brightness(g_brightness);
                        vmupro_snprintf(status_msg, sizeof(status_msg), "BRI %u (OS:%u)",
                                        (unsigned)g_brightness,
                                        (unsigned)vmupro_get_global_brightness());
                        status_until_us = now_us + 2000000ULL;
                        break;
                    case 6: /* NATIVE BG */
                        g_native_bg = !g_native_bg;
                        break;
                    case 7: /* QUICK RES */
                        g_quick_resume = !g_quick_resume;
                        save_settings();
                        break;
                    case 8: /* SAVE CFG */
                        if (save_settings()) vmupro_snprintf(status_msg, sizeof(status_msg), "CFG SAVED!");
                        else vmupro_snprintf(status_msg, sizeof(status_msg), "CFG ERROR");
                        status_until_us = now_us + 1500000ULL;
                        break;
                    case 9: /* DEFAULTS */
                        restore_default_settings();
                        vmupro_snprintf(status_msg, sizeof(status_msg), "DEFAULTS SET");
                        status_until_us = now_us + 1500000ULL;
                        break;
                }
            }
        }
        vmupro_sleep_ms(16);
    }

    g_clear_frames = 4;
    g_input_bits = 0;
}

static void free_race_buffers(void) {
    if (mainrom)      { race_free(mainrom);      mainrom = NULL; }
    if (mainram)      { race_free(mainram);      mainram = NULL; }
    if (cpurom)       { race_free(cpurom);       cpurom = NULL; }
    if (totalpalette) { race_free(totalpalette); totalpalette = NULL; }
    dacBufferL = NULL;
    g_mainrom_capacity = 0;
}

void app_main(void) {
    if (!vmupro_folder_exists(ROM_DIR))    vmupro_create_folder(ROM_DIR);
    if (!vmupro_folder_exists(SAVES_ROOT)) vmupro_create_folder(SAVES_ROOT);
    if (!vmupro_folder_exists(STATE_DIR))  vmupro_create_folder(STATE_DIR);
    load_settings();

    /* Auto-load last played ROM & state at startup if Quick Resume is ON (hold B to bypass) */
    vmupro_btn_read();
    if (g_quick_resume && !vmupro_btn_held(Btn_B)) {
        char last_rom[256] = {0};
        if (read_last_state_rom(last_rom, sizeof(last_rom)) &&
            vmupro_get_file_size(last_rom) != (size_t)-1 &&
            state_exists_for_rom(last_rom)) {
            strncpy(g_quick_resume_rom, last_rom, sizeof(g_quick_resume_rom) - 1);
            g_quick_resume_rom[sizeof(g_quick_resume_rom) - 1] = '\0';
            g_quick_resume_pending = true;
        }
    }

    while (1) {
        g_running = true;
        g_reload_rom = false;
        g_clear_frames = 4;
        g_input_bits = 0;
        g_scale_us_accum = 0;
        g_push_us_accum = 0;
        g_vid_frames = 0;
        vmupro_snprintf(g_fps_str, sizeof(g_fps_str), "FPS:--.-");

        char rom_path[256] = {0};
        bool auto_load_state = false;

        if (g_quick_resume_pending && g_quick_resume_rom[0]) {
            strncpy(rom_path, g_quick_resume_rom, sizeof(rom_path) - 1);
            rom_path[sizeof(rom_path) - 1] = '\0';
            g_quick_resume_pending = false;
            g_quick_resume_rom[0] = '\0';
            auto_load_state = true;
        } else {
            vmupro_emubrowser_settings_t settings = vmupro_emubrowser_defaults();
            settings.title = "Select NGPC ROM";
            settings.rootPath = ROM_DIR;
            settings.filterExtension = ".ngc,.ngp,.ngpc,.npc";
            settings.showFiles = true;
            settings.showFolders = true;
            vmupro_emubrowser_init(settings);

            vmupro_emubrowser_error_t b_err = vmupro_emubrowser_render_contents(rom_path);
            if (b_err != VMUPRO_EMUBROWSER_OK || !rom_path[0]) break;
        }

        strncpy(g_cur_rom_path, rom_path, sizeof(g_cur_rom_path) - 1);
        g_cur_rom_path[sizeof(g_cur_rom_path) - 1] = '\0';

        vmupro_start_double_buffer_renderer();

        size_t file_sz = vmupro_get_file_size(rom_path);
        if (file_sz == (size_t)-1 || file_sz == 0 || file_sz > (4 * 1024 * 1024 + 512)) {
            show_step("ROM size invalid (>4MB)!", VMUPRO_COLOR_RED);
            vmupro_sleep_ms(1500);
            vmupro_stop_double_buffer_renderer();
            continue;
        }

        show_step("Loading ROM...", VMUPRO_COLOR_WHITE);

        g_mainrom_capacity = (file_sz > (2 * 1024 * 1024)) ? (4 * 1024 * 1024) : (2 * 1024 * 1024);
        mainram      = (unsigned char *)race_calloc(1, (64 + 32 + 128) * 1024);
        cpurom       = (unsigned char *)race_calloc(1, 256 * 1024);
        dacBufferL   = s_dac_buf;
        memset(s_dac_buf, 0, sizeof(s_dac_buf));
        totalpalette = (int *)race_calloc(32 * 32 * 32, sizeof(int));
        mainrom      = (unsigned char *)race_malloc(g_mainrom_capacity);

        if (!mainram || !cpurom || !totalpalette || !mainrom) {
            show_step("OOM allocating buffers!", VMUPRO_COLOR_RED);
            vmupro_sleep_ms(1500);
            free_race_buffers();
            vmupro_stop_double_buffer_renderer();
            break;
        }
        mame4all_cz80_rom = mainram + 0x3000;
        mame4all_cz80_ram = mainram + 0x3000;
        memset(mainrom, 0xFF, g_mainrom_capacity);

        FILE *fp = fopen(rom_path, "rb");
        if (!fp || fread(mainrom, 1, file_sz, fp) != file_sz) {
            if (fp) fclose(fp);
            show_step("ROM read failed!", VMUPRO_COLOR_RED);
            vmupro_sleep_ms(1500);
            free_race_buffers();
            vmupro_stop_double_buffer_renderer();
            continue;
        }
        fclose(fp);

        /* Strip 512-byte copier header directly in-place if present */
        size_t actual_rom_sz = file_sz;
        if (file_sz > 530 && memcmp(mainrom + 0x209, " BY SNK CORPORATION", 19) == 0) {
            memmove(mainrom, mainrom + 512, file_sz - 512);
            actual_rom_sz = file_sz - 512;
            memset(mainrom + actual_rom_sz, 0xFF, g_mainrom_capacity - actual_rom_sz);
        }

        memset(&g_game_ext, 0, sizeof(g_game_ext));
        g_game_ext.full_path = rom_path;
        g_game_ext.data = mainrom;
        g_game_ext.size = actual_rom_sz;
        g_game_ext.file_in_archive = false;

        retro_set_environment(env_cb);
        retro_set_video_refresh(video_cb);
        retro_set_audio_sample(audio_sample_cb);
        retro_set_audio_sample_batch(audio_batch_cb);
        retro_set_input_poll(input_poll_cb);
        retro_set_input_state(input_state_cb);
        retro_init();

        struct retro_game_info game = { .path = rom_path, .data = mainrom, .size = actual_rom_sz, .meta = NULL };
        bool ok = retro_load_game(&game);

        if (!ok) {
            show_step("Load failed: bad ROM header", VMUPRO_COLOR_RED);
            vmupro_sleep_ms(2000);
            retro_deinit();
            free_race_buffers();
            vmupro_stop_double_buffer_renderer();
            continue;
        }

        if (auto_load_state) {
            load_state_for_rom(rom_path);
        }

        vmupro_audio_start_listen_mode();
        g_clear_frames = 4;

        const uint64_t FRAME_US = 16667;
        uint64_t next_frame_us = vmupro_get_time_us();
        uint64_t stat_start_us = next_frame_us;
        uint64_t emu_total_accum = 0;
        uint32_t frame_cnt = 0;
        int consec_skips = 0;
        bool heavy_skip = true;
        bool power_tracking = false;
        uint64_t power_press_us = 0;

        while (g_running) {
            g_frame_toggle++;

            {
                uint32_t filled = 0, total = 0;
                int pct = vmupro_get_ringbuffer_fill_state(&filled, &total);
                g_audio_fill_pct = (pct < 0) ? 0 : pct;
            }

            if (g_frameskip_mode == 1 && g_audio_status_cb.callback) {
                int pct = g_audio_fill_pct;
                if (pct < 20) heavy_skip = true;
                else if (pct > 45) heavy_skip = false;

                bool want_skip = false;
                if (pct < 75) {
                    int max_skips = (pct < 12) ? 3 : (heavy_skip ? 2 : 1);
                    want_skip = (consec_skips < max_skips);
                }

                if (want_skip) consec_skips++;
                else consec_skips = 0;

                g_audio_status_cb.callback(true, (unsigned)pct, want_skip);
            } else {
                consec_skips = 0;
            }

            uint64_t t_emu0 = vmupro_get_time_us();
            retro_run();
            emu_total_accum += (vmupro_get_time_us() - t_emu0);

            /* Hardware sleep button (Btn_Power):
               Hold 3s -> Sleep mode (screen off); Quick tap -> toggle 2X Crop / 1.5X */
            if (vmupro_btn_pressed(Btn_Power)) {
                power_tracking = true;
                power_press_us = vmupro_get_time_us();
            } else if (power_tracking && vmupro_btn_held(Btn_Power)) {
                if ((vmupro_get_time_us() - power_press_us) >= 3000000ULL) {
                    power_tracking = false;
                    run_sleep_standby();
                    next_frame_us = vmupro_get_time_us();
                    stat_start_us = next_frame_us;
                    frame_cnt = 0;
                    emu_total_accum = 0;
                    g_scale_us_accum = 0;
                    g_push_us_accum = 0;
                    g_vid_frames = 0;
                    continue;
                }
            } else if (power_tracking && vmupro_btn_released(Btn_Power)) {
                power_tracking = false;
                g_scale_mode = (g_scale_mode == 2) ? 0 : 2;
                g_clear_frames = 4;
            }

            if (vmupro_btn_pressed(Btn_Bottom)) {
                run_pause_menu();
                power_tracking = false;
                next_frame_us = vmupro_get_time_us();
                stat_start_us = next_frame_us;
                frame_cnt = 0;
                emu_total_accum = 0;
                g_scale_us_accum = 0;
                g_push_us_accum = 0;
                g_vid_frames = 0;
                continue;
            }

            frame_cnt++;
            if (frame_cnt >= 60) {
                uint64_t wall_us = vmupro_get_time_us() - stat_start_us;
                unsigned fps_x10 = (wall_us > 0) ? (unsigned)(600000000ULL / wall_us) : 0;
                uint64_t tot_vid = g_scale_us_accum + g_push_us_accum;
                unsigned avg_emu = (unsigned)((emu_total_accum > tot_vid ? (emu_total_accum - tot_vid) : 0) / 60);
                unsigned avg_s = (g_vid_frames > 0) ? (unsigned)(g_scale_us_accum / g_vid_frames) : 0;
                unsigned avg_p = (g_vid_frames > 0) ? (unsigned)(g_push_us_accum / g_vid_frames) : 0;

                vmupro_snprintf(g_fps_str, sizeof(g_fps_str),
                                 "FPS:%u.%u E:%ums S:%u.%u P:%u.%u",
                                 fps_x10 / 10, fps_x10 % 10,
                                 avg_emu / 1000,
                                 avg_s / 1000, (avg_s % 1000) / 100,
                                 avg_p / 1000, (avg_p % 1000) / 100);
                vmupro_log(VMUPRO_LOG_INFO, "NGPC", "%s", g_fps_str);

                frame_cnt = 0;
                emu_total_accum = 0;
                g_scale_us_accum = 0;
                g_push_us_accum = 0;
                g_vid_frames = 0;
                stat_start_us = vmupro_get_time_us();
            }

            next_frame_us += FRAME_US;
            uint64_t now = vmupro_get_time_us();
            if (now < next_frame_us) {
                uint64_t rem = next_frame_us - now;
                if (rem > 12000) {
                    vmupro_sleep_ms((uint32_t)((rem - 2000) / 1000));
                    now = vmupro_get_time_us();
                }
                if (now < next_frame_us) {
                    vmupro_delay_us(next_frame_us - now);
                }
            } else if (now - next_frame_us > 50000) {
                next_frame_us = now;
            }
        }

        vmupro_audio_exit_listen_mode();
        retro_unload_game();
        retro_deinit();
        free_race_buffers();
        vmupro_stop_double_buffer_renderer();

        if (!g_reload_rom) break;
    }
}
