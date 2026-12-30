/*
 * The Macintosh LC and II: reset, the frame loop with its event scheduler,
 * interrupts, the CPU's hooks; the machines themselves in lc.c and ii.c.
 *
 * Time is counted in CPU cycles. The CPU runs until the next scheduled
 * event (VIA timers, Egret or the ADB transceiver, the sound FIFO) or the
 * next frame landmark (vertical blanking, the end of the frame).
 *
 * Interrupts: VIA1 on level 1; the LC's pseudo-VIA or the II's VIA2 (slots,
 * sound) on 2; the SCC on 4; the interrupt switch on 7; the highest wins.
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "m68k.h"
#include "mac_internal.h"
#include "emudbg.h"

mac_machine_t mac;

static bool s_reset_pending;

/* Musashi's timings are the 68020's cache case on a 32-bit bus. Each of
 * its cycles counts as mac.cpu_scale / 256 cycles of the machine's time:
 *   - LC (16 MHz 68020, 16-bit bus): 512 (2.00x, Speedometer ~2.5)
 *   - Mac II (15.67 MHz 68020, 32-bit bus): 352 (1.375x, Speedometer ~3.7)
 */
#define CPU_SCALE_LC    512
#define CPU_SCALE_II    352

static inline uint64_t cpu_to_time(uint64_t cycles)
{
    return cycles * (uint64_t)mac.cpu_scale / 256;
}

uint64_t mac_now(void)
{
    return mac.cpu_running ? mac.now + cpu_to_time(m68k_cycles_run()) : mac.now;
}

void mac_schedule(int event, uint64_t when)
{
    mac.events[event] = when;
    /* Sooner than the CPU was going to stop: stop it there */
    if (mac.cpu_running && when < mac.now + mac.slice) {
        m68k_end_timeslice();
    }
}

void mac_update_irq(void)
{
    int level = mac.nmi ? 7 : mac.scc_irq ? 4 : mac.irq2 ? 2 : mac.irq1 ? 1 : 0;
    m68k_set_irq(level);
}

void mac_restart(void)
{
    s_reset_pending = true;
    if (mac.cpu_running) {
        m68k_end_timeslice();
    }
}

void mac_power_off(void)
{
    if (!mac.halted) {
        MAC_LOGI("the Mac switched itself off");
    }
    mac.halted = true;
    if (mac.cpu_running) {
        m68k_end_timeslice();
    }
}

mac_model_t mac_model(void)
{
    return mac.model;
}

/* The sound chip's interrupt: the LC's pseudo-VIA, the II's VIA2 CB1 (low) */
void asc_irq_changed(bool active)
{
    if (mac.model == MAC_MODEL_LC) {
        pvia_asc_irq(active);
    } else {
        via_cb1(&via2, !active);
    }
}

#ifndef ESP_PLATFORM
void io_log(uint32_t a, bool write, uint8_t v)
{
    static int64_t mask = -1;
    if (mask < 0) {
        mask = getenv("MAC_IO") ? strtoll(getenv("MAC_IO"), NULL, 16) : 0;
    }
    if (mask && (mask == 1 || (mask >> ((a >> 13) & 0x3F) & 1))) {
        printf("io f%u pc %08x %s %08x %02x\n", (unsigned)mac.frames, m68k_get_reg(NULL, M68K_REG_PPC),
               write ? "W" : "R", (unsigned)a, (unsigned)v);
    }
}
#endif

/* ---- Musashi hooks ---- */

static int int_ack(int level)
{
    (void)level;
    return M68K_INT_ACK_AUTOVECTOR;
}

/* Native calls from the replacement disk driver: ILLEGAL ($4AFC) followed
 * by a function word, only inside the driver in the ROM (at its 24-bit
 * address, or the II's anywhere at $4xxxxxxx in 32-bit mode)
 */
#define NATIVE_OPCODE   0x4AFC

