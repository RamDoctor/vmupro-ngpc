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

/* Keep hot framebuffer and DAC ringbuffer in aligned static RAM */
static uint16_t s_screen_pixels[160 * 152] __attribute__((aligned(4)));
static uint16_t s_dac_buf[8192] __attribute__((aligned(4)));

static bool g_running = true;
static bool g_reload_rom = false;
static bool g_scale_1_5x = true;
static bool g_show_fps = false;
static bool g_audio_enabled = true;
static int  g_frameskip_mode = 1; /* 0=Off, 1=Auto, 2=30fps (1/2), 3=20fps (1/3) */
static bool g_vars_dirty = false;
static uint32_t g_frame_toggle = 0;

static int  g_clear_frames = 2;
static uint16_t g_input_bits = 0;
static struct retro_game_info_ext g_game_ext;
static struct retro_audio_buffer_status_callback g_audio_status_cb = { NULL };

static uint64_t g_scale_us_accum = 0;
static uint64_t g_push_us_accum = 0;
static uint32_t g_vid_frames = 0;
static char g_fps_str[56] = "FPS:--.-";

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

static void video_cb(const void *data, unsigned width, unsigned height, size_t pitch) {
    if (!data) return;
    uint64_t t0 = vmupro_get_time_us();

    if (g_clear_frames > 0) {
        vmupro_display_clear(VMUPRO_COLOR_BLACK);
        g_clear_frames--;
    }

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
        size_t copy_bytes = cw * sizeof(uint16_t);

        for (unsigned y = 0; y < ch; y++) {
            memcpy(dst_fb + (sy + y) * 240 + sx, src_bytes + y * pitch, copy_bytes);
        }
    } else {
        const int sy = 6;
        uint32_t line_buf[120];

        for (int y = 0; y < 152; y++) {
            const uint8_t *row = src_bytes + (size_t)y * pitch;

            if (((uintptr_t)row & 3u) == 0) {
                const uint32_t *s32 = (const uint32_t *)row;
                uint32_t *lb = line_buf;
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
            } else {
                const uint16_t *s = (const uint16_t *)row;
                uint16_t *lb16 = (uint16_t *)line_buf;
                int dx = 0;
                for (int x = 0; x < 160; x += 2) {
                    uint16_t p0 = s[x];
                    uint16_t p1 = s[x + 1];
                    lb16[dx] = p0; lb16[dx + 1] = p0; lb16[dx + 2] = p1;
                    dx += 3;
                }
            }

            int y1 = sy + ((y * 3) >> 1);
            memcpy(dst_fb + y1 * 240, line_buf, 240 * sizeof(uint16_t));

            if (y & 1) {
                int y2 = y1 + 1;
                if (y2 < 240) {
                    memcpy(dst_fb + y2 * 240, line_buf, 240 * sizeof(uint16_t));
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
    if (!g_audio_enabled) return;
    vmupro_audio_add_stream_samples(&left, 1, VMUPRO_AUDIO_MONO, true);
}

static size_t audio_batch_cb(const int16_t *data, size_t frames) {
    if (!g_audio_enabled || !data || frames == 0) return frames;
    static int16_t mono_buf[1024];
    size_t remaining = frames;
    const int16_t *src = data;

    while (remaining > 0) {
        size_t chunk = (remaining > 1024) ? 1024 : remaining;
        for (size_t i = 0; i < chunk; i++) {
            mono_buf[i] = src[i * 2];
        }
        vmupro_audio_add_stream_samples(mono_buf, (int)chunk, VMUPRO_AUDIO_MONO, true);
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

static void run_pause_menu(void) {
    const int NUM_ITEMS = 8;
    int sel = 0;
    bool in_menu = true;
    char line[48];
    const char *fs_names[4] = { "OFF", "Auto", "30fps", "20fps" };

    vmupro_audio_clear_ring_buffer();

    while (in_menu) {
        vmupro_display_clear(VMUPRO_COLOR_BLACK);
        vmupro_set_font(VMUPRO_FONT_SMALL);
        vmupro_draw_text("NGPC MENU", 12, 8, VMUPRO_COLOR_VMUGREEN, VMUPRO_COLOR_BLACK);
        vmupro_draw_text(g_fps_str, 12, 24, VMUPRO_COLOR_WHITE, VMUPRO_COLOR_BLACK);

        for (int i = 0; i < NUM_ITEMS; i++) {
            const char *pfx = (i == sel) ? "> " : "  ";
            vmupro_color_t col = (i == sel) ? VMUPRO_COLOR_VMUGREEN : VMUPRO_COLOR_WHITE;
            switch (i) {
                case 0:
                    vmupro_snprintf(line, sizeof(line), "%sResume Game", pfx);
                    break;
                case 1:
                    vmupro_snprintf(line, sizeof(line), "%sAudio: %s", pfx,
                                     g_audio_enabled ? "ON" : "OFF");
                    break;
                case 2:
                    vmupro_snprintf(line, sizeof(line), "%sFrameskip: %s", pfx,
                                     fs_names[g_frameskip_mode]);
                    break;
                case 3:
                    vmupro_snprintf(line, sizeof(line), "%sScale: %s", pfx,
                                     g_scale_1_5x ? "1.5x Full" : "1:1 Native");
                    break;
                case 4:
                    vmupro_snprintf(line, sizeof(line), "%sFPS HUD: %s", pfx,
                                     g_show_fps ? "ON" : "OFF");
                    break;
                case 5:
                    vmupro_snprintf(line, sizeof(line), "%sReset Game", pfx);
                    break;
                case 6:
                    vmupro_snprintf(line, sizeof(line), "%sLoad Different ROM", pfx);
                    break;
                case 7:
                    vmupro_snprintf(line, sizeof(line), "%sExit to VMUPro OS", pfx);
                    break;
            }
            vmupro_draw_text(line, 12, 48 + i * 20, col, VMUPRO_COLOR_BLACK);
        }

        vmupro_draw_text("A:Select  B:Resume", 12, 220, VMUPRO_COLOR_WHITE, VMUPRO_COLOR_BLACK);
        vmupro_push_double_buffer_frame();

        vmupro_btn_read();
        if (vmupro_btn_pressed(DPad_Up)) {
            sel = (sel + NUM_ITEMS - 1) % NUM_ITEMS;
        } else if (vmupro_btn_pressed(DPad_Down)) {
            sel = (sel + 1) % NUM_ITEMS;
        } else if (vmupro_btn_pressed(Btn_B) || vmupro_btn_pressed(Btn_Bottom)) {
            in_menu = false;
        } else if (vmupro_btn_pressed(Btn_A)) {
            switch (sel) {
                case 0:
                    in_menu = false;
                    break;
                case 1:
                    g_audio_enabled = !g_audio_enabled;
                    if (!g_audio_enabled) vmupro_audio_clear_ring_buffer();
                    break;
                case 2:
                    g_frameskip_mode = (g_frameskip_mode + 1) % 4;
                    g_vars_dirty = true;
                    break;
                case 3:
                    g_scale_1_5x = !g_scale_1_5x;
                    break;
                case 4:
                    g_show_fps = !g_show_fps;
                    break;
                case 5:
                    retro_reset();
                    in_menu = false;
                    break;
                case 6:
                    g_reload_rom = true;
                    g_running = false;
                    in_menu = false;
                    break;
                case 7:
                    g_reload_rom = false;
                    g_running = false;
                    in_menu = false;
                    break;
            }
        }
        vmupro_sleep_ms(16);
    }

    g_clear_frames = 2;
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
    if (!vmupro_folder_exists(ROM_DIR)) vmupro_create_folder(ROM_DIR);

    while (1) {
        g_running = true;
        g_reload_rom = false;
        g_clear_frames = 2;
        g_input_bits = 0;
        g_scale_us_accum = 0;
        g_push_us_accum = 0;
        g_vid_frames = 0;
        vmupro_snprintf(g_fps_str, sizeof(g_fps_str), "FPS:--.-");

        vmupro_emubrowser_settings_t settings = vmupro_emubrowser_defaults();
        settings.title = "Select NGPC ROM";
        settings.rootPath = ROM_DIR;
        settings.filterExtension = ".ngc,.ngp,.ngpc,.npc";
        settings.showFiles = true;
        settings.showFolders = true;
        vmupro_emubrowser_init(settings);

        char rom_path[256] = {0};
        vmupro_emubrowser_error_t b_err = vmupro_emubrowser_render_contents(rom_path);
        if (b_err != VMUPRO_EMUBROWSER_OK || !rom_path[0]) break;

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

        vmupro_audio_start_listen_mode();
        g_clear_frames = 2;

        const uint64_t FRAME_US = 16667;
        uint64_t next_frame_us = vmupro_get_time_us();
        uint64_t stat_start_us = next_frame_us;
        uint64_t emu_total_accum = 0;
        uint32_t frame_cnt = 0;
        int consec_skips = 0;
        bool heavy_skip = true;

        while (g_running) {
            g_frame_toggle++;

            if (g_frameskip_mode == 1 && g_audio_status_cb.callback) {
                uint32_t filled = 0, total = 0;
                int pct = vmupro_get_ringbuffer_fill_state(&filled, &total);
                if (pct < 0) pct = 0;

                if (pct < 20) heavy_skip = true;
                else if (pct > 45) heavy_skip = false;

                bool want_skip = false;
                if (pct < 75) {
                    int max_skips = heavy_skip ? 2 : 1;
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

            if (vmupro_btn_pressed(Btn_Bottom)) {
                run_pause_menu();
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
