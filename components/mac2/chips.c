/*
 * The chips the emulation only has to keep the ROM and system happy (from
 * ../esp32mac):
 *
 *   SCC 85C30  registers and status, no serial data and no interrupts
 *   SWIM       in its IWM mode: mode and status registers; the disk driver
 *              is replaced, so no drive is ever read through it
 *   SCSI 5380  an empty bus: arbitration works, selection finds no device
 */
#include <string.h>
#include "mac_internal.h"

/* ---- SCC at $F04000: A1 = channel A, A2 = data ---- */

#define LT_FRAME_MAX 608

static struct {
    uint8_t pointer;
    uint8_t wr[2][16];
    uint8_t lt_tx[LT_FRAME_MAX];
    int lt_tx_len;
    uint8_t lt_rx[LT_FRAME_MAX];
    int lt_rx_len, lt_rx_pos;
    bool lt_rx_eof;
} scc;

static bool scc_is_sdlc(int ch)
{
    return ch == 0 && (scc.wr[0][4] & 0x30) == 0x20;
}

void mac_localtalk_receive(const uint8_t *frame, int len)
{
    if (!frame || len < 3 || len > LT_FRAME_MAX || scc.lt_rx_pos < scc.lt_rx_len) {
        return;
    }
    memcpy(scc.lt_rx, frame, (size_t)len);
    scc.lt_rx_len = len;
    scc.lt_rx_pos = 0;
    scc.lt_rx_eof = false;
}

static void scc_lt_flush_tx(void)
{
    if (scc.lt_tx_len >= 3 && mac.localtalk_tx) {
        mac.localtalk_tx(scc.lt_tx, scc.lt_tx_len);
    }
    scc.lt_tx_len = 0;
}

void scc_reset(void)
{
    memset(&scc, 0, sizeof(scc));
}

bool scc_interrupts_enabled(void)
{
    return (scc.wr[0][9] & 0x08) != 0;      /* MIE */
}

uint8_t scc_read(uint32_t address)
{
    int ch = (address >> 1) & 1;            /* 1 = A, 0 = B (Printer / LocalTalk) */
    if (address & 4) {
        if (scc_is_sdlc(ch) && scc.lt_rx_pos < scc.lt_rx_len) {
            uint8_t b = scc.lt_rx[scc.lt_rx_pos++];
            scc.lt_rx_eof = (scc.lt_rx_pos >= scc.lt_rx_len);
            return b;
        }
        return 0;
    }
    uint8_t reg = scc.pointer;
    scc.pointer = 0;
    switch (reg) {
    case 0:
        return (uint8_t)(0x04 | 0x08 | 0x20 | 0x40 | (scc_is_sdlc(ch) && scc.lt_rx_pos < scc.lt_rx_len ? 0x01 : 0x00));
    case 1:
        return (uint8_t)(0x01 | 0x06 | (scc_is_sdlc(ch) && scc.lt_rx_eof ? 0x80 : 0x00));
    case 2:
        return scc.wr[0][2];                /* vector (shared register) */
    case 3:
        return 0;                           /* no interrupts pending */
    case 8:
        if (scc_is_sdlc(ch) && scc.lt_rx_pos < scc.lt_rx_len) {
            uint8_t b = scc.lt_rx[scc.lt_rx_pos++];
            scc.lt_rx_eof = (scc.lt_rx_pos >= scc.lt_rx_len);
            return b;
        }
        return 0;
    case 12: case 13:
        return scc.wr[ch][reg];
    case 15:
        return scc.wr[ch][15] & 0xFA;
    default:
        return 0;
    }
}