int m68k_host_illegal(int opcode)
{
    if (opcode != NATIVE_OPCODE) {
        return 0;
    }
    uint32_t pc = m68k_get_reg(NULL, M68K_REG_PC);
    uint32_t at = pc - 2;
    bool in_rom = (at & 0xF00000) == mac.rom_mac_base ||
                  (mac.model == MAC_MODEL_II && (at & 0xF0000000) == 0x40000000) ||
                  (mac.overlay && (at & 0xFFFFFF) < mac.rom_size);
    uint32_t offset = at & mac.rom_mask;
    if (!in_rom || offset < mac.driver_start || offset >= mac.driver_end) {
        return 0;
    }
    uint16_t function = *(const uint16_t *)(mac.rom + ((offset + 2) & mac.rom_mask));
    m68k_set_reg(M68K_REG_PC, pc + 2);
    int result = sony_native(function);
    m68k_set_reg(M68K_REG_D0, (uint32_t)result);
    return 1;
}

void m68k_host_halted(void)
{
    if (!mac.halted) {
        mac.halted = true;
        MAC_LOGW("CPU halted (double bus/address fault) at PC $%08lx",
                 (unsigned long)m68k_get_reg(NULL, M68K_REG_PPC));
    }
}

void m68k_host_exception(unsigned int vector)
{
#ifndef ESP_PLATFORM
    /* Host build: bus and address errors, line F */
    static int logged;
    if ((vector == 2 || vector == 3 || vector == 11) && logged < 16) {
        logged++;
        uint32_t ppc = m68k_get_reg(NULL, M68K_REG_PPC);
        MAC_LOGW("%s, PC $%08lx (opcode $%04x $%04x)", vector == 2 ? "bus error" : vector == 3 ? "address error" : "line F",
                 (unsigned long)ppc, mac_peek16(ppc), mac_peek16(ppc + 2));
    }
#else
    (void)vector;
#endif
}

/* ---- Running ---- */

static void fire_events(void)
{
    for (int ev = 0; ev < EV_COUNT; ev++) {
        if (mac.events[ev] > mac.now) {
            continue;
        }
        switch (ev) {
        case EV_VIA1_T1:
        case EV_VIA1_T2:
            via_timer_event(&via1, ev);
            break;
        case EV_VIA2_T1:
        case EV_VIA2_T2:
            via_timer_event(&via2, ev);
            break;
        case EV_ADB:
            mac.events[ev] = EV_NEVER;
            adbx_event();
            break;
        case EV_EGRET:
            mac.events[ev] = EV_NEVER;
            egret_event();
            break;
        case EV_ASC:
            mac.events[ev] = EV_NEVER;
            asc_event();
            break;
        }
    }
}

static void run_until(uint64_t target)
{
    while (mac.now < target) {
        if (mac.halted || s_reset_pending) {
            mac.now = target;
            break;
        }
        uint64_t next = target;
        for (int ev = 0; ev < EV_COUNT; ev++) {
            if (mac.events[ev] < next) {
                next = mac.events[ev];
            }
        }
        if (next > mac.now) {
            mac.slice = (int)(next - mac.now);
            int cycles = (int)(((uint64_t)mac.slice * 256 + (uint64_t)mac.cpu_scale - 1) / (uint64_t)mac.cpu_scale);
            mac.cpu_running = true;
            int ran = m68k_execute(cycles);
            mac.cpu_running = false;
            mac.now += cpu_to_time(ran > 0 ? ran : 1);
        }
        fire_events();
    }
}

void mac_run_frame(void)
{
    if (s_reset_pending) {
        mac_reset();
    }
    mouse_frame();
    mac.ops->frame_start();
    mac.ops->vbl(false);
    run_until(mac.frame_start + (uint64_t)VBL_LINE * LINE_CYCLES);
    mac.ops->vbl(true);
    run_until(mac.frame_start + FRAME_CYCLES);

    asc_frame_end();
    sony_frame();
    mac.frame_start += FRAME_CYCLES;
    mac.frames++;
    if (mac.pram_dirty) {
        mac.pram_dirty = false;
        if (mac.pram_changed) {
            mac.pram_changed();
        }
    }
}

void mac_interrupt_switch(void)
{
    mac.nmi = true;
    mac_update_irq();
    mac.nmi = false;        /* the CPU latches level 7 at the next instruction */
}

