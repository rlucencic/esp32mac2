/*
 * asc_vol_test.c: verify Mac II (ASC $806 bits 7:5) and Mac LC (Egret DFAC
 * 0x0E bits 2:0) volume scaling across mute (0), mid (3), and full (7).
 */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mac_internal.h"

mac_machine_t mac;
static uint64_t s_now;
uint64_t mac_now(void) { return s_now; }
void mac_schedule(int ev, uint64_t at) { (void)ev; (void)at; }
void asc_irq_changed(bool active) { (void)active; }

static int s_checks, s_failed;
static void check(bool ok, const char *name)
{
    s_checks++;
    if (!ok) {
        s_failed++;
        fprintf(stderr, "FAIL: %s\n", name);
    }
}

static int peak_frame(bool v8, uint8_t vol)
{
    s_now = 0;
    mac.frame_start = 0;
    asc_reset(v8);
    if (!v8) {
        asc_write(0x801, 1);                /* FIFO mode */
        asc_write(0x806, (uint8_t)(vol << 5));
    } else {
        asc_set_dfac_volume(vol);
    }
    /* Feed a square wave into FIFO A */
    for (int i = 0; i < FRAME_LINES; i++) {
        asc_write(0x000, (i & 16) ? 0xE0 : 0x20);
    }
    s_now = (uint64_t)FRAME_LINES * LINE_CYCLES;
    asc_frame_end();
    int16_t pcm[FRAME_LINES * 2];
    int n = mac_audio_render(pcm, FRAME_LINES);
    int peak = 0;
    for (int i = 0; i < n * 2; i++) {
        int a = abs(pcm[i]);
        if (a > peak) peak = a;
    }
    return peak;
}

int main(void)
{
    mac_audio_enable(true);

    int ii_mute = peak_frame(false, 0);
    int ii_mid  = peak_frame(false, 3);
    int ii_full = peak_frame(false, 7);
    check(ii_mute == 0, "Mac II ASC volume 0 mutes PCM");
    check(ii_mid > 0 && ii_mid < ii_full, "Mac II ASC volume 3 scales below full");
    check(ii_full > 10000, "Mac II ASC volume 7 outputs full amplitude");

    int lc_mute = peak_frame(true, 0);
    int lc_mid  = peak_frame(true, 3);
    int lc_full = peak_frame(true, 7);
    check(lc_mute == 0, "Mac LC DFAC volume 0 mutes PCM");
    check(lc_mid > 0 && lc_mid < lc_full, "Mac LC DFAC volume 3 scales below full");
    check(lc_full == ii_full && lc_mid == ii_mid, "Mac LC DFAC scaling matches Mac II ASC");

    printf("asc_vol_test  %d checks, %d failed\n", s_checks, s_failed);
    return s_failed ? 1 : 0;
}
