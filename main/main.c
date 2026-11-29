/*
 * Macintosh LC and II emulator on the M5Stack Tab5.
 *
 * The board side (tasks, LCD, touch, WiFi, Bluetooth, setup screen, web
 * page, console) is the shared runtime in ../esp32emu; this file plugs the
 * Mac into it: memory, ROM, settings, keyboard map, touch, disks, status.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "emu/console.h"
#include "emu/emu.h"
#include "mac.h"
#include "rom_store.h"
#include "settings.h"

static const char *TAG = "main";

static mac_config_t s_cfg;
static uint8_t s_pram[MAC_PRAM_SIZE];
static int s_pram_model = -1;       /* whose parameter RAM s_pram holds */
static volatile bool s_pram_dirty;
static const char *s_rom_name;
static uint8_t *s_card_rom;

/* ---- Memory ----
 *
 * The CPU core's opcode tables, video RAM, the ROM copies and the Mac's RAM
 * (up to 10 MB in one block), first thing at power-on, before the screen,
 * WiFi and Bluetooth fragment PSRAM. The rest of the board needs ~1.8 MB
 * of it at most (screen buffer, WiFi, Bluetooth, setup screen).
 */
#define PSRAM_FOR_THE_REST      (1792 * 1024)
#define MB                      (1024 * 1024)
#define RAM_CHOICES             4

/* The sizes each model takes (LC: the board's 2 MB and a SIMM pair; II:
 * two banks), and their buttons
 */
static const uint16_t ram_sizes[2][RAM_CHOICES] = { { 2, 4, 6, 10 }, { 2, 4, 8, 0 } };
static const char *const ram_names_lc[] = { "2 MB", "4 MB", "6 MB", "10 MB", "" };
static const char *const ram_names_ii[] = { "2 MB", "4 MB", "8 MB", "" };

static uint16_t s_ram_limit_mb = 2;

/* The biggest size of the model's at or below the setting (and what fits) */
static uint32_t ram_wanted(void)
{
    const uint16_t *sizes = ram_sizes[settings.model];
    uint16_t mb = sizes[0];
    for (int i = 0; i < RAM_CHOICES && sizes[i]; i++) {
        if (sizes[i] <= settings.ram_mb && sizes[i] <= s_ram_limit_mb) {
            mb = sizes[i];
        }
    }
    return mb * MB;
}

static void load_pram(void)
{
    if (s_pram_model != settings.model) {
        s_pram_model = settings.model;
        if (!settings_load_pram(settings.model, s_pram)) {
            mac_pram_defaults(s_pram, settings.model);
        }
    }
}

static void reserve_memory(void)
{
    settings_load();
    load_pram();
    s_cfg.opcode_tables = heap_caps_malloc(MAC_OPCODE_TABLES_SIZE, MALLOC_CAP_SPIRAM);
    s_cfg.vram = heap_caps_malloc(MAC_VRAM_SIZE, MALLOC_CAP_SPIRAM);
    s_cfg.rom_copy = heap_caps_malloc(ROM_MAX_SIZE, MALLOC_CAP_SPIRAM);
    s_card_rom = heap_caps_malloc(MAC_CARD_ROM_SIZE, MALLOC_CAP_SPIRAM);

    size_t room = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    room = room > PSRAM_FOR_THE_REST ? room - PSRAM_FOR_THE_REST : 0;
    s_ram_limit_mb = room / MB > 10 ? 10 : room / MB;
    uint32_t ram_size = ram_wanted();
    if (ram_size / MB != settings.ram_mb) {
        ESP_LOGW(TAG, "%u MB of Mac RAM wanted, using %u MB", (unsigned)settings.ram_mb,
                 (unsigned)(ram_size / MB));
    }
    s_cfg.ram = heap_caps_malloc(ram_size, MALLOC_CAP_SPIRAM);
    s_cfg.ram_size = ram_size;
}

/* ---- Parameter RAM: saved from a core 0 task, not the emulation ---- */

static void pram_changed(void)
{
    s_pram_dirty = true;
}

static void every_second(void)
{
    if (s_pram_dirty) {
        s_pram_dirty = false;
        settings_save_pram(s_pram_model, s_pram);
    }
}

static void disk_ejected(int drive)
{
    disks_ejected(drive);
}

/* ---- Starting ---- */

