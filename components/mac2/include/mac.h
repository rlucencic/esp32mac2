/*
 * Macintosh LC: 68020 at 15.67 MHz, the V8 system ASIC (RAM controller up
 * to 10 MB, VIA, pseudo-VIA, video from its own VRAM through the Ariel
 * colour table, 640 x 480 in 1 to 8 bits per pixel or 512 x 384 up to
 * thousands of colours, the ASC's sound FIFO), the Egret microcontroller
 * (ADB keyboard and mouse, real-time clock, parameter RAM).
 *
 * Macintosh II: 68020 and 68881 at 15.67 MHz, two VIAs (ADB through VIA1's
 * shift register, the real-time clock), the original ASC, NuBus with the
 * Macintosh Display Card 8*24 in slot $9 (640 x 480 up to millions of
 * colours), the 24-bit address translation.
 *
 * Disk images (any size) go through a paravirtual replacement of the ROM's
 * .Sony driver, as in ../esp32mac.
 *
 * Platform independent: the caller provides all memory and drives the
 * emulation one video frame at a time.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef enum {
    MAC_MODEL_LC,           /* 512 KB ROM, V8, Egret */
    MAC_MODEL_II,           /* 256 KB ROM, VIA2, NuBus, the 8*24 card in slot $9, 68881 */
} mac_model_t;

typedef enum {
    MAC_MONITOR_13,         /* 13" RGB: 640 x 480, up to 256 colours */
    MAC_MONITOR_12,         /* 12" RGB: 512 x 384, up to thousands */
} mac_monitor_t;

#define MAC_SCREEN_MAX_WIDTH    640
#define MAC_SCREEN_MAX_HEIGHT   480
#define MAC_SCREEN_HZ           60

#define MAC_DRIVES              3       /* Mac drive numbers 1 .. 3 */
#define MAC_PRAM_SIZE           256     /* parameter RAM */
#define MAC_VRAM_SIZE           0x100000    /* video RAM: the LC's 512 KB, the 8*24's 1 MB */
#define MAC_CARD_ROM_SIZE       0x8000      /* the 8*24 card's declaration ROM */
#define MAC_OPCODE_TABLES_SIZE  0x50000

typedef struct {
    uint8_t *ram;           /* ram_size bytes */
    uint32_t ram_size;      /* LC: 2, 4, 6 or 10 MB (2 MB on the board, a SIMM pair);
                             * II: 2, 4 or 8 MB */
    uint8_t *vram;          /* MAC_VRAM_SIZE bytes */
    const uint8_t *rom;     /* ROM image as dumped (big-endian) */
    uint32_t rom_size;      /* LC 512 KB, II 256 KB */
    uint8_t *rom_copy;      /* rom_size bytes: working copy (it gets patched);
                             * may be the same buffer as rom */
    mac_monitor_t monitor;
    /* II: the Macintosh Display Card 8*24's declaration ROM (341-0868,
     * MAC_CARD_ROM_SIZE bytes, as dumped)
     */
    const uint8_t *card_rom;
    uint32_t card_rom_size;

    /* MAC_PRAM_SIZE bytes of parameter RAM, kept by the caller across
     * power-offs. The Mac writes into it; pram_changed is called (from the
     * emulation task) after it did, at most once a frame.
     */
    uint8_t *pram;
    void (*pram_changed)(void);

    /* The Mac ejected the disk in this drive (0-based), from the emulation
     * task: the file is closed already
     */
    void (*disk_ejected)(int drive);

    /* MAC_OPCODE_TABLES_SIZE bytes for copies of the CPU core's opcode
     * tables, or NULL (read-only data in flash is slow on the ESP32)
     */
    void *opcode_tables;

    /* Optional LocalTalk LLAP frame TX callback (SCC Channel B SDLC mode) */
    void (*localtalk_tx)(const uint8_t *frame, int len);
    /* Optional NuBus Ethernet card (DP8390/NS8390 in slot $A, usernet) */
    void (*net_send)(const uint8_t *frame, int len);
    uint8_t net_mac[6];

    /* Mac II: 68851 PMMU in place of the HMMU (for VM / MODE32 / A/UX) */
    bool pmmu;
} mac_config_t;