void scc_write(uint32_t address, uint8_t v)
{
    int ch = (address >> 1) & 1;
    if (address & 4) {
        if (scc_is_sdlc(ch) && scc.lt_tx_len < LT_FRAME_MAX) {
            scc.lt_tx[scc.lt_tx_len++] = v;
        }
        return;
    }
    uint8_t reg = scc.pointer;
    scc.pointer = 0;
    if (reg == 0) {
        uint8_t cmd = (v >> 3) & 7;
        uint8_t crc_cmd = (v >> 6) & 3;
        scc.pointer = v & 7;
        if (cmd == 1) {
            scc.pointer |= 8;               /* point high */
        } else if (cmd == 6 && ch == 0) {
            scc.lt_rx_eof = false;
        }
        if (crc_cmd == 3 && scc_is_sdlc(ch)) {
            scc_lt_flush_tx();
        }
        return;
    }
    if (reg == 8) {
        if (scc_is_sdlc(ch) && scc.lt_tx_len < LT_FRAME_MAX) {
            scc.lt_tx[scc.lt_tx_len++] = v;
        }
        return;
    }
    if (reg == 5 && ch == 0 && (scc.wr[0][5] & 0x08) && !(v & 0x08)) {
        scc_lt_flush_tx();
    }
    if (reg == 2 || reg == 9) {
        /* Shared between the channels */
        scc.wr[0][reg] = scc.wr[1][reg] = v;
        if (reg == 9 && (v & 0xC0) == 0xC0) {
            /* Hardware reset */
            uint8_t wr9 = v & ~0xC0;
            memset(scc.wr, 0, sizeof(scc.wr));
            scc.wr[0][9] = scc.wr[1][9] = wr9;
        }
        return;
    }
    scc.wr[ch][reg] = v;
}

/* ---- SWIM at $F16000 + n * $200, IWM mode: even n = line off, odd = on ---- */

#define IWM_MOTOR   0x10

static struct {
    uint8_t lines;
    uint8_t mode;
    uint8_t status;
} iwm;

void swim_reset(void)
{
    memset(&iwm, 0, sizeof(iwm));
}

uint8_t swim_access(uint32_t address, bool write, uint8_t value)
{
    int n = (address >> 9) & 0xF;
    uint8_t result = 0;
    if (n == 0x0E && !write) {
        /* Q7 low access reads the register Q6/Q7 select now */
        switch ((iwm.lines >> 6) & 3) {
        case 1:     /* Q6 high: status */
            result = iwm.status;
            break;
        case 2:     /* Q7 high: handshake */
            result = 0x80;
            break;
        default:    /* data: no disk turning */
            break;
        }
    }
    if (n == 0x0F && write && !(iwm.lines & IWM_MOTOR)) {
        /* Q7 high access with the drive off writes the mode register */
        iwm.mode = value;
        iwm.status = (iwm.status & 0xE0) | (value & 0x1F);
    }
    uint8_t line = 1 << (n >> 1);
    if (n & 1) {
        iwm.lines |= line;
    } else {
        iwm.lines &= ~line;
    }
    if (line == IWM_MOTOR) {
        iwm.status = (n & 1) ? iwm.status | 0x20 : iwm.status & ~0x20;
    }
    return result;
}

/* ---- SCSI at $F10000: register n at + n * $10, the even byte ---- */

enum { CDR, ICR, MR, TCR, CSR, BSR, IDR, RST };
#define ICR_RST     0x80
#define ICR_AIP     0x40
#define ICR_LA      0x20
#define ICR_SEL     0x04
#define MR_ARB      0x01

static struct {
    uint8_t rd[8];
    uint8_t wr[8];
} scsi;

void scsi_reset(void)
{
    memset(&scsi, 0, sizeof(scsi));
}

static void scsi_update(void)
{
    if (scsi.wr[ICR] & ICR_RST) {
        memset(scsi.rd, 0, sizeof(scsi.rd));
        scsi.rd[ICR] = ICR_RST;
        scsi.rd[CSR] = 0x80;
        scsi.rd[BSR] = 0x10;
        return;
    }
    scsi.rd[ICR] = scsi.wr[ICR] & ~(ICR_AIP | ICR_LA);
    scsi.rd[CSR] &= ~0x80;
    if ((scsi.wr[MR] & MR_ARB) && (scsi.wr[CDR] & 0x80)) {
        /* Arbitration in progress, not lost, nobody else on the bus */
        scsi.rd[ICR] |= ICR_AIP;
        scsi.rd[CDR] = 0;
    }
    if (scsi.wr[ICR] & ICR_SEL) {
        scsi.rd[CSR] |= 0x02;
        scsi.rd[BSR] = 0x10;
    } else {
        scsi.rd[CSR] &= ~0x02;
    }
    scsi.rd[MR] = scsi.wr[MR];
    scsi.rd[TCR] = scsi.wr[TCR];
}

uint8_t scsi_read(uint32_t address)
{
    if (address & 1) {
        return 0;
    }
    return scsi.rd[(address >> 4) & 7];
}

void scsi_write(uint32_t address, uint8_t v)
{
    if (address & 1) {
        return;
    }
    scsi.wr[(address >> 4) & 7] = v;
    scsi_update();
}