static bool start(void)
{
    uint32_t rom_size;
    bool ii = settings.model == MAC_MODEL_II;
    if (s_cfg.rom_copy == NULL || !rom_store_load(settings.model, s_cfg.rom_copy, &rom_size, &s_rom_name)) {
        emu_set_message(ii ? "No Macintosh II ROM: put it in roms/ii.rom and flash with idf.py flash."
                           : "No Macintosh LC ROM: put it in roms/lc.rom and flash with idf.py flash.");
        return false;
    }
    if (ii && (s_card_rom == NULL || !rom_store_load_card(s_card_rom))) {
        emu_set_message("No ROM for the Mac II's video card (the Display Card 8*24's, 341-0868): "
                        "put it in roms/mdc824.rom and flash with idf.py flash.");
        return false;
    }
    if (s_pram_dirty) {
        s_pram_dirty = false;
        settings_save_pram(s_pram_model, s_pram);
    }
    load_pram();
    uint32_t ram_size = ram_wanted();
    if (s_cfg.ram == NULL || s_cfg.ram_size != ram_size) {
        free(s_cfg.ram);
        s_cfg.ram = heap_caps_malloc(ram_size, MALLOC_CAP_SPIRAM);
        if (s_cfg.ram == NULL) {
            /* PSRAM is in pieces by now: restart the board, which takes the
             * memory first and goes straight into the Mac (the setting is saved)
             */
            ESP_LOGW(TAG, "no %u MB block for the Mac RAM now: restarting the board",
                     (unsigned)(ram_size / MB));
            emu_reboot_into_machine();
        }
        s_cfg.ram_size = ram_size;
    }
    s_cfg.rom = s_cfg.rom_copy;     /* patched in place */
    s_cfg.rom_size = rom_size;
    s_cfg.monitor = settings.monitor;
    s_cfg.card_rom = ii ? s_card_rom : NULL;
    s_cfg.card_rom_size = ii ? MAC_CARD_ROM_SIZE : 0;
    s_cfg.pram = s_pram;
    s_cfg.pram_changed = pram_changed;
    s_cfg.disk_ejected = disk_ejected;
    if (!mac_init(&s_cfg)) {
        emu_set_message("The ROM could not be prepared: see the log.");
        return false;
    }
    return true;
}

static bool halted(void)
{
    mac_status_t s;
    mac_get_status(&s);
    return s.halted;
}

static void screen_mode(emu_screen_t *mode)
{
    mac_screen_size(&mode->width, &mode->height);
    mode->hz = MAC_SCREEN_HZ;
}

/* ---- Keyboard, mouse, touch ---- */

/* HID keyboard usages 0x00-0x67 to Mac key codes (US positions); K() marks
 * an entry (Mac key code 0 is A), 0 = no Mac key
 */
