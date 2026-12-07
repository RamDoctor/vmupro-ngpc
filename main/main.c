#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>
#include <sys/time.h>

#include "vmupro_sdk.h"
#include "libretro.h"
#include <streams/file_stream.h>

#define ROM_DIR "/sdcard/roms/ngpc"

extern unsigned char *mainram;
extern unsigned char *mainrom;
extern unsigned char *cpurom;
extern unsigned char *mame4all_cz80_rom;
extern unsigned char *mame4all_cz80_ram;
extern uint16_t *dacBufferL;
extern int *totalpalette;

size_t g_mainrom_capacity = 0;

static bool g_running = true;
static bool g_scale_1_5x = true;
static uint16_t g_input_bits = 0;
static struct retro_game_info_ext g_game_ext;
static char g_last_error[64] = "";

/* Prevent crash if RACE hits an error condition */
void handle_error(const char *msg) {
    if (msg) {
        vmupro_snprintf(g_last_error, sizeof(g_last_error), "%.60s", msg);
    }
}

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
    void *p = race_malloc(tot);
    if (p) memset(p, 0, tot);
    return p;
}

void race_free(void *ptr) {
    if (!ptr) return;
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
        case RETRO_ENVIRONMENT_GET_GAME_INFO_EXT:
            if (data) *(const struct retro_game_info_ext **)data = &g_game_ext;
            return true;
        case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:
        case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:
            if (data) *(const char **)data = ROM_DIR;
            return true;
        case RETRO_ENVIRONMENT_GET_VARIABLE: {
            struct retro_variable *var = (struct retro_variable *)data;
            if (var && var->key && strcmp(var->key, "race_language") == 0) {
                var->value = "english";
                return true;
            }
            return false;
        }
        default:
            return false;
    }
}

static inline uint16_t swap16(uint16_t v) {
    return (uint16_t)((v >> 8) | (v << 8));
}

static void video_cb(const void *data, unsigned width, unsigned height, size_t pitch) {
    if (!data) return;
    uint16_t *dst_fb = (uint16_t *)vmupro_get_back_buffer();
    if (!dst_fb) return;

    const uint8_t *src_bytes = (const uint8_t *)data;
    if (!g_scale_1_5x || width != 160 || height != 152) {
        int sx = (240 - (int)width) / 2;
        int sy = (240 - (int)height) / 2;
        if (sx < 0) sx = 0;
        if (sy < 0) sy = 0;
        unsigned cw = (width > 240) ? 240 : width;
        unsigned ch = (height > 240) ? 240 : height;
        for (unsigned y = 0; y < ch; y++) {
            const uint16_t *s = (const uint16_t *)(src_bytes + y * pitch);
            uint16_t *d = dst_fb + (sy + y) * 240 + sx;
            for (unsigned x = 0; x < cw; x++) d[x] = swap16(s[x]);
        }
    } else {
        int sy = 6;
        for (int y = 0; y < 152; y++) {
            const uint16_t *s = (const uint16_t *)(src_bytes + (size_t)y * pitch);
            int y1 = sy + (y * 3) / 2;
            int y2 = sy + (y * 3 + 1) / 2;
            uint16_t *d1 = dst_fb + y1 * 240;
            uint16_t *d2 = (y2 < 240 && y2 != y1) ? (dst_fb + y2 * 240) : NULL;
            int dx = 0;
            for (int x = 0; x < 160; x += 2) {
                uint16_t p0 = swap16(s[x]);
                uint16_t p1 = swap16(s[x + 1]);
                d1[dx] = p0; d1[dx + 1] = p0; d1[dx + 2] = p1;
                if (d2) { d2[dx] = p0; d2[dx + 1] = p0; d2[dx + 2] = p1; }
                dx += 3;
            }
        }
    }
    vmupro_push_double_buffer_frame();
}

static void audio_sample_cb(int16_t left, int16_t right) { (void)left; (void)right; }
static size_t audio_batch_cb(const int16_t *data, size_t frames) { (void)data; return frames; }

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
    vmupro_sleep_ms(200);
}

static void free_race_buffers(void) {
    if (mainrom)      { race_free(mainrom);      mainrom = NULL; }
    if (mainram)      { race_free(mainram);      mainram = NULL; }
    if (cpurom)       { race_free(cpurom);       cpurom = NULL; }
    if (dacBufferL)   { race_free(dacBufferL);   dacBufferL = NULL; }
    if (totalpalette) { race_free(totalpalette); totalpalette = NULL; }
    g_mainrom_capacity = 0;
}