/* ---- NuBus Ethernet card (DP8390/NS8390 in slot $A, backed by usernet) ----
 *   $000000-$003FFF / $0D0000-$0D3FFF  16 KB shared packet RAM (pages $00-$3F)
 *   $0E0000-$0E003F                    DP8390 registers (reg << 2)
 *   $0F0000-$0F0017                    6-byte Ethernet MAC PROM
 */
#ifndef ESP_PLATFORM
#include <stdlib.h>

#define NB_ETH_MEM_SIZE     16384u
enum { DP_CR_STP = 0x01, DP_CR_STA = 0x02, DP_CR_TXP = 0x04 };
enum { DP_ISR_PRX = 0x01, DP_ISR_PTX = 0x02, DP_ISR_RDC = 0x40, DP_ISR_RST = 0x80 };
enum { DP_RCR_AB = 0x04, DP_RCR_AM = 0x08, DP_RCR_PRO = 0x10, DP_RCR_MON = 0x20 };

static struct {
    bool fitted;
    uint8_t mac[6];
    uint8_t cr, isr, imr, dcr, tcr, rcr, tsr, rsr, ncr;
    uint8_t pstart, pstop, bnry, tpsr, curr;
    uint16_t tbcr, rsar, rbcr, crda;
    uint8_t par[6], mar[8], cntr[3];
    uint8_t *mem;
    uint32_t sent, received;
} nb_eth;

static void nb_eth_irq(void)
{
    if (nb_eth.fitted && mac.model == MAC_MODEL_II) {
        ii_slot_irq(10, (nb_eth.isr & nb_eth.imr & 0x7F) != 0);
    }
}

void nubus_eth_reset(void)
{
    nb_eth.fitted = (mac.model == MAC_MODEL_II && mac.net_send != NULL);
    if (!nb_eth.fitted) {
        return;
    }
    static const uint8_t def_mac[6] = { 0x52, 0x54, 0x00, 0x12, 0x34, 0x57 };
    bool zero = true;
    for (int i = 0; i < 6; i++) {
        if (mac.net_mac[i]) zero = false;
    }
    memcpy(nb_eth.mac, zero ? def_mac : mac.net_mac, 6);
    if (!nb_eth.mem) {
        nb_eth.mem = calloc(1, NB_ETH_MEM_SIZE);
        if (!nb_eth.mem) {
            nb_eth.fitted = false;
            return;
        }
    } else {
        memset(nb_eth.mem, 0, NB_ETH_MEM_SIZE);
    }
    nb_eth.cr = 0x21;
    nb_eth.isr = DP_ISR_RST;
    nb_eth.imr = nb_eth.dcr = nb_eth.tcr = nb_eth.rcr = nb_eth.tsr = nb_eth.rsr = nb_eth.ncr = 0;
    nb_eth.pstart = nb_eth.pstop = nb_eth.bnry = nb_eth.tpsr = nb_eth.curr = 0;
    nb_eth.tbcr = nb_eth.rsar = nb_eth.rbcr = nb_eth.crda = 0;
    memcpy(nb_eth.par, nb_eth.mac, 6);
    memset(nb_eth.mar, 0, sizeof(nb_eth.mar));
    memset(nb_eth.cntr, 0, sizeof(nb_eth.cntr));
    nb_eth_irq();
}

static bool nb_ring_valid(void)
{
    return nb_eth.pstop <= (NB_ETH_MEM_SIZE / 256u) && nb_eth.pstart < nb_eth.pstop;
}