#define K(code)     ((code) | 0x80)
static const uint8_t usage_to_mac[0x68] = {
    [0x04] = K(0x00), [0x05] = K(0x0B), [0x06] = K(0x08), [0x07] = K(0x02),     /* a b c d */
    [0x08] = K(0x0E), [0x09] = K(0x03), [0x0A] = K(0x05), [0x0B] = K(0x04),     /* e f g h */
    [0x0C] = K(0x22), [0x0D] = K(0x26), [0x0E] = K(0x28), [0x0F] = K(0x25),     /* i j k l */
    [0x10] = K(0x2E), [0x11] = K(0x2D), [0x12] = K(0x1F), [0x13] = K(0x23),     /* m n o p */
    [0x14] = K(0x0C), [0x15] = K(0x0F), [0x16] = K(0x01), [0x17] = K(0x11),     /* q r s t */
    [0x18] = K(0x20), [0x19] = K(0x09), [0x1A] = K(0x0D), [0x1B] = K(0x07),     /* u v w x */
    [0x1C] = K(0x10), [0x1D] = K(0x06),                                   /* y z */
    [0x1E] = K(0x12), [0x1F] = K(0x13), [0x20] = K(0x14), [0x21] = K(0x15),     /* 1 2 3 4 */
    [0x22] = K(0x17), [0x23] = K(0x16), [0x24] = K(0x1A), [0x25] = K(0x1C),     /* 5 6 7 8 */
    [0x26] = K(0x19), [0x27] = K(0x1D),                                   /* 9 0 */
    [0x28] = K(0x24),      /* Return */
    [0x29] = K(0x35),      /* Esc */
    [0x2A] = K(0x33),      /* Backspace -> Delete */
    [0x2B] = K(0x30),      /* Tab */
    [0x2C] = K(0x31),      /* Space */
    [0x2D] = K(0x1B),      /* - */
    [0x2E] = K(0x18),      /* = */
    [0x2F] = K(0x21),      /* [ */
    [0x30] = K(0x1E),      /* ] */
    [0x31] = K(0x2A),      /* \ */
    [0x32] = K(0x2A),      /* non-US # */
    [0x33] = K(0x29),      /* ; */
    [0x34] = K(0x27),      /* ' */
    [0x35] = K(0x32),      /* ` */
    [0x36] = K(0x2B),      /* , */
    [0x37] = K(0x2F),      /* . */
    [0x38] = K(0x2C),      /* / */
    [0x39] = K(0x39),      /* Caps Lock */
    [0x3A] = K(0x7A), [0x3B] = K(0x78), [0x3C] = K(0x63), [0x3D] = K(0x76),     /* F1-F4 */
    [0x3E] = K(0x60), [0x3F] = K(0x61), [0x40] = K(0x62), [0x41] = K(0x64),     /* F5-F8 */
    [0x42] = K(0x65), [0x43] = K(0x6D), [0x44] = K(0x67), [0x45] = K(0x6F),     /* F9-F12 */
    [0x46] = K(0x69), [0x47] = K(0x6B), [0x48] = K(0x71),                    /* F13-F15 */
    [0x49] = K(0x72),      /* Insert -> Help */
    [0x4A] = K(0x73),      /* Home */
    [0x4B] = K(0x74),      /* Page Up */
    [0x4C] = K(0x75),      /* Delete -> forward delete */
    [0x4D] = K(0x77),      /* End */
    [0x4E] = K(0x79),      /* Page Down */
    [0x4F] = K(0x7C),      /* Right */
    [0x50] = K(0x7B),      /* Left */
    [0x51] = K(0x7D),      /* Down */
    [0x52] = K(0x7E),      /* Up */
    [0x53] = K(0x47),      /* Num Lock -> Clear */
    [0x54] = K(0x4B),      /* keypad / */
    [0x55] = K(0x43),      /* keypad * */
    [0x56] = K(0x4E),      /* keypad - */
    [0x57] = K(0x45),      /* keypad + */
    [0x58] = K(0x4C),      /* keypad Enter */
    [0x59] = K(0x53), [0x5A] = K(0x54), [0x5B] = K(0x55),                    /* keypad 1 2 3 */
    [0x5C] = K(0x56), [0x5D] = K(0x57), [0x5E] = K(0x58),                    /* keypad 4 5 6 */
    [0x5F] = K(0x59), [0x60] = K(0x5B), [0x61] = K(0x5C),                    /* keypad 7 8 9 */
    [0x62] = K(0x52),      /* keypad 0 */
    [0x63] = K(0x41),      /* keypad . */
    [0x64] = K(0x0A),      /* non-US \ (ISO key left of Z) */
    [0x67] = K(0x51),      /* keypad = */
};

/* Modifier usages $E0-$E7: LCtrl LShift LAlt LGUI RCtrl RShift RAlt RGUI ->
 * Control, Shift, Option, Command (one key each on the Mac)
 */
static const uint8_t modifier_to_mac[8] = { 0x3B, 0x38, 0x3A, 0x37, 0x3B, 0x38, 0x3A, 0x37 };

static uint8_t s_modifiers;

static void hid_key(uint8_t usage, bool pressed)
{
    if (usage >= 0xE0 && usage <= 0xE7) {
        int bit = usage - 0xE0;
        uint8_t code = modifier_to_mac[bit];
        uint8_t mask = 0;
        for (int i = 0; i < 8; i++) {
            mask |= modifier_to_mac[i] == code ? 1u << i : 0;
        }
        bool was = (s_modifiers & mask) != 0;
        s_modifiers = pressed ? s_modifiers | (1u << bit) : s_modifiers & ~(1u << bit);
        bool now = (s_modifiers & mask) != 0;
        if (was != now) {
            mac_key(code, now);
        }
        return;
    }
    if (usage < sizeof(usage_to_mac) && usage_to_mac[usage]) {
        mac_key(usage_to_mac[usage] & 0x7F, pressed);
    }
}

