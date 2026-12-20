/*
 * Host unit test for Mac II Display Card 8*24 packed 24-bit RGB (jmfb.c):
 * verifies jmfb_write_packed32(), jmfb_read8()/jmfb_write8(), and
 * jmfb_render_line() RGB565 output on both even and odd pixels.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mac_internal.h"

mac_machine_t mac;

void ii_set_vram_window(bool linear) { (void)linear; }
void ii_slot_irq(int slot, bool on) { (void)slot; (void)on; }
uint64_t mac_now(void) { return 0; }

static int s_checks, s_failed;
static void check(bool ok, const char *name)
{
    s_checks++;
    if (!ok) {
        s_failed++;
        printf("FAIL: %s\n", name);
    }
}

static uint16_t exp565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}

int main(void)
{
    mac.vram = calloc(1, 0x100000);
    mac.monitor = 0; /* 13" Hi-Res (640x480) */
    jmfb_reset();

    /* Enable transfer (bit 6) + packed 24-bit RGB (bit 2), base=0, stride=640*3/8=240, RAMDAC mode 0xD */
    jmfb_write(0x200000, 0x0044);
    jmfb_write(0x200008, 0);
    jmfb_write(0x20000C, 240);
    jmfb_write(0x200208, (0x0D << 1));

    check(jmfb_screen_depth() == 24, "RAMDAC mode 0xD reports 24-bit depth");

    /* Write 4 known RGB patches via packed32: Red, Green, Blue, Custom (0xA8, 0x54, 0x28) */
    check(jmfb_write_packed32(0,  0x00FF0000u), "packed32 pixel 0 (Red)");
    check(jmfb_write_packed32(4,  0x0000FF00u), "packed32 pixel 1 (Green)");
    check(jmfb_write_packed32(8,  0x000000FFu), "packed32 pixel 2 (Blue)");
    check(jmfb_write_packed32(12, 0x00A85428u), "packed32 pixel 3 (Custom)");

    /* Byte-wise readback through packed 24-bit window */
    check(jmfb_read8(0) == 0 && jmfb_read8(1) == 0xFF && jmfb_read8(2) == 0x00 && jmfb_read8(3) == 0x00,
          "packed read8 pixel 0 returns 00 FF 00 00");
    check(jmfb_read8(12) == 0 && jmfb_read8(13) == 0xA8 && jmfb_read8(14) == 0x54 && jmfb_read8(15) == 0x28,
          "packed read8 pixel 3 returns 00 A8 54 28");

    /* Byte-wise write to pixel 4 (White) and pixel 5 (Mid grey) */
    jmfb_write8(17, 0xFF); jmfb_write8(18, 0xFF); jmfb_write8(19, 0xFF);
    jmfb_write8(21, 0x80); jmfb_write8(22, 0x80); jmfb_write8(23, 0x80);

    uint16_t line[640];
    jmfb_render_line(0, line);
    check(line[0] == exp565(0xFF, 0x00, 0x00), "render pixel 0 (even) Red RGB565");
    check(line[1] == exp565(0x00, 0xFF, 0x00), "render pixel 1 (odd) Green RGB565");
    check(line[2] == exp565(0x00, 0x00, 0xFF), "render pixel 2 (even) Blue RGB565");
    check(line[3] == exp565(0xA8, 0x54, 0x28), "render pixel 3 (odd) Custom RGB565");
    check(line[4] == exp565(0xFF, 0xFF, 0xFF), "render pixel 4 (even) White RGB565");
    check(line[5] == exp565(0x80, 0x80, 0x80), "render pixel 5 (odd) Grey RGB565");

    free(mac.vram);
    printf("jmfb_rgb24_test  %d checks, %d failed\n", s_checks, s_failed);
    return s_failed ? 1 : 0;
}