void app_main(void) {
    if (!vmupro_folder_exists(ROM_DIR)) vmupro_create_folder(ROM_DIR);

    vmupro_emubrowser_settings_t settings = vmupro_emubrowser_defaults();
    settings.title = "Select NGPC ROM";
    settings.rootPath = ROM_DIR;
    settings.filterExtension = "*";
    settings.showFiles = true;
    settings.showFolders = true;
    vmupro_emubrowser_init(settings);

    char rom_path[256] = {0};
    vmupro_emubrowser_error_t b_err = vmupro_emubrowser_render_contents(rom_path);
    if (b_err != VMUPRO_EMUBROWSER_OK || !rom_path[0]) return;

    vmupro_start_double_buffer_renderer();

    size_t file_sz = vmupro_get_file_size(rom_path);
    if (file_sz == (size_t)-1 || file_sz == 0 || file_sz > (4 * 1024 * 1024 + 512)) {
        show_step("ROM size invalid (>4MB)!", VMUPRO_COLOR_RED);
        vmupro_sleep_ms(1500);
        vmupro_stop_double_buffer_renderer();
        return;
    }

    show_step("1/5 Alloc buffers...", VMUPRO_COLOR_WHITE);
    vmupro_sleep_ms(150);

    /* Allocate mainrom with enough capacity (at least 2MB, or 4MB if large) */
    g_mainrom_capacity = (file_sz > (2 * 1024 * 1024)) ? (4 * 1024 * 1024) : (2 * 1024 * 1024);
    mainram      = (unsigned char *)race_calloc(1, (64 + 32 + 128) * 1024);
    cpurom       = (unsigned char *)race_calloc(1, 256 * 1024);
    dacBufferL   = (uint16_t *)race_calloc(8192, sizeof(uint16_t));
    totalpalette = (int *)race_calloc(32 * 32 * 32, sizeof(int));
    mainrom      = (unsigned char *)race_malloc(g_mainrom_capacity);

    if (!mainram || !cpurom || !dacBufferL || !totalpalette || !mainrom) {
        show_step("OOM allocating buffers!", VMUPRO_COLOR_RED);
        vmupro_sleep_ms(1500);
        free_race_buffers();
        vmupro_stop_double_buffer_renderer();
        return;
    }
    mame4all_cz80_rom = mainram + 0x3000;
    mame4all_cz80_ram = mainram + 0x3000;
    memset(mainrom, 0xFF, g_mainrom_capacity);

    show_step("2/5 Reading ROM...", VMUPRO_COLOR_WHITE);
    vmupro_sleep_ms(150);

    FILE *fp = fopen(rom_path, "rb");
    if (!fp || fread(mainrom, 1, file_sz, fp) != file_sz) {
        if (fp) fclose(fp);
        show_step("ROM read failed!", VMUPRO_COLOR_RED);
        vmupro_sleep_ms(1500);
        free_race_buffers();
        vmupro_stop_double_buffer_renderer();
        return;
    }
    fclose(fp);

    /* Check for 512-byte copier header and strip it if present */
    size_t actual_rom_sz = file_sz;
    const unsigned char *rom_start = mainrom;
    if (file_sz > 530 && memcmp(mainrom + 0x209, " BY SNK CORPORATION", 19) == 0) {
        rom_start = mainrom + 512;
        actual_rom_sz = file_sz - 512;
    }

    show_step("3/5 retro_init...", VMUPRO_COLOR_WHITE);
    vmupro_sleep_ms(150);

    memset(&g_game_ext, 0, sizeof(g_game_ext));
    g_game_ext.full_path = rom_path;
    g_game_ext.data = rom_start;
    g_game_ext.size = actual_rom_sz;
    g_game_ext.file_in_archive = false;

    retro_set_environment(env_cb);
    retro_set_video_refresh(video_cb);
    retro_set_audio_sample(audio_sample_cb);
    retro_set_audio_sample_batch(audio_batch_cb);
    retro_set_input_poll(input_poll_cb);
    retro_set_input_state(input_state_cb);
    retro_init();

    show_step("4/5 retro_load_game...", VMUPRO_COLOR_WHITE);
    vmupro_sleep_ms(150);

    struct retro_game_info game = { .path = rom_path, .data = rom_start, .size = actual_rom_sz, .meta = NULL };
    bool ok = retro_load_game(&game);

    if (!ok) {
        char err_msg[64];
        vmupro_snprintf(err_msg, sizeof(err_msg), "Load failed: %.30s", g_last_error[0] ? g_last_error : "bad ROM header");
        show_step(err_msg, VMUPRO_COLOR_RED);
        vmupro_sleep_ms(2500);
        retro_deinit();
        free_race_buffers();
        vmupro_stop_double_buffer_renderer();
        return;
    }

    show_step("5/5 Starting frame 1...", VMUPRO_COLOR_VMUGREEN);
    vmupro_sleep_ms(150);
    vmupro_display_clear(VMUPRO_COLOR_BLACK);
    vmupro_push_double_buffer_frame();

    while (g_running) {
        retro_run();

        if (vmupro_btn_held(Btn_Bottom) && vmupro_btn_pressed(Btn_B)) {
            g_running = false;
        } else if (vmupro_btn_pressed(Btn_Bottom)) {
            g_scale_1_5x = !g_scale_1_5x;
            vmupro_display_clear(VMUPRO_COLOR_BLACK);
        }
        vmupro_sleep_ms(16);
    }

    retro_unload_game();
    retro_deinit();
    free_race_buffers();
    vmupro_stop_double_buffer_renderer();
}
/* END OF MAIN.C */