typedef struct {
    uint32_t frames;        /* video frames emulated */
    uint32_t pc;
    uint16_t sr;
    uint32_t ticks;         /* Mac OS Ticks (0 before the OS is up) */
    bool halted;            /* CPU stopped by a double bus fault until a reset */
} mac_status_t;

/* Fill MAC_PRAM_SIZE bytes of parameter RAM with defaults (mac_init does
 * it for parameter RAM that isn't valid)
 */
void mac_pram_defaults(uint8_t *pram, mac_model_t model);

/* The video's parameter RAM for this monitor: kept if it is for it (its
 * depth too), else the monitor's in 256 colours (mac_init does it)
 */
void mac_pram_monitor(uint8_t *pram, mac_model_t model, mac_monitor_t monitor);

/* Name of a known ROM ("Macintosh LC", "Macintosh II") and its model; NULL if the image
 * isn't a ROM this emulator knows how to patch
 */
const char *mac_rom_identify(const uint8_t *rom, uint32_t size, mac_model_t *model);

/* Set up the machine and cold-reset it. False if the ROM is unusable. */
bool mac_init(const mac_config_t *config);

/* Cold reset, as the power switch */
void mac_reset(void);

/* Programmer's interrupt switch (NMI): the debugger, if one is installed */
void mac_interrupt_switch(void);

/* Emulate one video frame (60.15 Hz) */
void mac_run_frame(void);

/* LocalTalk (SCC Channel B SDLC) and NuBus Ethernet card (slot $A) */
void mac_localtalk_receive(const uint8_t *frame, int len);
bool mac_net_fitted(void);
int mac_net_receive(const uint8_t *frame, int len);
void mac_net_counts(uint32_t *sent, uint32_t *received);

void mac_get_status(mac_status_t *status);
mac_model_t mac_model(void);

/* The chips' state, for a status page: plain values copied from the
 * emulation, safe to call from another task (no side effects)
 */
typedef struct {
    bool overlay;           /* the ROM at 0 too (from power-on until the ROM's start) */
    bool mode24;            /* 24-bit addresses (the LC's pseudo-VIA PB3, the II's VIA2 PB3) */
    uint32_t rom_checksum;  /* the ROM's first long word */
    uint8_t ram_config;     /* LC: the V8's RAM configuration; II: VIA2 PA7-PA6 (bank B's place) */
    uint8_t via1_enabled;   /* VIA1's interrupts enabled: bit 0 CA2 .. 2 SR .. 6 timer 1 */
    uint8_t via2_enabled;   /* II: VIA2's (bit 1 the slots, 4 the ASC); LC: the pseudo-VIA's
                             * (bit 1 the slots, 4 the sound) */
    uint8_t slots_enabled;  /* LC: the pseudo-VIA's slot enables (bit 6 the built-in video) */
    bool scc_interrupts;    /* the SCC's master interrupt enable */
    bool button;            /* the mouse button as the Mac has it */
    int16_t pointer_x, pointer_y;   /* the pointer (low memory Mouse), once the OS is up */
    uint32_t time;          /* the clock's time now (Egret's, the II's RTC): seconds since 1904, local */
    int64_t clock_offset;   /* seconds the Mac set its clock (Egret's, the II's RTC) from the host's */
    bool autopoll;          /* LC: Egret polls the ADB devices */
    uint8_t autopoll_ms;
    uint16_t adb_devices;   /* LC: the autopoll list, bit n address n */
    uint32_t video_offset;  /* where the picture starts in video RAM */
    uint32_t video_stride;  /* bytes a line */
    uint8_t asc_mode;       /* 0 off, 1 FIFO, 2 wavetable */
    bool asc_stereo;        /* FIFOs A (left) and B (right) */
    uint16_t fifo[2];       /* bytes waiting in FIFOs A and B */
    uint16_t fed;           /* bytes the FIFOs took during the last frame (0: idle) */
    uint16_t voice_hz[4];   /* the wavetable voices' pitches (0 still) */
} mac_chips_status_t;

