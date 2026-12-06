#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#include "vmupro_sdk.h"

#define ROM_DIR "/sdcard/roms/ngpc"
#define NGPC_WIDTH  160
#define NGPC_HEIGHT 152

/* RACE external declarations */
extern uint16_t *ngpc_screen_buffer;
extern int emu_init(void);
extern int emu_load_rom(const char *path);
extern void emu_execute_frame(void);
extern void emu_set_input(uint8_t input_state);

static bool g_running = true;
static bool g_scale_1_5x = true;

/*
 * Blit RACE's 160x152 framebuffer to VMU Pro's 240x240 display:
 * Either centered (160x152) or scaled 1.5x to 240x228!
 */
static void render_screen(const uint16_t *src_buf, bool scale_1_5x) {
    uint16_t *dst_fb = (uint16_t *)vmupro_get_back_buffer();
    if (!dst_fb || !src_buf) return;

    if (!scale_1_5x) {
        /* Centered 160x152 */
        int start_x = (240 - NGPC_WIDTH) / 2;
        int start_y = (240 - NGPC_HEIGHT) / 2;
        for (int y = 0; y < NGPC_HEIGHT; y++) {
            const uint16_t *s = src_buf + (y * NGPC_WIDTH);
            uint16_t *d = dst_fb + ((start_y + y) * 240) + start_x;
            memcpy(d, s, NGPC_WIDTH * 2);
        }
    } else {
        /* Scaled 1.5x (240x228, centered vertically at y=6) */
        int start_y = (240 - 228) / 2;
        for (int y = 0; y < 152; y++) {
            const uint16_t *s = src_buf + (y * 160);
            int out_y1 = start_y + (y * 3) / 2;
            int out_y2 = start_y + ((y * 3) + 1) / 2;

            uint16_t *d1 = dst_fb + (out_y1 * 240);
            uint16_t *d2 = (out_y2 < 240 && out_y2 != out_y1) ? (dst_fb + (out_y2 * 240)) : NULL;

            /* Expand 2 source pixels into 3 destination pixels across 160 -> 240 */
            int dx = 0;
            for (int sx = 0; sx < 160; sx += 2) {
                uint16_t p0 = s[sx];
                uint16_t p1 = s[sx + 1];

                d1[dx]     = p0;
                d1[dx + 1] = p0; /* or blend */
                d1[dx + 2] = p1;

                if (d2) {
                    d2[dx]     = p0;
                    d2[dx + 1] = p0;
                    d2[dx + 2] = p1;
                }
                dx += 3;
            }
        }
    }

    vmupro_push_double_buffer_frame();
}

static uint8_t read_ngpc_input(void) {
    vmupro_btn_read();
    uint8_t pad = 0;

    /* NGPC bitmask: 0=Up, 1=Down, 2=Left, 3=Right, 4=A, 5=B, 6=Option */
    if (vmupro_btn_held(DPad_Up))    pad |= (1 << 0);
    if (vmupro_btn_held(DPad_Down))  pad |= (1 << 1);
    if (vmupro_btn_held(DPad_Left))  pad |= (1 << 2);
    if (vmupro_btn_held(DPad_Right)) pad |= (1 << 3);
    if (vmupro_btn_held(Btn_A))      pad |= (1 << 4);
    if (vmupro_btn_held(Btn_B))      pad |= (1 << 5);
    if (vmupro_btn_held(Btn_Mode))   pad |= (1 << 6);

    return pad;
}

void app_main(void) {
    vmupro_start_double_buffer_renderer();

    /* 1. Ensure ROM directory exists */
    if (!vmupro_folder_exists(ROM_DIR)) {
        vmupro_create_folder(ROM_DIR);
    }

    /* 2. Launch the native VMU Pro ROM Selector */
    vmupro_emubrowser_settings_t settings = vmupro_emubrowser_defaults();
    settings.title = "Select NGPC ROM";
    settings.rootPath = ROM_DIR;
    settings.filterExtension = ".ngc,.ngp";
    settings.showFiles = true;
    settings.showFolders = true;
    vmupro_emubrowser_init(settings);

    char rom_path[256] = {0};
    vmupro_emubrowser_error_t err = vmupro_emubrowser_render_contents(rom_path);

    if (err != VMUPRO_EMUBROWSER_OK || strlen(rom_path) == 0) {
        /* User canceled or no file picked */
        vmupro_stop_double_buffer_renderer();
        return;
    }

    /* 3. Initialize RACE core */
    vmupro_display_clear(VMUPRO_COLOR_BLACK);
    vmupro_set_font(VMUPRO_FONT_SMALL);
    vmupro_draw_text("Loading ROM...", 10, 110, VMUPRO_COLOR_VMUGREEN, VMUPRO_COLOR_BLACK);
    vmupro_push_double_buffer_frame();

    if (emu_init() != 0 || emu_load_rom(rom_path) != 0) {
        vmupro_display_clear(VMUPRO_COLOR_BLACK);
        vmupro_draw_text("Failed to load ROM!", 10, 100, VMUPRO_COLOR_RED, VMUPRO_COLOR_BLACK);
        vmupro_draw_text("Press B to exit", 10, 120, VMUPRO_COLOR_GREY, VMUPRO_COLOR_BLACK);
        vmupro_push_double_buffer_frame();

        while (true) {
            vmupro_btn_read();
            if (vmupro_btn_pressed(Btn_B)) break;
            vmupro_sleep_ms(33);
        }
        vmupro_stop_double_buffer_renderer();
        return;
    }

    /* 4. Emulation Loop (60 FPS) */
    vmupro_display_clear(VMUPRO_COLOR_BLACK);
    while (g_running) {
        uint8_t input = read_ngpc_input();
        emu_set_input(input);

        /* Sleep button toggles 1.5x full screen scaling */
        if (vmupro_btn_pressed(Btn_Sleep)) {
            g_scale_1_5x = !g_scale_1_5x;
            vmupro_display_clear(VMUPRO_COLOR_BLACK);
        }

        emu_execute_frame();
        render_screen(ngpc_screen_buffer, g_scale_1_5x);

        vmupro_sleep_ms(16); /* ~60 FPS */
    }

    vmupro_stop_double_buffer_renderer();
}
/* END OF MAIN.C */