/* A Bluetooth mouse, and the touch screen as a touchpad (the runtime's:
 * its moves come in the Mac's pixels, a count each)
 */
static void hid_mouse(int dx, int dy, uint8_t buttons)
{
    /* The Mac has one button: any of them (the touchpad's long press holds it) */
    mac_mouse(dx, dy, buttons != 0);
}

/* ---- Setup screen choices ---- */

enum { CHOICE_MODEL, CHOICE_MEMORY, CHOICE_MONITOR, CHOICES };

static const char *const model_names[] = { "Mac LC", "Mac II", "" };
static const char *const monitor_names[] = { "640 x 480", "512 x 384", "" };
/* The colours each monitor gets: the LC's 512 KB of VRAM holds 16 bits a
 * pixel at 512 x 384, 8 at 640 x 480; the II's card 8 at both
 */
static const char *const monitor_names_lc[] = {
    "640 x 480\nup to 256 colours", "512 x 384\nup to 32,768 colours", "",
};
static const char *const monitor_names_ii[] = {
    "640 x 480\nup to 256 colours", "512 x 384\nup to 256 colours", "",
};

static int model_get(void)
{
    return settings.model;
}

static void model_set(int i)
{
    if (i == MAC_MODEL_LC || i == MAC_MODEL_II) {
        settings.model = i;
        settings_save();
    }
}

/* The model's size at or below the setting */
static int ram_get(void)
{
    const uint16_t *sizes = ram_sizes[settings.model];
    int at = 0;
    for (int i = 0; i < RAM_CHOICES && sizes[i]; i++) {
        if (sizes[i] <= settings.ram_mb) {
            at = i;
        }
    }
    return at;
}

static void ram_set(int i)
{
    if (i >= 0 && i < RAM_CHOICES && ram_sizes[settings.model][i]) {
        settings.ram_mb = ram_sizes[settings.model][i];
        settings_save();
    }
}

static int monitor_get(void)
{
    return settings.monitor;
}

static void monitor_set(int i)
{
    if (i == MAC_MONITOR_13 || i == MAC_MONITOR_12) {
        settings.monitor = i;
        settings_save();
    }
}

static const emu_choice_t choices[CHOICES] = {
    { "Model", model_names, model_get, model_set, false },
    { "Memory", ram_names_lc, ram_get, ram_set, false },
    { "Monitor", monitor_names, monitor_get, monitor_set, false },
};

/* The Memory and Monitor rows' buttons follow the model */
static const char *const *choice_names(int i)
{
    if (i == CHOICE_MEMORY) {
        return settings.model == MAC_MODEL_II ? ram_names_ii : ram_names_lc;
    }
    if (i == CHOICE_MONITOR) {
        return settings.model == MAC_MODEL_II ? monitor_names_ii : monitor_names_lc;
    }
    return NULL;
}

/* ---- Disks ---- */

static const char *const extensions[] = {
    ".dsk", ".img", ".image", ".hfv", ".hda", ".iso", ".toast", ".dmg", NULL,
};
static const char *const drive_names[] = { "Drive 1", "Drive 2", "Drive 3" };
static const disks_size_t sizes[] = {
    { 800 * 1024, "800 KB floppy" },
    { 1440 * 1024, "1.4 MB floppy" },
    { 20 * 1024 * 1024, "20 MB hard disk" },
    { 100 * 1024 * 1024, "100 MB hard disk" },
    { 500 * 1024 * 1024, "500 MB hard disk" },
};

static const disks_config_t disks = {
    .folder = "mac",
    .extensions = extensions,
    .description = "Disk images (.DSK, .IMG, .IMAGE, .HFV, .ISO, .DMG)",
    .title = "Disks",
    .button = "Disks",
    .nvs_namespace = "mac2disks",
    .drives = MAC_DRIVES,
    .drive_names = drive_names,
    .new_prefix = "BLANK",
    .new_extension = ".dsk",
    .sizes = sizes,
    .size_count = sizeof(sizes) / sizeof(sizes[0]),
    .max_upload = 2000ull * 1024 * 1024,
    .insert = mac_disk_insert,
    .eject = mac_disk_eject,
    .path = mac_disk_path,
    .write_protected = mac_disk_write_protected,
    .create = mac_disk_create,
};

/* ---- Status ---- */