void mac_get_chips(mac_chips_status_t *status);

/* The colours the screen's pixel values show now, as $RRGGBB: every one
 * up to `max` of them, else `max` spread evenly over them (0, 17, ... 255
 * for 16 of 256); 0 for direct colour (16 and 24 bits)
 */
int mac_screen_colours(uint32_t *rgb, int max);

/* Free RAM as the Mac OS sees it (see ../esp32mac); false before the OS is up */
bool mac_ram_free(uint32_t *free_bytes, uint32_t *system_free);

/* Read Mac memory without side effects (RAM, ROM and VRAM, else 0) */
uint16_t mac_peek16(uint32_t address);

/* ---- Screen ---- */

/* The monitor's picture: 640 x 480 or 512 x 384 */
void mac_screen_size(int *width, int *height);

/* Bits per pixel the Mac drives the screen at now (1, 2, 4, 8 or 16) */
int mac_screen_depth(void);

/* Render screen line y as RGB565, width pixels */
void mac_render_line_rgb565(int y, uint16_t *dst);

/* Changes when the picture changes (video RAM, colour table or mode written) */
uint32_t mac_screen_signature(void);

/* ---- Sound: 16-bit stereo at MAC_AUDIO_HZ (one sample per 704 CPU cycles) ---- */

#define MAC_AUDIO_HZ            22255

void mac_audio_enable(bool enable);
int mac_audio_render(int16_t *dst, int frames);
int mac_audio_pending(void);

/* ---- Disk images: drives 0 .. MAC_DRIVES - 1 (Mac drive numbers 1 ..) ----
 *
 * Raw images (.dsk, .img, .hfv: 800K, 1.4M floppies or hard disks of any
 * size), Disk Copy 4.2 images (.image), partitioned hard disk and CD
 * images, and uncompressed .dmg images. A read-only file is a locked disk. Not while mac_run_frame()
 * runs; the Mac sees the disk inserted within half a second.
 */
bool mac_disk_insert(int drive, const char *path);
void mac_disk_eject(int drive);
const char *mac_disk_path(int drive);      /* NULL when empty */
bool mac_disk_write_protected(int drive);

/* Size in bytes of the disk in the drive, 0 when empty */
uint64_t mac_disk_size(int drive);

/* The free space on the disk in the drive and its volume's size, as its
 * MFS, HFS or HFS+ volume counts them (worked out at insert and a second
 * after the last write); false if not known. Safe to call from another task.
 */
bool mac_disk_space(int drive, uint64_t *free_bytes, uint64_t *size);
/* The disk's bytes as the Mac sees them (its volume from 0); false past
 * its end (the host build's dumps)
 */
bool mac_disk_read(int drive, uint64_t offset, void *buf, uint32_t len);

/* Make a blank disk image of `bytes` (a multiple of 512) */
bool mac_disk_create(const char *path, uint32_t bytes);

typedef struct {
    int light;              /* drive accessed in the last ~0.3 s, -1 none */
    uint32_t reads[MAC_DRIVES];     /* 512-byte blocks read and written */
    uint32_t writes[MAC_DRIVES];
} mac_disk_status_t;

void mac_disk_status(mac_disk_status_t *status);

/* ---- Keyboard and mouse: safe to call from another task ---- */

/* Mac virtual key code (ADB key code, e.g. 0x00 = A, 0x37 = Command,
 * 0x7B..0x7E = arrows)
 */
void mac_key(uint8_t keycode, bool down);

/* Type text, a key every 4 frames or more, after what's still being typed
 * (1024 characters waiting at most: the rest left out): the US layout's
 * keys, with Shift where needed; '\n' Return, '\b' Delete, '\t' Tab. A key
 * waits till the Mac has taken the one before.
 */
void mac_type(const char *text);
/* Whether a key of typed text is still to come or still down */
bool mac_typing(void);

/* Relative mouse motion (pixels) and the button */
void mac_mouse(int dx, int dy, bool button);

/* Put the pointer at screen position (x, y) (the console, host scripts) */
void mac_mouse_position(int x, int y, bool button);