void mac_reset(void)
{
    s_reset_pending = false;
    for (int ev = 0; ev < EV_COUNT; ev++) {
        mac.events[ev] = EV_NEVER;
    }
    mac.frame_start = mac.now;
    mac.halted = false;
    mac.irq1 = mac.irq2 = mac.scc_irq = mac.nmi = false;
    memset(mac.ram, 0, mac.ram_size);
    memset(mac.vram, 0, mac.vram_size);

    mac.ops->reset();
    adb_reset();
    input_reset();
    scc_reset();
    swim_reset();
    scsi_reset();
    sony_reset();
    mac_update_irq();
    m68k_pulse_reset();
}

/* ---- Screen: the machine's ---- */

void mac_screen_size(int *width, int *height)
{
    mac.ops->screen_size(width, height);
}

int mac_screen_depth(void)
{
    return mac.ops->screen_depth();
}

int mac_screen_colours(uint32_t *rgb, int max)
{
    int depth = mac.ops ? mac.ops->screen_depth() : 0;
    if (depth < 1 || depth > 8 || max < 2) {
        return 0;
    }
    int values = 1 << depth, count = values < max ? values : max;
    int step = count < values ? (values - 1) / (count - 1) : 1;
    for (int i = 0; i < count; i++) {
        rgb[i] = mac.ops->screen_colour(i * step);
    }
    return count;
}

void mac_get_chips(mac_chips_status_t *status)
{
    memset(status, 0, sizeof(*status));
    if (mac.ops == NULL) {
        return;
    }
    status->overlay = mac.overlay;
    status->mode24 = mac.addr_mask == 0x00FFFFFF;
    status->rom_checksum = ((uint32_t)*(const uint16_t *)mac.rom << 16) | *(const uint16_t *)(mac.rom + 2);
    status->via1_enabled = via1.ier & 0x7F;
    if (mac.model == MAC_MODEL_LC) {
        uint8_t enables;
        pvia_status(&status->ram_config, &status->slots_enabled, &enables);
        status->via2_enabled = enables;
        egret_status(status);
        status->time = egret_mac_time();
    } else {
        status->ram_config = ii_ram_bits();
        status->via2_enabled = via2.ier & 0x7F;
        status->clock_offset = rtc_offset();
        status->time = rtc_time();
    }
    status->scc_interrupts = scc_interrupts_enabled();
    status->button = mouse_button();
    /* Low memory Mouse: a Point, v then h */
    if (!mac.overlay) {
        status->pointer_y = (int16_t)mac_peek16(LM_MOUSE);
        status->pointer_x = (int16_t)mac_peek16(LM_MOUSE + 2);
    }
    mac.ops->screen_layout(&status->video_offset, &status->video_stride);
    asc_status(status);
}

void mac_render_line_rgb565(int y, uint16_t *dst)
{
    mac.ops->render_line(y, dst);
}

uint32_t mac_screen_signature(void)
{
    static uint32_t signature = 1;
    if (mac.ops && mac.ops->screen_changed()) {
        signature++;
    }
    return signature;
}

/* ---- The debugger (emudbg.h) ---- */

static uint8_t dbg_peek(void *ctx, uint32_t a)
{
    (void)ctx;
    return mac_peek8(a);
}

static void dbg_poke(void *ctx, uint32_t a, uint8_t v)
{
    (void)ctx;
    mac_poke8(a, v);
}

static emudbg_cpu_t s_dbg_cpus[] = {
    { .name = "68020", .arch = &emudbg_arch_68000, .peek = dbg_peek, .poke = dbg_poke },
};

static void dbg_where(char *buf, size_t len)
{
    snprintf(buf, len, "frame %lu, cycle %lu", (unsigned long)mac.frames, (unsigned long)(mac.now - mac.frame_start));
}

static void dbg_screen(int *width, int *height)
{
    mac_screen_size(width, height);
}

static emudbg_machine_t s_dbg = {
    .name = "Macintosh",
    .cpus = s_dbg_cpus,
    .cpu_count = 1,
    .where = dbg_where,
    .reset = mac_reset,
    .screen = dbg_screen,
    .render_line = mac_render_line_rgb565,
};