static void size_text(char *buf, size_t len, uint64_t bytes)
{
    if (bytes >= 1024 * 1024 && bytes % (1024 * 1024) == 0) {
        snprintf(buf, len, "%llu MB", (unsigned long long)(bytes >> 20));
    } else if (bytes >= 1024 * 1024) {
        snprintf(buf, len, "%.1f MB", bytes / 1048576.0);
    } else {
        snprintf(buf, len, "%llu KB", (unsigned long long)(bytes >> 10));
    }
}

static const char *depth_text(int bits)
{
    switch (bits) {
    case 1:  return "black and white";
    case 2:  return "4 colours";
    case 4:  return "16 colours";
    case 8:  return "256 colours";
    case 16: return "thousands of colours";
    default: return "millions of colours";
    }
}

/* A colour for CSS: #rgb where that is exact (the Macs' standard colour
 * tables are), else #rrggbb
 */
static void css_colour(char *buf, size_t len, uint32_t rgb)
{
    unsigned r = (rgb >> 16) & 0xFF, g = (rgb >> 8) & 0xFF, b = rgb & 0xFF;
    if (r % 17 == 0 && g % 17 == 0 && b % 17 == 0) {
        snprintf(buf, len, "%x%x%x", r / 17, g / 17, b / 17);
    } else {
        snprintf(buf, len, "%06lx", (unsigned long)(rgb & 0xFFFFFF));
    }
}

/* The machine card on the web page: the chips' state now, from the core's
 * mac_get_chips() (plain values, read on the web server's task). The whole
 * /api/status reply has 4 KB (esp32emu's STATUS_SIZE): the rows are short.
 */