static bool nb_accepted(const uint8_t *dst)
{
    if (nb_eth.rcr & DP_RCR_PRO) return true;
    if (dst[0] & 1) {
        static const uint8_t bcast[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
        if (memcmp(dst, bcast, 6) == 0) return (nb_eth.rcr & DP_RCR_AB) != 0;
        if (!(nb_eth.rcr & DP_RCR_AM)) return false;
        uint32_t crc = 0xFFFFFFFFu;
        for (int i = 0; i < 6; i++) {
            uint8_t b = dst[i];
            for (int k = 0; k < 8; k++, b >>= 1) {
                bool top = ((crc >> 31) ^ (b & 1)) != 0;
                crc <<= 1;
                if (top) crc ^= 0x04C11DB7u;
            }
        }
        int idx = (int)(crc >> 26);
        return ((nb_eth.mar[idx >> 3] >> (idx & 7)) & 1) != 0;
    }
    return memcmp(dst, nb_eth.par, 6) == 0;
}

int mac_net_receive(const uint8_t *frame, int len)
{
    if (!nb_eth.fitted || !nb_eth.mem || (nb_eth.cr & DP_CR_STP) || !(nb_eth.cr & DP_CR_STA) ||
        (nb_eth.rcr & DP_RCR_MON) || !nb_ring_valid() || len < 6 || len > 1514) {
        return 1;
    }
    if (!nb_accepted(frame)) return 1;
    int n = len < 60 ? 60 : len;
    int total = n + 4, pages = (total + 255) / 256;
    int ring = nb_eth.pstop - nb_eth.pstart;
    int used = (nb_eth.curr - nb_eth.bnry + ring) % ring;
    if (pages >= ring - used) return 0;
    uint8_t status = (uint8_t)(0x01 | ((frame[0] & 1) ? 0x20 : 0));
    int next = nb_eth.curr + pages;
    if (next >= nb_eth.pstop) next -= ring;
    uint16_t a = (uint16_t)(nb_eth.curr << 8);
    uint8_t hdr[4] = { status, (uint8_t)next, (uint8_t)total, (uint8_t)(total >> 8) };
    for (int i = 0; i < total; i++) {
        nb_eth.mem[a & (NB_ETH_MEM_SIZE - 1)] = i < 4 ? hdr[i] : i - 4 < len ? frame[i - 4] : 0;
        if (++a >= (uint16_t)(nb_eth.pstop << 8)) a = (uint16_t)(nb_eth.pstart << 8);
    }
    nb_eth.curr = (uint8_t)next;
    nb_eth.rsr = status;
    nb_eth.isr |= DP_ISR_PRX;
    nb_eth.received++;
    nb_eth_irq();
    return 1;
}

static void nb_eth_transmit(void)
{
    uint8_t frame[1514];
    int len = nb_eth.tbcr > sizeof(frame) ? (int)sizeof(frame) : nb_eth.tbcr;
    for (int i = 0; i < len; i++) {
        frame[i] = nb_eth.mem[((uint32_t)(nb_eth.tpsr << 8) + (uint32_t)i) & (NB_ETH_MEM_SIZE - 1)];
    }
    if (nb_eth.tcr & 0x06) {
        mac_net_receive(frame, len);
    } else if (len >= 14 && mac.net_send) {
        mac.net_send(frame, len);
        nb_eth.sent++;
    }
    nb_eth.tsr = 0x01;
    nb_eth.ncr = 0;
    nb_eth.cr &= (uint8_t)~DP_CR_TXP;
    nb_eth.isr |= DP_ISR_PTX;
    nb_eth_irq();
}

uint8_t nubus_eth_read8(uint32_t offset)
{
    if (!nb_eth.fitted || !nb_eth.mem) return 0;
    if (offset < NB_ETH_MEM_SIZE) return nb_eth.mem[offset];
    if (offset >= 0x0D0000 && offset < 0x0D0000 + NB_ETH_MEM_SIZE) return nb_eth.mem[offset - 0x0D0000];
    if (offset >= 0x0F0000 && offset < 0x0F0018) return nb_eth.mac[(offset - 0x0F0000) >> 2];
    if (offset >= 0x0E0000 && offset < 0x0E0040) {
        int r = (int)((offset >> 2) & 0x0F);
        if (r == 0) return nb_eth.cr;
        int page = nb_eth.cr >> 6;
        if (page == 0) {
            switch (r) {
            case 0x03: return nb_eth.bnry;
            case 0x04: return nb_eth.tsr;
            case 0x05: return nb_eth.ncr;
            case 0x07: return nb_eth.isr;
            case 0x08: return (uint8_t)nb_eth.crda;
            case 0x09: return (uint8_t)(nb_eth.crda >> 8);
            case 0x0C: return nb_eth.rsr;
            case 0x0D: case 0x0E: case 0x0F: return nb_eth.cntr[r - 0x0D];
            default: return 0;
            }
        }
        if (page == 1) return r <= 6 ? nb_eth.par[r - 1] : r == 7 ? nb_eth.curr : nb_eth.mar[r - 8];
        if (page == 2) {
            switch (r) {
            case 0x01: return nb_eth.pstart;
            case 0x02: return nb_eth.pstop;
            case 0x04: return nb_eth.tpsr;
            case 0x0C: return (uint8_t)(nb_eth.rcr | 0xC0);
            case 0x0D: return (uint8_t)(nb_eth.tcr | 0xE0);
            case 0x0E: return (uint8_t)(nb_eth.dcr | 0x80);
            case 0x0F: return (uint8_t)(nb_eth.imr | 0x80);
            default: return 0;
            }
        }
    }
    return 0;
}

void nubus_eth_write8(uint32_t offset, uint8_t v)
{
    if (!nb_eth.fitted || !nb_eth.mem) return;
    if (offset < NB_ETH_MEM_SIZE) { nb_eth.mem[offset] = v; return; }
    if (offset >= 0x0D0000 && offset < 0x0D0000 + NB_ETH_MEM_SIZE) { nb_eth.mem[offset - 0x0D0000] = v; return; }
    if (offset >= 0x0E0000 && offset < 0x0E0040) {
        int r = (int)((offset >> 2) & 0x0F);
        if (r == 0) {
            if (v & DP_CR_STP) { nb_eth.cr = (uint8_t)((nb_eth.cr & ~DP_CR_STA) | DP_CR_STP); nb_eth.isr |= DP_ISR_RST; }
            else if (v & DP_CR_STA) { nb_eth.cr = (uint8_t)((nb_eth.cr & ~DP_CR_STP) | DP_CR_STA); nb_eth.isr &= (uint8_t)~DP_ISR_RST; }
            nb_eth.cr = (uint8_t)((nb_eth.cr & (DP_CR_STP | DP_CR_STA | DP_CR_TXP)) | (v & 0xF8));
            if ((v & DP_CR_TXP) && (nb_eth.cr & DP_CR_STA)) { nb_eth.cr |= DP_CR_TXP; nb_eth_transmit(); }
            nb_eth_irq();
            return;
        }
        int page = nb_eth.cr >> 6;
        if (page == 0) {
            switch (r) {
            case 0x01: nb_eth.pstart = v; break;
            case 0x02: nb_eth.pstop = v; break;
            case 0x03: nb_eth.bnry = v; break;
            case 0x04: nb_eth.tpsr = v; break;
            case 0x05: nb_eth.tbcr = (uint16_t)((nb_eth.tbcr & 0xFF00) | v); break;
            case 0x06: nb_eth.tbcr = (uint16_t)((nb_eth.tbcr & 0x00FF) | (uint16_t)v << 8); break;
            case 0x07: nb_eth.isr &= (uint8_t)~(v & 0x7F); nb_eth_irq(); break;
            case 0x08: nb_eth.rsar = (uint16_t)((nb_eth.rsar & 0xFF00) | v); nb_eth.crda = nb_eth.rsar; break;
            case 0x09: nb_eth.rsar = (uint16_t)((nb_eth.rsar & 0x00FF) | (uint16_t)v << 8); nb_eth.crda = nb_eth.rsar; break;
            case 0x0A: nb_eth.rbcr = (uint16_t)((nb_eth.rbcr & 0xFF00) | v); break;
            case 0x0B: nb_eth.rbcr = (uint16_t)((nb_eth.rbcr & 0x00FF) | (uint16_t)v << 8); break;
            case 0x0C: nb_eth.rcr = v & 0x3F; break;
            case 0x0D: nb_eth.tcr = v & 0x1F; break;
            case 0x0E: nb_eth.dcr = v & 0x7F; break;
            case 0x0F: nb_eth.imr = v & 0x7F; nb_eth_irq(); break;
            }
        } else if (page == 1) {
            if (r <= 6) nb_eth.par[r - 1] = v;
            else if (r == 7) nb_eth.curr = v;
            else nb_eth.mar[r - 8] = v;
        }
    }
}

bool mac_net_fitted(void) { return nb_eth.fitted; }
void mac_net_counts(uint32_t *sent, uint32_t *received) { *sent = nb_eth.sent; *received = nb_eth.received; }

#else
void nubus_eth_reset(void) {}
uint8_t nubus_eth_read8(uint32_t offset) { (void)offset; return 0; }
void nubus_eth_write8(uint32_t offset, uint8_t v) { (void)offset; (void)v; }
bool mac_net_fitted(void) { return false; }
int mac_net_receive(const uint8_t *frame, int len) { (void)frame; (void)len; return 1; }
void mac_net_counts(uint32_t *sent, uint32_t *received) { *sent = *received = 0; }
#endif