static bool ram_size_ok(mac_model_t model, uint32_t ram)
{
    uint32_t mb = ram / MB;
    if (ram % MB) {
        return false;
    }
    if (model == MAC_MODEL_LC) {
        return mb == 2 || mb == 4 || mb == 6 || mb == 10;
    }
    return mb == 2 || mb == 4 || mb == 8;
}

bool mac_init(const mac_config_t *config)
{
    memset(&mac, 0, sizeof(mac));
    const char *name = mac_rom_identify(config->rom, config->rom_size, &mac.model);
    if (name == NULL || config->rom_copy == NULL) {
        MAC_LOGW("not a ROM this emulator knows (checksum %02x%02x%02x%02x)",
                 config->rom[0], config->rom[1], config->rom[2], config->rom[3]);
        return false;
    }
    if (!ram_size_ok(mac.model, config->ram_size)) {
        MAC_LOGW("RAM size %lu MB: the %s takes %s", (unsigned long)(config->ram_size / MB), name,
                 mac.model == MAC_MODEL_LC ? "2, 4, 6 or 10 MB" : "2, 4 or 8 MB");
        return false;
    }
    if (config->vram == NULL) {
        return false;
    }
    if (mac.model == MAC_MODEL_II && (config->card_rom == NULL || config->card_rom_size != MAC_CARD_ROM_SIZE)) {
        MAC_LOGW("the Mac II needs the Display Card 8*24's ROM (341-0868, 32 KB)");
        return false;
    }
    mac.ops = mac.model == MAC_MODEL_LC ? &lc_ops : &ii_ops;
    mac.ram = config->ram;
    mac.ram_size = config->ram_size;
    mac.vram = config->vram;
    mac.rom = config->rom_copy;
    mac.rom_size = config->rom_size;
    mac.rom_mask = config->rom_size - 1;
    mac.monitor = config->monitor;
    mac.card_rom = config->card_rom;
    mac.card_rom_size = config->card_rom_size;
    mac.pram = config->pram;
    if (mac.pram[0x10] != 0xA8) {
        mac_pram_defaults(mac.pram, mac.model);
        mac.pram_dirty = true;
    }
    mac_pram_monitor(mac.pram, mac.model, config->monitor);
    mac.pram_changed = config->pram_changed;
    mac.disk_ejected = config->disk_ejected;
    mac.localtalk_tx = config->localtalk_tx;
    mac.net_send = config->net_send;
    memcpy(mac.net_mac, config->net_mac, 6);
    mac.pmmu = (mac.model == MAC_MODEL_II) && config->pmmu;
    mac.cpu_scale = (mac.model == MAC_MODEL_II) ? CPU_SCALE_II : CPU_SCALE_LC;

    if (mac.model == MAC_MODEL_LC) {
        lc_init();
    } else {
        ii_init();
    }
    if (!rom_prepare(config->rom, config->rom_size)) {
        return false;
    }
    MAC_LOGI("%s, %lu MB RAM%s", name, (unsigned long)(mac.ram_size / MB), mac.pmmu ? ", 68851 PMMU" : "");

    m68k_init();
    m68k_set_cpu_type(M68K_CPU_TYPE_68020);
    m68k_set_fpu(mac.model == MAC_MODEL_II);       /* the II's 68881 */
    m68k_set_pmmu(mac.pmmu);                       /* the II's optional 68851 PMMU */
    if (config->opcode_tables != NULL) {
        m68k_use_table_copies(config->opcode_tables);
    }
    m68k_set_int_ack_callback(int_ack);
    mac_reset();
    s_dbg.name = name;
    emudbg_set_machine(&s_dbg);
    return true;
}

void mac_get_status(mac_status_t *status)
{
    status->frames = mac.frames;
    status->pc = m68k_get_reg(NULL, M68K_REG_PC);
    status->sr = m68k_get_reg(NULL, M68K_REG_SR);
    status->ticks = mac.overlay ? 0 : mac_peek32(LM_TICKS);
    status->halted = mac.halted;
}