static void status_rows(emu_json_t *j)
{
    static char text[1024];             /* (the web server's task: not on its stack) */
    size_t n;
    mac_status_t s;
    mac_chips_status_t c;
    mac_get_status(&s);
    mac_get_chips(&c);
    bool ii = mac_model() == MAC_MODEL_II;
    unsigned long ram_mb = s_cfg.ram_size >> 20;

    snprintf(text, sizeof(text), ii ? "Macintosh II: a 68020 and a 68881 at 15.67 MHz, %lu MB RAM; NuBus: the "
             "8•24 card in slot $9, $A-$E empty" :
             "Macintosh LC: a 68020 at 15.67 MHz (a 16-bit bus), %lu MB RAM, the V8, Egret", ram_mb);
    emu_json_row(j, "System", text);

    /* The checksum in the ROM's first long word names it */
    snprintf(text, sizeof(text), "%s, %lu KB at $%s, checksum $%08lX",
             s_rom_name ? s_rom_name : "?", (unsigned long)(s_cfg.rom_size / 1024),
             !ii ? "A00000" : c.mode24 ? "800000" : "40000000", (unsigned long)c.rom_checksum);
    emu_json_row(j, "ROM", text);

    /* The LC: the V8 decodes 24 bits either way; the II: the HMMU in 24-bit
     * mode, the physical map in 32-bit mode. Bank B's place: VIA2 PA7-PA6.
     */
    static const unsigned bank_b_mb[4] = { 1, 2, 8, 32 };
    if (ii) {
        n = snprintf(text, sizeof(text), "%s; two %lu MB banks, bank B at %u MB (VIA2); %s",
                     c.mode24 ? "24-bit addresses" : "32-bit addresses", ram_mb / 2, bank_b_mb[c.ram_config >> 6],
                     c.mode24 ? "ROM $800000, slot $9 $900000, I/O $F00000" :
                     "ROM $40000000, I/O $50000000, slot $9 $F9000000");
    } else {
        n = snprintf(text, sizeof(text), "%s; V8 RAM configuration $%02X; ROM $A00000, I/O $F00000",
                     c.mode24 ? "24-bit addresses" : "32-bit addresses", c.ram_config);
    }
    if (c.overlay) {
        snprintf(text + n, sizeof(text) - n, "; overlay on");
    }
    emu_json_row(j, "Memory", text);
    uint32_t ram_free, system_free;
    if (mac_ram_free(&ram_free, &system_free)) {
        snprintf(text, sizeof(text), "%lu KB of %lu MB <span class=\"dim\">(system heap %lu KB free)</span>",
                 (unsigned long)(ram_free / 1024), ram_mb, (unsigned long)(system_free / 1024));
        emu_json_row_bar(j, "Free RAM", text, 100 - (int)((uint64_t)ram_free * 100 / s_cfg.ram_size));
    }

    int w, h, depth = mac_screen_depth();
    mac_screen_size(&w, &h);
    const char *monitor = w == 512 ? "12\" RGB" : ii ? "13\" Hi-Res" : "13\" RGB";
    if (ii) {
        snprintf(text, sizeof(text), "%d × %d, %s, 60.15 Hz, %s monitor; the 8•24 card's video RAM at $%lX, "
                 "%lu bytes a line", w, h, depth_text(depth), monitor,
                 (unsigned long)((c.mode24 ? 0x900000 : 0xF9000000) + c.video_offset),
                 (unsigned long)c.video_stride);
    } else {
        snprintf(text, sizeof(text), "%d × %d, %s, 60.15 Hz, %s monitor; the V8's video RAM at $%06lX, "
                 "%lu bytes a line", w, h, depth_text(depth), monitor,
                 (unsigned long)(0xF40000 + c.video_offset), (unsigned long)c.video_stride);
    }
    emu_json_row(j, "Screen", text);

    /* The colour table's entries the pixel values use (at 8 bits every 17th) */
    uint32_t colours[16];
    int count = mac_screen_colours(colours, 16);
    if (count == 0) {
        snprintf(text, sizeof(text), "Direct colour: the pixels hold their colours (no colour table)");
    } else {
        n = snprintf(text, sizeof(text), depth == 8 ? "16 of the 256 (every 17th): " : "%d colours: ", count);
        for (int i = 0; i < count && n < sizeof(text); i++) {
            char css[8];
            css_colour(css, sizeof(css), colours[i]);
            n += snprintf(text + n, sizeof(text) - n, "<b style=\"background:#%s\">&nbsp;&nbsp;&nbsp;</b> ", css);
        }
    }
    emu_json_row(j, "Palette", text);

    /* The ASC: FIFOs of 1 KB (the V8's has only A), or four wavetable voices */
    if (c.asc_mode == 1) {
        n = snprintf(text, sizeof(text), "%s: FIFO %s", ii ? "ASC" : "The V8's ASC",
                     ii ? (c.asc_stereo ? "stereo" : "mono") : "A");
        if (ii && c.asc_stereo) {
            n += snprintf(text + n, sizeof(text) - n, ", A %u, B %u of 1024 bytes", c.fifo[0], c.fifo[1]);
        } else {
            n += snprintf(text + n, sizeof(text) - n, ", %u of 1024 bytes", c.fifo[0]);
        }
        snprintf(text + n, sizeof(text) - n, c.fed ? "; playing" : "; idle");
    } else if (c.asc_mode == 2) {
        n = snprintf(text, sizeof(text), "ASC: wavetable");
        int voices = 0;
        for (int v = 0; v < 4 && n < sizeof(text); v++) {
            if (c.voice_hz[v]) {
                n += snprintf(text + n, sizeof(text) - n, "%s voice %d %u Hz", voices++ ? "," : ":", v + 1,
                              c.voice_hz[v]);
            }
        }
        if (!voices && n < sizeof(text)) {
            snprintf(text + n, sizeof(text) - n, ", every voice still");
        }
    } else {
        snprintf(text, sizeof(text), "ASC off");
    }
    emu_json_row(j, "Sound", text);

    if (c.overlay) {
        n = snprintf(text, sizeof(text), "Button %s", c.button ? "down" : "up");
    } else {
        n = snprintf(text, sizeof(text), "Pointer at %d, %d, button %s", c.pointer_x, c.pointer_y,
                     c.button ? "down" : "up");
    }
    if (ii) {
        snprintf(text + n, sizeof(text) - n, "; ADB through VIA1's shift register");
    } else if (c.autopoll) {
        snprintf(text + n, sizeof(text) - n, "; Egret polls ADB every %u ms", c.autopoll_ms);
    } else {
        snprintf(text + n, sizeof(text) - n, "; Egret's ADB autopoll off");
    }
    emu_json_row(j, "Mouse", text);

    emu_json_row(j, "Keyboard", "By position: Alt Option, Windows Command, Backspace Delete, Delete "
                 "forward delete, Insert Help, Num Lock Clear, Print Screen to Pause F13-F15");

    /* Levels: VIA1 1, the pseudo-VIA or VIA2 2, the SCC 4, the switch 7 */
    static const char *const via1_lc[7] = { "CA2", "60 Hz tick", "Egret", "CB2", "CB1", "timer 2", "timer 1" };
    static const char *const via1_ii[7] = { "one-second", "60 Hz tick", "ADB", "CB2", "CB1", "timer 2", "timer 1" };
    static const char *const via2_ii[7] = { "CA2", "slots", "SR", "CB2", "ASC", "timer 2", "timer 1" };
    const char *second = ii ? "VIA2" : "pseudo-VIA";
    unsigned mask = (s.sr >> 8) & 7;
    n = snprintf(text, sizeof(text), "Mask %u (%s%s%s on); VIA1:", mask, mask < 1 ? "VIA1, " : "",
                 mask < 2 ? second : "", mask < 2 ? ", SCC" : mask < 4 ? "SCC" : "NMI only");
    int listed = 0;
    for (int i = 0; i < 7 && n < sizeof(text); i++) {
        if (c.via1_enabled & (1 << i)) {
            n += snprintf(text + n, sizeof(text) - n, "%s %s", listed++ ? "," : "", (ii ? via1_ii : via1_lc)[i]);
        }
    }
    if (n < sizeof(text)) {
        n += snprintf(text + n, sizeof(text) - n, "%s; %s:", listed ? "" : " none", second);
    }
    listed = 0;
    for (int i = 0; i < 7 && n < sizeof(text); i++) {
        if (!(c.via2_enabled & (1 << i))) {
            continue;
        }
        const char *name = ii ? via2_ii[i] : i == 1 ? ((c.slots_enabled & 0x40) ? "video" : "slots") :
                           i == 4 ? "sound" : NULL;
        if (name) {
            n += snprintf(text + n, sizeof(text) - n, "%s %s", listed++ ? "," : "", name);
        }
    }
    if (n < sizeof(text)) {
        snprintf(text + n, sizeof(text) - n, "%s; SCC %s", listed ? "" : " none", c.scc_interrupts ? "on" : "off");
    }
    emu_json_row(j, "Interrupts", text);

    /* Egret's or the II's clock chip: seconds since 1904 in local time
     * (2082844800 to 1970)
     */
    time_t when = (time_t)c.time - 2082844800;
    struct tm tm;
    gmtime_r(&when, &tm);
    n = snprintf(text, sizeof(text), "%s: %04d-%02d-%02d %02d:%02d:%02d ", ii ? "The clock chip" : "Egret",
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec);
    if (c.clock_offset) {
        /* What the Mac set it to, from the board's time */
        long long o = c.clock_offset, a = o < 0 ? -o : o;
        snprintf(text + n, sizeof(text) - n, "(set %+lld %s from the board's)",
                 a < 120 ? o : a < 7200 ? o / 60 : a < 172800 ? o / 3600 : o / 86400,
                 a < 120 ? "s" : a < 7200 ? "min" : a < 172800 ? "h" : "days");
    } else {
        snprintf(text + n, sizeof(text) - n, "(the board's time)");
    }
    emu_json_row(j, "Clock", text);

    emu_json_row(j, "Disks", "Drives 1-3 (our .Sony driver): raw, Disk Copy 4.2, partitioned, .dmg (uncompressed, "
                 "locked) and CD images; no SCSI or serial devices");
}

static void status(emu_json_t *j, int section)
{
    char text[160];
    if (section == EMU_STATUS_ROWS) {
        status_rows(j);
        return;
    }
    mac_disk_status_t ds;
    mac_disk_status(&ds);
    for (int d = 0; d < MAC_DRIVES; d++) {
        const char *name = disks_name(d);
        size_text(text, sizeof(text), mac_disk_size(d));
        uint64_t free_bytes = 0, size = 0;
        mac_disk_space(d, &free_bytes, &size);
        emu_json_drive_space(j, drive_names[d], name, mac_disk_write_protected(d), ds.light == d,
                             ds.reads[d], ds.writes[d], name ? text : NULL, free_bytes, size);
    }
}

/* ---- Console ---- */

static void console_info(char *buf, size_t len)
{
    mac_status_t s;
    mac_get_status(&s);
    snprintf(buf, len, "frames %lu PC $%08lx SR $%04x Ticks %lu%s", (unsigned long)s.frames,
             (unsigned long)s.pc, s.sr, (unsigned long)s.ticks, s.halted ? " HALTED" : "");
}

/*   k <hex>            tap Mac key code <hex> (e.g. 24 Return)
 *   K <hex> <0|1>      Mac key code down (1) or up (0)
 *   m <dx> <dy> <btn>  move the mouse, button 0/1
 *   P <x> <y> <btn>    pointer at screen position x, y (p is the runtime's profiler)
 *   R <model> <MB> [m] restart as model 0 LC, 1 II, with that RAM (LC 2, 4, 6, 10;
 *                      II 2, 4, 8) and monitor (0 13", 1 12")
 *   n                  the programmer's interrupt switch
 *   T <text>           type it (\n Return; the US layout's keys), after what's
 *                      still being typed
 */
static bool console_command(const char *line)
{
    switch (line[0]) {
    case 'T': {
        char text[256];
        const char *s = line + 1;
        while (*s == ' ') {
            s++;
        }
        size_t n = 0;
        for (; *s && n < sizeof(text) - 1; s++) {
            if (s[0] == '\\' && s[1] == 'n') {
                text[n++] = '\n';
                s++;
            } else {
                text[n++] = *s;
            }
        }
        text[n] = 0;
        mac_type(text);
        return true;
    }
    case 'k': {
        unsigned code = strtoul(line + 1, NULL, 16);
        mac_key(code, true);
        vTaskDelay(pdMS_TO_TICKS(80));
        mac_key(code, false);
        return true;
    }
    case 'K': {
        unsigned code = 0, down = 0;
        if (sscanf(line + 1, "%x %u", &code, &down) == 2) {
            mac_key(code, down);
        }
        return true;
    }
    case 'm': {
        int dx = 0, dy = 0, button = 0;
        sscanf(line + 1, "%d %d %d", &dx, &dy, &button);
        mac_mouse(dx, dy, button);
        return true;
    }
    case 'P': {
        int x = 0, y = 0, button = 0;
        sscanf(line + 1, "%d %d %d", &x, &y, &button);
        mac_mouse_position(x, y, button);
        return true;
    }
    case 'R': {
        int model = 0, ram_mb = 0, monitor = settings.monitor;
        int n = sscanf(line + 1, "%d %d %d", &model, &ram_mb, &monitor);
        bool ok = n >= 2 && (model == MAC_MODEL_LC || model == MAC_MODEL_II) &&
                  (monitor == MAC_MONITOR_13 || monitor == MAC_MONITOR_12);
        for (int i = 0; ok && i < RAM_CHOICES; i++) {
            if (ram_sizes[model][i] == ram_mb) {
                settings.model = model;
                settings.ram_mb = ram_mb;
                settings.monitor = monitor;
                settings_save();
                emu_restart();
                break;
            }
        }
        return true;
    }
    case 'n':
        mac_interrupt_switch();
        return true;
    default:
        return false;
    }
}

/* ---- The machine ---- */

#if CONFIG_EMU_WEB
/* web/macfiles.js: StuffIt, Compact Pro, BinHex and MacBinary files dropped
 * on the web page become HFS disk images in the browser */
extern const char macfiles_js_start[] asm("_binary_macfiles_js_start");
extern const char macfiles_js_end[] asm("_binary_macfiles_js_end");
#endif

static const emu_machine_t machine = {
    .name = "Macintosh",
    .short_name = "Mac",
    .view_width = 800,          /* 640 x 480 (or 512 x 384) at 4:3: 960 x 720 on the Tab5 */
    .scale = EMU_SCALE_SMOOTH,
    .reserve_memory = reserve_memory,
    .start = start,
    .reset = mac_reset,
    .run_frame = mac_run_frame,
    .halted = halted,
    .screen_mode = screen_mode,
    .screen_signature = mac_screen_signature,
    .render_line = mac_render_line_rgb565,
    .audio_hz = MAC_AUDIO_HZ,
    .audio_enable = mac_audio_enable,
    .audio_render = mac_audio_render,
    .audio_pending = mac_audio_pending,
    .hid_key = hid_key,
    .hid_mouse = hid_mouse,
    .touchpad = hid_mouse,
    .choices = choices,
    .choice_count = CHOICES,
    .choice_names = choice_names,
    .disks = &disks,
#if CONFIG_EMU_WEB
    .web_script = macfiles_js_start,
    .web_script_end = macfiles_js_end,
#endif
    .status = status,
    .console_info = console_info,
    .console_command = console_command,
    .typing = mac_typing,
    .every_second = every_second,
};

void app_main(void)
{
    emu_run(&machine);
}
