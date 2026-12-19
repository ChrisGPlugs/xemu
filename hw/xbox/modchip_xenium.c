/*
 * Xenium Modchip - https://github.com/Ryzee119/OpenXenium
 *
 * Copyright (c) 2021 Mike Davis
 * Copyright (c) 2021 Ryzee119
 *
 * Updated by EqUiNoX to implement the flash and banking.
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, see <http://www.gnu.org/licenses/>.
 */

/*
 * The device has two parts, kept apart as on the board:
 *  - the CPLD (XeniumCpld): the bank register and the LED/SPI outputs on I/O 0xEE/0xEF, the recovery switch and the
 *    TSOPBOOT latch. It turns a guest window offset into a physical flash address.
 *  - the NOR flash (XeniumNor): one 2 MiB array and the chip's command state. Every bank and every alias of the
 *    window reaches this one array and this one state; nothing is kept per bank.
 *
 * Register-level events (EE/EF writes, bank and LED changes, resets, the TSOP latch) are printed on stdout, where
 * OMOS's xemu tests read them; keep those lines as they are. Per-access detail goes to the xenium_* trace events.
 */

#include "qemu/osdep.h"
#include "qemu/option.h"
#include "qemu/datadir.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/cutils.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "system/system.h"
#include "system/runstate.h"
#include "hw/hw.h"
#include "hw/loader.h"
#include "hw/char/serial.h"
#include "hw/isa/isa.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "qemu/notify.h"
#include "exec/translation-block.h"
#include "exec/target_page.h"
#include "smbus.h"
#include "trace.h"

#define XENIUM_REGISTER_BASE 0xEE
#define XENIUM_REGISTER0 0
#define XENIUM_REGISTER1 1

#define XENIUM_FLASH_MANUF_ID (0x01)
#define XENIUM_FLASH_DEV_ID (0xC4)
#define XENIUM_FLASH_SIZE (2 * 1024 * 1024)
#define XENIUM_MAX_BANK_SIZE (1024 * 1024)
#define MCPX_SIZE (512)
#define MCPX_PAGE_SIZE 4096u  /* unsigned: its negative is an address in the 4 GiB space */

#define ROM_START 0xFF000000
#define ROM_AREA  0x01000000

/* After the last flash write/erase, wait this long with no further activity
 * before persisting the image back to the ROM file. Debouncing coalesces the
 * thousands of byte-program cycles of a bank flash into a single disk write. */
#define XENIUM_FLASH_FLUSH_DELAY_MS 2000

/* The console's own flash (the TSOP), which bank 0 hands the LPC bus to: property "tsop-path". */
#define TSOP_MAX_SIZE (1024 * 1024)

extern MemoryRegion *rom_memory__; //FIXME

/* True when the Xenium modchip is active. Set early by the machine setup (vl.c)
 * so the normal BIOS flash init is skipped, and also on device realize. Gates
 * the NV2A hooks (PRMCIO detection, PCRTC banking) so stock behaviour is used
 * when the modchip is disabled. */
bool xenium_enabled = false;

extern bool modchip_enabled;

typedef struct XeniumBank {
    unsigned int offset;
    unsigned int size;
} XeniumBank_t;

static const XeniumBank_t XeniumBank[11] =
{
    {0, 1 * 1024 * 1024},   //TSOP
    {0x180000, 256 * 1024}, //Bootloader
    {0x100000, 512 * 1024}, //XeniumOS
    {0x000000, 256 * 1024}, //Bank 1 256k
    {0x040000, 256 * 1024}, //Bank 2 256k
    {0x080000, 256 * 1024}, //Bank 3 256k
    {0x0C0000, 256 * 1024}, //Bank 4 256k
    {0x000000, 512 * 1024}, //Bank 1 512k
    {0x080000, 512 * 1024}, //Bank 2 512k
    {0x000000, 1024 * 1024}, //Bank 1 1M
    {0x1C0000, 256 * 1024}, //Recovery + More XeniumOS Data + User settings
};

// Dumped using this script https://gist.github.com/LoveMHz/8c20b0bb7fcd88588a1740657396075c
static const uint8_t XeniumFlashCFI[] = {
    /* 00h */ 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    /* 10h */ 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    /* 20h */ 0x51, 0x51, 0x52, 0x52, 0x59, 0x59, 0x02, 0x02, 0x00, 0x00, 0x40, 0x40, 0x00, 0x00, 0x00, 0x00,
    /* 30h */ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x27, 0x27, 0x36, 0x36, 0x00, 0x00, 0x00, 0x00, 0x03, 0x03,
    /* 40h */ 0x00, 0x00, 0x09, 0x09, 0x00, 0x00, 0x05, 0x05, 0x00, 0x00, 0x04, 0x04, 0x00, 0x00, 0x15, 0x15,
    /* 50h */ 0x02, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x40, 0x40,
    /* 60h */ 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x20, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x80,
    /* 70h */ 0x00, 0x00, 0x1E, 0x1E, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /* 80h */ 0x50, 0x50, 0x52, 0x52, 0x49, 0x49, 0x31, 0x31, 0x33, 0x33, 0x0C, 0x0C, 0x02, 0x02, 0x01, 0x01,
    /* 90h */ 0x01, 0x01, 0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03, 0x03,
    /* A0h */ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    /* B0h */ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0x06,
    /* C0h */ 0x00, 0x00, 0x09, 0x09, 0x00, 0x00, 0x05, 0x05, 0x00, 0x00, 0x04, 0x04, 0x00, 0x00, 0x15, 0x15,
    /* D0h */ 0x02, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x04, 0x04, 0x00, 0x00, 0x00, 0x00, 0x40, 0x40,
    /* E0h */ 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x20, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80, 0x80,
    /* F0h */ 0x00, 0x00, 0x1E, 0x1E, 0x00, 0x00, 0x00, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

/* The observed CFI fields 10h-4Fh (spec 2.5), indexed by field number: the genuine Xenium ICE's AMD AM29LV160MT and the
 * OpenXenium's Spansion S29AL016J. In byte mode field i is read at byte address 2i (odd addresses give the same field:
 * MODEL). Fields outside 10h-4Fh were not observed and read 00 (MODEL), never invented vendor bytes. */
#define XENIUM_CFI_FIELDS 0x80
static const uint8_t xenium_cfi_amd[XENIUM_CFI_FIELDS] = {
    [0x10] = 0x51, 0x52, 0x59, 0x02, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x27, 0x36, 0x00, 0x00, 0x07,
    [0x20] = 0x00, 0x0A, 0x00, 0x01, 0x00, 0x04, 0x00, 0x15, 0x02, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x40,
    [0x30] = 0x00, 0x01, 0x00, 0x20, 0x00, 0x00, 0x00, 0x80, 0x00, 0x1E, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    [0x40] = 0x50, 0x52, 0x49, 0x31, 0x33, 0x08, 0x02, 0x01, 0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
static const uint8_t xenium_cfi_spansion[XENIUM_CFI_FIELDS] = {
    [0x10] = 0x51, 0x52, 0x59, 0x02, 0x00, 0x40, 0x00, 0x00, 0x00, 0x00, 0x00, 0x27, 0x36, 0x00, 0x00, 0x03,
    [0x20] = 0x00, 0x09, 0x00, 0x05, 0x00, 0x04, 0x00, 0x15, 0x02, 0x00, 0x00, 0x00, 0x04, 0x00, 0x00, 0x40,
    [0x30] = 0x00, 0x01, 0x00, 0x20, 0x00, 0x00, 0x00, 0x80, 0x00, 0x1E, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
    [0x40] = 0x50, 0x52, 0x49, 0x31, 0x33, 0x0C, 0x02, 0x01, 0x01, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x03,
};

/* Command cycles: the x8 chip decodes its command addresses on A10..A-1 (data sheet), so only the low 12 bits of the
 * byte address count; the bank and alias bits above never matter. Spec 2.6 says the low 11 bits: both masks accept
 * every observed pair (AAAA/5555, AAA/555, CAAAA/C5555, C0AAA/C0555). */
#define XENIUM_CMD_MASK 0xFFF
#define XENIUM_UNLOCK1 0xAAA
#define XENIUM_UNLOCK2 0x555
#define XENIUM_CFI_ENTRY 0x0AA

/* The erase sectors of the 29LV160 top-boot chip (device 0xC4). Its CFI table above lists the
 * regions bottom-up (16K, 2x8K, 32K, 31x64K) with the top/bottom flag at 4Fh = 3 (top boot),
 * which means the order is reversed: 31 64 KiB sectors from 0, then 32K, 8K, 8K, 16K at the top. */
static void xenium_flash_sector(uint32_t addr, uint32_t *start, uint32_t *size)
{
    if (addr < 0x1F0000) {
        *start = addr & ~0xFFFFu;
        *size = 0x10000;
    } else if (addr < 0x1F8000) {
        *start = 0x1F0000;
        *size = 0x8000;
    } else if (addr < 0x1FA000) {
        *start = 0x1F8000;
        *size = 0x2000;
    } else if (addr < 0x1FC000) {
        *start = 0x1FA000;
        *size = 0x2000;
    } else {
        *start = 0x1FC000;
        *size = 0x4000;
    }
}

/* The 35 erase sectors, numbered from the bottom: 0-30 the 64 KiB ones, 31 the 32 KiB, 32-33 the 8 KiB, 34 the 16 KiB. */
#define XENIUM_SECTORS 35
static unsigned xenium_sector_index(uint32_t addr)
{
    if (addr < 0x1F0000) {
        return addr >> 16;
    }
    return addr < 0x1F8000 ? 31 : addr < 0x1FA000 ? 32 : addr < 0x1FC000 ? 33 : 34;
}

/* The profiles (spec 3.2). XEMU is the device as it was before the profiles, kept as the default so OMOS's existing
 * suites run unchanged; GENUINE_ICE and OPENXENIUM_LEGACY model the measured specimens. NONE (no modchip) is a
 * machine without this device. */
typedef enum {
    XENIUM_PROFILE_XEMU,
    XENIUM_PROFILE_GENUINE_ICE,
    XENIUM_PROFILE_OPENXENIUM_LEGACY,
} XeniumProfile;

static const char *const xenium_profile_name[] = {
    [XENIUM_PROFILE_XEMU] = "xemu",
    [XENIUM_PROFILE_GENUINE_ICE] = "genuine-ice",
    [XENIUM_PROFILE_OPENXENIUM_LEGACY] = "openxenium-legacy",
};

/* The physical sectors whose autoselect protection status was measured (spec 2.7): 0x180000-0x1FFFFF. */
#define XENIUM_MEASURED_START 0x180000

/* At most this many ranges in the cpld-write-deny property. */
#define XENIUM_DENY_MAX 8

typedef enum {
    XENIUM_MEMORY_STATE_NORMAL,
    XENIUM_MEMORY_STATE_CFI,
    XENIUM_MEMORY_STATE_AUTOSELECT,
    XENIUM_MEMORY_STATE_SECTOR_ERASE,
    XENIUM_MEMORY_STATE_WRITE,
    XENIUM_MEMORY_STATE_ERROR,  // a failed erase (fail-sector): status reads, DQ5 set, until F0
} XeniumMemoryState;

static const char *const xenium_mode_name[] = {
    [XENIUM_MEMORY_STATE_NORMAL] = "array",
    [XENIUM_MEMORY_STATE_CFI] = "cfi",
    [XENIUM_MEMORY_STATE_AUTOSELECT] = "autoselect",
    [XENIUM_MEMORY_STATE_SECTOR_ERASE] = "sector-erase",
    [XENIUM_MEMORY_STATE_WRITE] = "program",
    [XENIUM_MEMORY_STATE_ERROR] = "error",
};

/* The CPLD: what the guest sets and reads on I/O 0xEE/0xEF, and the latches it keeps. */
typedef struct XeniumCpld {
    uint8_t led;            // XXXXXBGR
    uint8_t bank;           // 0xEF bits 3:0 as last written (0-15); EF reads this back
    uint8_t window;         // the bank (1-10) whose map the flash address lines hold. Values 11-15 are undefined: as in
                            // the public OpenXenium VHDL (empty WHEN OTHERS), the lines keep the last valid bank's map
    bool sck;               // 0xEF write bit 6
    bool cs;                // 0xEF write bit 5
    bool mosi;              // 0xEF write bit 4
    bool miso_1;            // header pin 1, 0xEF read bit 4
    bool miso_4;            // header pin 4, 0xEF read bit 5
    bool recovery;          // 0xEF read bit 7: 0 is active
    bool tsop_boot;         // bank 0 was chosen: as OpenXenium's TSOPBOOT latch, the CPLD ignores the LPC bus until power-off
    uint8_t prior_nibble;   // the low address nibble of the last LPC transaction the CPLD saw (flash memory or EE/EF)
} XeniumCpld;

/* The NOR flash: its array and its command state, one of each for the whole chip. */
typedef struct XeniumNor {
    uint8_t *array;         // XENIUM_FLASH_SIZE bytes
    uint32_t state;         // XeniumMemoryState (a fixed-width type, for the vmstate)
    uint8_t cycle;          // which bus cycle of a command sequence comes next (1-6)
    uint8_t toggle;         // DQ6 in the error state: flips on every status read (not in the vmstate: a snapshot restarts it)
    /* Flash-internal sector protection: autoselect reports it (04h = 01) and the chip refuses program and erase in
     * these sectors. It says nothing about the CPLD, which may drop writes on its own (XeniumState.deny). */
    bool protect[XENIUM_SECTORS];
} XeniumNor;

typedef struct XeniumState {
    ISADevice dev;
    MemoryRegion io;
    MemoryRegion flash_mem;
    MemoryRegion flash_alias;
    MemoryRegion mcpx_mem;
    bool have_bootrom;      // mcpx_mem is mapped

    XeniumCpld cpld;
    XeniumNor nor;

    uint8_t mcpx[MCPX_SIZE];
    uint8_t *tsop;          // TSOP_MAX_SIZE bytes, tsop_size of them loaded
    uint32_t tsop_size;     // its size, a power of two; 0: an erased TSOP

    XeniumProfile profile;
    uint32_t saved_profile; // the profile as written in a snapshot (checked on load)
    /* Spec 2.3, OpenXenium-style boards: the first EE/EF access after a flash access whose address ends in 0-D is
     * rejected (reads FF, writes do nothing); after E-F, or after an EE/EF access, it works. MODEL of the measured
     * transactions; the public VHDL explains it (the port decode compares the previous cycle's latched bits 3:1). */
    bool stale_nibble;
    /* CPLD write gating, separate from the flash's protection: write cycles to these physical ranges never reach the
     * flash (no command cycle, no program, no erase). The public OpenXenium CPLD gates nothing, so none by default. */
    struct { uint32_t start, end; } deny[XENIUM_DENY_MAX];   // end inclusive
    unsigned deny_count;
    uint32_t denied_at;     // the last sector a dropped write was reported in

    /* properties */
    char *profile_name;     // property "profile": xemu (default), genuine-ice, openxenium-legacy
    char *deny_spec;        // property "cpld-write-deny": START-END[;START-END...], physical, hex; lab model, none by default
    bool unmeasured_protect;    // property "unmeasured-protect": sectors below 0x180000, whose status was never measured,
                                // report protected (and refuse writes) instead of the lab default, unprotected
    char *rom_file;
    bool recovery_switch;   // property "recovery": the switch is set, so every reset starts bank 10
    char *tsop_file;        // property "tsop-path": the TSOP's image (256 KiB to 1 MiB), mirrored; none: an erased TSOP
    char *save_file;        // property "save-path": the flash written here, whole, half a second after its last write (for tests),
                            // instead of back to rom-path
    uint32_t fail_sector;   // property "fail-sector": a flash address whose sector will not erase (a worn sector, for tests): the
                            // erase leaves the data and the chip reports the failure (DQ7 0, DQ5 1, DQ6 toggling) until F0; 0xFFFFFFFF none
    bool genuine;           // property "genuine" (deprecated; profile=xemu only): the flash protects all of 0x1C0000-0x1FFFFF
    uint32_t misdirect_sector;  // property "misdirect-sector": erases and programs in the sector holding this address
    uint32_t misdirect_to;      // land at the same offset from "misdirect-to" instead (tests a write that goes astray)
    uint32_t boot_bank;     // property "boot-bank": the bank at power-on instead of the bootloader's (0: the TSOP boots, for a
                            // BIOS in tsop-path, as a console whose Xenium boots its own flash); 0xFFFFFFFF: as the CPLD does
    uint32_t cut_after_writes;  // property "cut-after-writes": the power goes at this flash write cycle of the guest (counted from
                                // 1, every cycle: unlock, command, data); the flash is saved to save-path at once and the
                                // machine shuts down (tests of a power cut mid-write; cold-start again from the saved flash). 0 off
    bool cut_tear;          // property "cut-tear": the cut cycle lands half done (a program: only its low four bits; a sector
                            // erase: the sector's first half) instead of being lost
    bool report_writes;     // property "report-writes": each save-path save prints the guest's write cycles so far

    /* the write-back of a changed flash to rom_file */
    QEMUTimer *flush_timer;
    Notifier exit_notifier;
    bool flash_dirty;

    /* test helpers' bookkeeping */
    QEMUTimer *save_timer;
    uint32_t write_cycles;  // the guest's flash write cycles since power-on (cut-after-writes, report-writes)
    bool powered_off;       // cut-after-writes struck: nothing reaches the flash any more
    bool tearing;           // the cycle being applied is the torn one (cut-tear)
    uint32_t refused_at;    // the last sector a protected program was refused in (one message per sector)
    uint32_t misdirect_told;    // the misdirected sector already reported
} XeniumState;

#define XENIUM_DEVICE(obj) \
    OBJECT_CHECK(XeniumState, (obj), "modchip-xenium")

/* The physical flash address the CPLD sends a window offset to, in the current bank (mirrored over the window). */
static uint32_t xenium_physical(XeniumState *s, hwaddr offset)
{
    const XeniumBank_t *b = &XeniumBank[s->cpld.window];
    return (uint32_t)(offset % b->size) | b->offset;
}

/* An EE/EF transaction: whether the CPLD accepts it (spec 2.3), and the nibble it leaves latched, which is the
 * port's own (E or F) whether or not it was accepted, so a second consecutive access always works. */
static bool xenium_port_accepted(XeniumState *s, hwaddr addr)
{
    bool accepted = !s->stale_nibble || (s->cpld.prior_nibble & 0xE) == 0xE;
    trace_xenium_port_decode(XENIUM_REGISTER_BASE + addr, s->cpld.prior_nibble, accepted);
    s->cpld.prior_nibble = (XENIUM_REGISTER_BASE + addr) & 0xF;
    return accepted;
}

/* A flash memory transaction the guest made: an access of `size` bytes is that many LPC byte cycles, so the last
 * one's address is what stays latched (MODEL for wide accesses, which the hardware tests did not cover). */
static void xenium_flash_cycle(XeniumState *s, hwaddr offset, unsigned size)
{
    s->cpld.prior_nibble = (offset + size - 1) & 0xF;
}

static void xenium_io_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned int size)
{
    XeniumState *s = opaque;

    if (!s->cpld.tsop_boot && !xenium_port_accepted(s, addr)) {
        /* Not a "Write 0x" line: OMOS's tests count those as register writes, and this one changed nothing. */
        printf("%s: rejected write 0x%llX to IO register 0x%llX (stale nibble)\n", __func__,
               (unsigned long long)val, (unsigned long long)(XENIUM_REGISTER_BASE + addr));
        return;
    }

    printf("%s: Write 0x%llX to IO register 0x%llX\n",
        __func__, (unsigned long long)val, (unsigned long long)(XENIUM_REGISTER_BASE + addr));

    if (s->cpld.tsop_boot) {
        printf("%s: TSOP boot: the Xenium ignores the bus\n", __func__);
        return;
    }

    switch(addr) {
        case XENIUM_REGISTER0:
            if (val >> 3) {
                qemu_log_mask(LOG_GUEST_ERROR, "modchip-xenium: 0xEE write 0x%02x sets bits above the LED's\n",
                              (unsigned)val);
            }
            s->cpld.led = val;
            printf("%s: Set LED color(s) to %d\n", __func__, s->cpld.led);
        break;
        case XENIUM_REGISTER1:
            if (val & (1 << 7)) {
                qemu_log_mask(LOG_GUEST_ERROR, "modchip-xenium: 0xEF write 0x%02x sets bit 7, which is no output\n",
                              (unsigned)val);
            }
            s->cpld.sck = val & (1 << 6);
            s->cpld.cs = val & (1 << 5);
            s->cpld.mosi = val & (1 << 4);
            s->cpld.bank = val & 0xF;
            if (s->cpld.bank > 10) {
                /* Undefined (spec 2.1: unsupported, trace, never alias silently). SOURCE model: the register keeps
                 * the value, the address lines keep the last valid bank's map. Not measured on a board. */
                printf("%s: Set Bank to %d: undefined; the window stays on bank %d\n", __func__, s->cpld.bank,
                       s->cpld.window);
                qemu_log_mask(LOG_GUEST_ERROR, "modchip-xenium: bank %d is undefined; the window stays on bank %d\n",
                              s->cpld.bank, s->cpld.window);
                break;
            }
            if (s->cpld.bank != 0) {
                s->cpld.window = s->cpld.bank;
            }
            printf("%s: Set Bank to %d, Offset: %08x, Size: %d bytes\n", __func__, s->cpld.bank,
                   XeniumBank[s->cpld.bank].offset, XeniumBank[s->cpld.bank].size);
            if (s->cpld.bank == 0) {
                /* OpenXenium: bank 0 sets TSOPBOOT at the next LPC cycle; the CPLD then stops decoding the bus
                 * (memory and I/O alike) and releases D0 until it loses power. */
                s->cpld.tsop_boot = true;
                printf("%s: TSOP boot: the console's own flash from now on, until power-off\n", __func__);
            }

        break;
        default: g_assert_not_reached();
    }
}

static uint64_t xenium_io_read(void *opaque, hwaddr addr, unsigned int size)
{
    XeniumState *s = opaque;
    uint32_t val = 0;

    if (s->cpld.tsop_boot) {
        return 0xFF;    // nothing answers: the Xenium ignores the bus
    }
    if (!xenium_port_accepted(s, addr)) {
        return 0xFF;    // the CPLD did not decode the cycle: nothing drives the bus
    }

    switch(addr) {
        case XENIUM_REGISTER0:
            val = 0x55;     // genuine xenium!
        break;
        case XENIUM_REGISTER1:
            val = (s->cpld.recovery << 7) |
                (s->cpld.miso_1 << 5) |
                (s->cpld.miso_4 << 4) |
                s->cpld.bank;
        break;
        default: g_assert_not_reached();
    }

    trace_xenium_io_read(XENIUM_REGISTER_BASE + addr, val);
    return val;
}

static const MemoryRegionOps xenium_io_ops = {
    .read  = xenium_io_read,
    .write = xenium_io_write,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* Flash-internal protection of the sector holding a physical address: an erase or program there ends at once and
 * changes nothing; autoselect reports it protected. */
static bool xenium_protected(XeniumState *s, uint32_t addr)
{
    return s->nor.protect[xenium_sector_index(addr)];
}

/* How a refusal by the flash's protection is named on stdout (OMOS's genuine suite reads the legacy wording). */
static const char *xenium_protect_reason(XeniumState *s)
{
    return s->genuine ? "genuine: protected" : "protected by the flash";
}

/* The CPLD's write gate: true when a write cycle to this physical address is dropped before it reaches the flash. */
static bool xenium_cpld_denies(XeniumState *s, uint32_t addr)
{
    for (unsigned i = 0; i < s->deny_count; i++) {
        if (addr >= s->deny[i].start && addr <= s->deny[i].end) {
            return true;
        }
    }
    return false;
}

/* The misdirect test property: an erase or program aimed at the sector holding misdirect_sector lands as far into the
 * sector at misdirect_to instead, as a chip whose writes go to another place than its reads would. */
static uint32_t xenium_misdirect(XeniumState *s, uint32_t addr)
{
    uint32_t start, length;
    if (s->misdirect_sector == 0xFFFFFFFF)
        return addr;
    xenium_flash_sector(s->misdirect_sector, &start, &length);
    if (addr < start || addr - start >= length)
        return addr;
    uint32_t to = s->misdirect_to + (addr - start);
    if (s->misdirect_told != start) {
        printf("xenium_flash: writes to sector %06x land at %06x (misdirect)\n", start, s->misdirect_to);
        fflush(stdout);
        s->misdirect_told = start;
    }
    return to < XENIUM_FLASH_SIZE ? to : addr;
}

static uint64_t flash_read(void *opaque, hwaddr offset, unsigned size)
{
    XeniumState *s = opaque;
    XeniumNor *nor = &s->nor;
    uint64_t v = 0;

    if (s->cpld.tsop_boot) {
        /* The TSOP answers: its image mirrored over the window (erased when there is none). */
        for (unsigned i = 0; i < size; i++) {
            uint8_t b = s->tsop_size ? s->tsop[(offset + i) & (s->tsop_size - 1)] : 0xFF;
            v |= (uint64_t)b << (8 * i);
        }
        trace_xenium_flash_read(offset, size, "tsop", v);
        return v;
    }

    switch (nor->state) {
    case XENIUM_MEMORY_STATE_NORMAL: {
        /* Accesses are aligned (the ops' valid.unaligned is false), so a wide one stays inside the bank. */
        uint32_t addr = xenium_physical(s, offset);
        for (unsigned i = 0; i < size; i++) {
            v |= (uint64_t)nor->array[addr + i] << (8 * i);
        }
        break;
    }
    case XENIUM_MEMORY_STATE_CFI:
        if (s->profile == XENIUM_PROFILE_XEMU) {
            /* The device's original table and indexing, kept byte for byte for the default profile. */
            v = XeniumFlashCFI[(size == 1 ? offset : offset << 1) % sizeof(XeniumFlashCFI)];
            break;
        }
        for (unsigned i = 0; i < size; i++) {
            const uint8_t *cfi = s->profile == XENIUM_PROFILE_GENUINE_ICE ? xenium_cfi_amd : xenium_cfi_spansion;
            v |= (uint64_t)cfi[((offset + i) & 0xFF) >> 1] << (8 * i);
        }
        break;
    case XENIUM_MEMORY_STATE_AUTOSELECT:
        /* Byte mode: the low address bits pick the field (00h manufacturer, 02h device, 04h the protection status of
         * the sector the high bits address, after the bank's translation); other fields read 00 (MODEL). The same in
         * every quarter of every bank, since only the low bits count. */
        for (unsigned i = 0; i < size; i++) {
            uint8_t b = 0;
            switch ((offset + i) & 0xFF) {
            case 0:
                b = XENIUM_FLASH_MANUF_ID;
                break;
            case 1:
                /* Some flash drivers read the ID bytes at 0 and 1. The default profile answers them; the measured
                 * profiles do not (not observed on a board). */
                b = s->profile == XENIUM_PROFILE_XEMU && size == 1 ? XENIUM_FLASH_DEV_ID : 0;
                break;
            case 2:
                b = XENIUM_FLASH_DEV_ID;
                break;
            case 4:
                b = xenium_protected(s, xenium_physical(s, offset + i)) ? 1 : 0;
                break;
            }
            v |= (uint64_t)b << (8 * i);
        }
        break;
    case XENIUM_MEMORY_STATE_ERROR:
        /* The data sheets' failed-erase status: DQ7 the complement of the erased bit 7 (0), DQ6 toggling, DQ5 = 1. */
        for (unsigned i = 0; i < size; i++) {
            nor->toggle ^= 0x40;
            v |= (uint64_t)(0x20 | nor->toggle) << (8 * i);
        }
        break;
    default:
        break;
    }

    trace_xenium_flash_read(offset, size, xenium_mode_name[nor->state], v);
    return v;
}

static void xenium_save(void *opaque)
{
    XeniumState *s = opaque;
    FILE *f = fopen(s->save_file, "wb");
    if (f == NULL || fwrite(s->nor.array, 1, XENIUM_FLASH_SIZE, f) != XENIUM_FLASH_SIZE) {
        printf("xenium_flash: could not save the flash to %s\n", s->save_file);
    }
    if (f != NULL) {
        fclose(f);
    }
    if (s->report_writes) {
        printf("xenium_flash: %u write cycles\n", s->write_cycles);
    }
    fflush(stdout);
}

/* Persist the in-memory flash image back to the backing ROM file. Invoked from
 * the debounce timer a short time after the last write/erase, and again from an
 * exit notifier so a flash issued just before quitting is not lost. With
 * save-path the image goes there instead, and the ROM file stays as it was. */
static void xenium_flash_flush(void *opaque)
{
    XeniumState *s = opaque;

    if (!s->flash_dirty || s->save_timer != NULL) {
        return;
    }

    int fd = qemu_open(s->rom_file, O_WRONLY | O_BINARY, NULL);
    if (fd < 0) {
        fprintf(stderr, "xenium: could not open '%s' to persist flash\n", s->rom_file);
        return;
    }

    ssize_t written = write(fd, s->nor.array, XENIUM_FLASH_SIZE);
    close(fd);

    if (written != (ssize_t)XENIUM_FLASH_SIZE) {
        fprintf(stderr, "xenium: short write persisting flash to '%s' (%zd/%d)\n",
                s->rom_file, written, XENIUM_FLASH_SIZE);
        return;
    }

    s->flash_dirty = false;
    trace_xenium_flash_persist(s->rom_file);
}

static void xenium_flash_exit_notify(Notifier *n, void *opaque)
{
    xenium_flash_flush(container_of(n, XeniumState, exit_notifier));
}

/* The array changed: mark it modified and (re)arm the debounce timer. */
static void xenium_flash_changed(XeniumState *s)
{
    s->flash_dirty = true;
    timer_mod(s->flush_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + XENIUM_FLASH_FLUSH_DELAY_MS);
}

static void xenium_nor_set_state(XeniumNor *nor, XeniumMemoryState state)
{
    nor->state = state;
    trace_xenium_flash_mode(xenium_mode_name[state]);
}

/* A write that does not continue a valid command sequence: the sequence starts over (MODEL: the mode stays as it
 * was; the data sheet only says wrong sequences return the chip to reading array data). */
static void xenium_command_rejected(XeniumNor *nor, hwaddr offset, uint64_t value, const char *why)
{
    trace_xenium_flash_unknown_command(offset, value, nor->cycle, why);
    nor->cycle = 1;
}

static void flash_write_cycle(void *opaque, hwaddr offset, uint64_t value, unsigned int size);

/* cut-after-writes: counts the guest's write cycles and, at the chosen one, cuts the power: that cycle lost (or, with
 * cut-tear, half applied), the flash saved as it is, the machine shut down. Nothing after it reaches the flash. */
static void flash_write(void *opaque, hwaddr offset, uint64_t value, unsigned int size)
{
    XeniumState *s = opaque;
    if (s->powered_off) {
        return;
    }
    s->write_cycles++;
    if (s->cut_after_writes == 0 || s->write_cycles != s->cut_after_writes) {
        flash_write_cycle(opaque, offset, value, size);
        return;
    }
    if (s->cut_tear) {
        s->tearing = true;
        flash_write_cycle(opaque, offset, value, size);
        s->tearing = false;
    }
    s->powered_off = true;
    /* The flash comes back from a power cut reading its array: no command half entered, no status mode. */
    xenium_nor_set_state(&s->nor, XENIUM_MEMORY_STATE_NORMAL);
    s->nor.cycle = 1;
    printf("xenium_flash: power cut at write cycle %u (%06" HWADDR_PRIx " = %02" PRIx64 ", %s)\n", s->write_cycles, offset,
           value, s->cut_tear ? "torn" : "lost");
    if (s->save_file && *s->save_file) {
        timer_del(s->save_timer);
        xenium_save(s);
    }
    fflush(stdout);
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
}

static void flash_write_cycle(void *opaque, hwaddr offset, uint64_t value, unsigned int size)
{
    XeniumState *s = opaque;
    XeniumNor *nor = &s->nor;
    if (s->save_timer) {
        timer_mod(s->save_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 500);
    }

    trace_xenium_flash_write(offset, size, value, nor->cycle);

    if (s->cpld.tsop_boot) {
        return;     // the TSOP is write-protected here; the Xenium's flash is out of reach
    }

    uint32_t target = xenium_physical(s, offset);
    if (xenium_cpld_denies(s, target)) {
        /* The CPLD holds /WE: the flash never sees this cycle, so its command state does not move either. */
        uint32_t start, length;
        xenium_flash_sector(target, &start, &length);
        if (s->denied_at != start) {
            printf("xenium_cpld: write to %06x dropped (cpld-write-deny)\n", target);
            fflush(stdout);
            s->denied_at = start;
        }
        return;
    }

    if (nor->state == XENIUM_MEMORY_STATE_WRITE) {
        /* The byte after a program command is data, whatever its value (0xF0 included). */
        uint32_t addr = xenium_misdirect(s, target);
        /* Programming only clears bits, as on the chip: erasing is the only way back to 1. */
        if (xenium_protected(s, addr)) {
            uint32_t start, length;
            xenium_flash_sector(addr, &start, &length);
            if (s->refused_at != start) {
                printf("xenium_flash: program in sector %06x refused (%s)\n", start, xenium_protect_reason(s));
                fflush(stdout);
                s->refused_at = start;
            }
        } else {
            for (unsigned i = 0; i < size; i++) {
                uint8_t byte = (uint8_t)(value >> (8 * i));
                nor->array[addr + i] &= s->tearing ? (uint8_t)(byte | 0xF0) : byte;  // torn: the low bits only
            }
            xenium_flash_changed(s);
        }
        xenium_nor_set_state(nor, XENIUM_MEMORY_STATE_NORMAL);
        nor->cycle = 1;
        return;
    }

    if (size != 1) {
        xenium_command_rejected(nor, offset, value, "a command cycle wider than a byte");
        return;
    }
    uint8_t v = value;
    uint32_t a = (uint32_t)offset & XENIUM_CMD_MASK;

    /* Reset, at any address (data sheet): back to array data. Array bytes are never touched by a mode command. */
    if (v == 0xF0) {
        xenium_nor_set_state(nor, XENIUM_MEMORY_STATE_NORMAL);
        nor->cycle = 1;
        return;
    }
    if (nor->state == XENIUM_MEMORY_STATE_ERROR) {
        xenium_command_rejected(nor, offset, value, "after a failed erase only F0 is a command");
        return;
    }
    /* CFI query, from array mode or autoselect. */
    if (v == 0x98 && a == XENIUM_CFI_ENTRY && nor->cycle == 1 && nor->state != XENIUM_MEMORY_STATE_CFI) {
        xenium_nor_set_state(nor, XENIUM_MEMORY_STATE_CFI);
        return;
    }
    if (nor->state == XENIUM_MEMORY_STATE_CFI) {
        xenium_command_rejected(nor, offset, value, "in CFI mode only F0 is a command");
        return;
    }

    switch (nor->cycle) {
    case 1:
    case 4:
        if (a == XENIUM_UNLOCK1 && v == 0xAA) {
            nor->cycle++;
        } else {
            xenium_command_rejected(nor, offset, value, "not AA at the first unlock address");
        }
        break;
    case 2:
    case 5:
        if (a == XENIUM_UNLOCK2 && v == 0x55) {
            nor->cycle++;
        } else {
            xenium_command_rejected(nor, offset, value, "not 55 at the second unlock address");
        }
        break;
    case 3:
        if (a != XENIUM_UNLOCK1) {
            xenium_command_rejected(nor, offset, value, "command not at the first unlock address");
        } else if (v == 0x90) {
            xenium_nor_set_state(nor, XENIUM_MEMORY_STATE_AUTOSELECT);
            nor->cycle = 1;
        } else if ((v == 0xA0 || v == 0x80) && nor->state == XENIUM_MEMORY_STATE_AUTOSELECT) {
            xenium_command_rejected(nor, offset, value, "program/erase from autoselect (MODEL: F0 first)");
        } else if (v == 0xA0) {
            xenium_nor_set_state(nor, XENIUM_MEMORY_STATE_WRITE);
            nor->cycle = 1;
        } else if (v == 0x80) {
            nor->cycle = 4;
        } else {
            xenium_command_rejected(nor, offset, value, "unknown command");
        }
        break;
    case 6:
        if (v == 0x30) {
            /* The sector holding the address the bank maps this offset to, erased at once
             * (status reads then see erased data: DQ7 = 1, done). */
            uint32_t addr = xenium_misdirect(s, target);
            uint32_t start, length;
            xenium_flash_sector(addr, &start, &length);
            bool failed = s->fail_sector >= start && s->fail_sector - start < length;
            if (failed) {
                printf("xenium_flash: sector erase %06x failed (fail-sector)\n", start);
                fflush(stdout);
            } else if (xenium_protected(s, start)) {
                printf("xenium_flash: sector erase %06x refused (%s)\n", start, xenium_protect_reason(s));
                fflush(stdout);
            } else {
                memset(nor->array + start, 0xFF, s->tearing ? length / 2 : length);  // torn: the first half only
                xenium_flash_changed(s);
            }
            trace_xenium_flash_erase(start, length);
            xenium_nor_set_state(nor, failed ? XENIUM_MEMORY_STATE_ERROR : XENIUM_MEMORY_STATE_NORMAL);
        } else if (v == 0x10 && a == XENIUM_UNLOCK1) {
            /* A chip erase skips protected sectors, as the chip does. */
            uint32_t erased = 0;
            for (uint32_t x = 0; x < XENIUM_FLASH_SIZE; ) {
                uint32_t start, length;
                xenium_flash_sector(x, &start, &length);
                if (!xenium_protected(s, start)) {
                    memset(nor->array + start, 0xFF, length);
                    erased += length;
                }
                x = start + length;
            }
            xenium_flash_changed(s);
            trace_xenium_flash_chip_erase(erased);
            xenium_nor_set_state(nor, XENIUM_MEMORY_STATE_NORMAL);
        } else {
            xenium_command_rejected(nor, offset, value, "not an erase command");
            break;
        }
        nor->cycle = 1;
        break;
    }
}

/* The guest's flash transactions also move the CPLD's latched nibble; a debugger's reads and writes (attrs.debug,
 * e.g. gdb) do not, so inspecting memory never changes what the guest sees next. */
static MemTxResult flash_read_attrs(void *opaque, hwaddr offset, uint64_t *data, unsigned size, MemTxAttrs attrs)
{
    XeniumState *s = opaque;
    *data = flash_read(opaque, offset, size);
    if (!attrs.debug) {
        xenium_flash_cycle(s, offset, size);
    }
    return MEMTX_OK;
}

static MemTxResult flash_write_attrs(void *opaque, hwaddr offset, uint64_t data, unsigned size, MemTxAttrs attrs)
{
    XeniumState *s = opaque;
    if (attrs.debug) {
        return MEMTX_OK;    /* a debugger cannot write the flash, nor move its command state */
    }
    flash_write(opaque, offset, data, size);
    xenium_flash_cycle(s, offset, size);
    return MEMTX_OK;
}

static const MemoryRegionOps xenium_flash_ops = {
    .read_with_attrs = flash_read_attrs,
    .write_with_attrs = flash_write_attrs,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* Fill the boot ROM's page: the boot ROM in its last 512 bytes and, below it,
 * what the flash presents there in the current bank. */
static void xenium_prime_mcpx_page(XeniumState *s)
{
    if (!s->have_bootrom) {
        return;
    }

    uint8_t *data = memory_region_get_ram_ptr(&s->mcpx_mem);
    for (unsigned i = 0; i < MCPX_PAGE_SIZE - MCPX_SIZE; i++) {
        hwaddr offset = ROM_AREA - MCPX_PAGE_SIZE + i;
        if (s->cpld.tsop_boot) {
            data[i] = s->tsop_size ? s->tsop[offset & (s->tsop_size - 1)] : 0xFF;
        } else {
            data[i] = s->nor.array[xenium_physical(s, offset)];
        }
    }
    memcpy(data + MCPX_PAGE_SIZE - MCPX_SIZE, s->mcpx, MCPX_SIZE);

    ram_addr_t ram = memory_region_get_ram_addr(&s->mcpx_mem);
    tb_invalidate_phys_range(NULL, ram, ram + MCPX_PAGE_SIZE - 1);
    memory_region_set_dirty(&s->mcpx_mem, 0, MCPX_PAGE_SIZE);
}

/* The CPLD's registers at power-on. */
static void xenium_power_on(XeniumState *s)
{
    s->cpld.tsop_boot = false;
    s->cpld.bank = s->recovery_switch ? 10 : 1; // the recovery switch forces bank 10 at power-on
    if (s->boot_bank != 0xFFFFFFFF) {
        s->cpld.bank = s->boot_bank;
        s->cpld.tsop_boot = s->boot_bank == 0;
    }
    s->cpld.window = s->cpld.bank ? s->cpld.bank : 1;  // bank 0 boots the TSOP; the lines then never matter
    s->cpld.recovery = !s->recovery_switch;     // 0xEF bit 7: 1 inactive
    s->cpld.prior_nibble = 0;                   // MODEL: unknown at power-on; the BIOS's own fetches overwrite it
    s->cpld.led = 1;                            // red
}

/* A warm reset (the SMC's reset, or 0xCF9) is the LPC reset: as OpenXenium's CPLD, the bank and LED registers keep
 * their values (that is how a bank is booted), unless the recovery switch is set, which forces bank 10. A power cycle,
 * or a reset from the host UI, powers the CPLD up again. Either way the flash chip returns to reading data. */
static void xenium_reset(DeviceState *dev)
{
    XeniumState *s = XENIUM_DEVICE(dev);
    if (!xbox_smc_take_warm_reset()) {
        xenium_power_on(s);
    } else if (s->recovery_switch && !s->cpld.tsop_boot) {  // TSOPBOOT outlives the LPC reset, and the switch then does nothing
        s->cpld.bank = 10;
        s->cpld.window = 10;
    }
    s->nor.state = XENIUM_MEMORY_STATE_NORMAL;
    s->nor.cycle = 1;
    /* The LPC bridge shows the boot ROM again on every reset, and the bank may have changed since the last one. */
    xenium_prime_mcpx_page(s);
    printf("%s: reset, bank %d%s\n", __func__, s->cpld.bank, s->cpld.tsop_boot ? " (TSOP boot)" : "");
}

/* cpld-write-deny: "START-END[;START-END...]", physical flash addresses in hex, END inclusive. */
static bool xenium_parse_deny(XeniumState *s, Error **errp)
{
    s->deny_count = 0;
    if (!s->deny_spec || !*s->deny_spec) {
        return true;
    }
    g_auto(GStrv) ranges = g_strsplit(s->deny_spec, ";", -1);
    for (unsigned i = 0; ranges[i]; i++) {
        const char *p = ranges[i];
        const char *rest;
        uint64_t start, end;
        if (s->deny_count == XENIUM_DENY_MAX) {
            error_setg(errp, "modchip-xenium: cpld-write-deny takes at most %d ranges", XENIUM_DENY_MAX);
            return false;
        }
        if (qemu_strtou64(p, &rest, 16, &start) || *rest != '-' ||
            qemu_strtou64(rest + 1, &rest, 16, &end) || *rest != '\0' ||
            start > end || end >= XENIUM_FLASH_SIZE) {
            error_setg(errp, "modchip-xenium: cpld-write-deny range '%s' is not START-END (hex, inside 0-1FFFFF)", p);
            return false;
        }
        s->deny[s->deny_count].start = start;
        s->deny[s->deny_count].end = end;
        s->deny_count++;
    }
    return true;
}

/* The profile and the protection map it sets (spec 2.7, 3.2), and the legacy properties it cannot be combined with. */
static bool xenium_configure(XeniumState *s, Error **errp)
{
    bool explicit_profile = s->profile_name && *s->profile_name;
    s->profile = XENIUM_PROFILE_XEMU;
    if (explicit_profile) {
        unsigned i;
        for (i = 0; i < ARRAY_SIZE(xenium_profile_name); i++) {
            if (!strcmp(s->profile_name, xenium_profile_name[i])) {
                break;
            }
        }
        if (i == ARRAY_SIZE(xenium_profile_name)) {
            error_setg(errp, "modchip-xenium: unknown profile '%s' (xemu, genuine-ice, openxenium-legacy)",
                       s->profile_name);
            return false;
        }
        s->profile = i;
    }

    if (s->genuine) {
        if (s->profile != XENIUM_PROFILE_XEMU) {
            error_setg(errp, "modchip-xenium: genuine=on cannot be combined with profile=%s (genuine=on is the "
                       "deprecated whole-0x1C0000-0x1FFFFF lock of profile=xemu; profile=genuine-ice has the measured "
                       "protection map)", xenium_profile_name[s->profile]);
            return false;
        }
        warn_report("modchip-xenium: genuine=on is deprecated: it protects all of 0x1C0000-0x1FFFFF, which no "
                    "measured board does; use profile=genuine-ice for the measured map");
    }

    memset(s->nor.protect, 0, sizeof(s->nor.protect));
    s->stale_nibble = false;
    switch (s->profile) {
    case XENIUM_PROFILE_XEMU:
        if (s->genuine) {
            for (uint32_t a = 0x1C0000; a < XENIUM_FLASH_SIZE; a++) {
                s->nor.protect[xenium_sector_index(a)] = true;
            }
        }
        break;
    case XENIUM_PROFILE_GENUINE_ICE:
        /* Measured (spec 2.7): 0x1C0000 and 0x1D0000 protected; the other measured upper sectors are not. */
        s->nor.protect[xenium_sector_index(0x1C0000)] = true;
        s->nor.protect[xenium_sector_index(0x1D0000)] = true;
        break;
    case XENIUM_PROFILE_OPENXENIUM_LEGACY:
        /* Measured: no upper sector protected; the stale-nibble defect. */
        s->stale_nibble = true;
        break;
    }
    if (s->unmeasured_protect) {
        for (uint32_t a = 0; a < XENIUM_MEASURED_START; a += 0x10000) {
            s->nor.protect[xenium_sector_index(a)] = true;
        }
    }

    if (!xenium_parse_deny(s, errp)) {
        return false;
    }
    printf("modchip-xenium: profile %s%s%s%s\n", xenium_profile_name[s->profile],
           s->genuine ? ", genuine=on (deprecated)" : "", s->unmeasured_protect ? ", unmeasured sectors protected" : "",
           s->deny_count ? ", cpld-write-deny set" : "");
    return true;
}

static void xenium_realize(DeviceState *dev, Error **errp)
{
    XeniumState *s = XENIUM_DEVICE(dev);
    ISADevice *isa = ISA_DEVICE(dev);
    Error *err = NULL;

    if (!xenium_configure(s, errp)) {
        return;
    }
    xenium_enabled = true;
    modchip_enabled = true;

    s->tsop = g_malloc0(TSOP_MAX_SIZE);
    s->refused_at = 0xFFFFFFFF;
    s->misdirect_told = 0xFFFFFFFF;
    s->denied_at = 0xFFFFFFFF;

    /* The flash image: exactly 2 MiB. It is read once into the device's own array, and written back when the guest has
     * changed it (with save-path: there instead, and this file is only read). */
    if (!s->rom_file || !*s->rom_file) {
        error_setg(errp, "modchip-xenium: rom-path (a 2 MiB flash image) is required");
        return;
    }
    gchar *image = NULL;
    gsize image_size = 0;
    GError *gerr = NULL;
    if (!g_file_get_contents(s->rom_file, &image, &image_size, &gerr)) {
        error_setg(errp, "modchip-xenium: cannot read rom-path %s: %s", s->rom_file, gerr->message);
        g_error_free(gerr);
        return;
    }
    if (image_size != XENIUM_FLASH_SIZE) {
        error_setg(errp, "modchip-xenium: rom-path %s is %" G_GSIZE_FORMAT " bytes; a Xenium flash image is %d",
                   s->rom_file, image_size, XENIUM_FLASH_SIZE);
        g_free(image);
        return;
    }
    s->nor.array = (uint8_t *)image;
    if (s->save_file && *s->save_file) {
        s->save_timer = timer_new_ms(QEMU_CLOCK_REALTIME, xenium_save, s);
        xenium_save(s);
    }

    //Read MCPX Dump (512 bytes)
    const char *bootrom_file =
        object_property_get_str(qdev_get_machine(), "bootrom", NULL);
    s->have_bootrom = (bootrom_file != NULL) && *bootrom_file;

    if (s->have_bootrom) {
        char *filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, bootrom_file);
        assert(filename);

        /* Read in MCPX ROM over last 512 bytes of BIOS data */
        gchar *mcpx = NULL;
        gsize mcpx_size = 0;
        if (!g_file_get_contents(filename, &mcpx, &mcpx_size, &gerr) || mcpx_size < MCPX_SIZE) {
            error_setg(errp, "modchip-xenium: cannot read the %d-byte MCPX boot ROM %s", MCPX_SIZE, filename);
            g_clear_error(&gerr);
            g_free(mcpx);
            g_free(filename);
            return;
        }
        memcpy(s->mcpx, mcpx, MCPX_SIZE);
        g_free(mcpx);
        g_free(filename);
    }

    // The TSOP's image: 256 KiB, 512 KiB or 1 MiB, mirrored over the window as a smaller chip is.
    s->tsop_size = 0;
    if (s->tsop_file && *s->tsop_file) {
        gchar *tsop = NULL;
        gsize got = 0;
        if (!g_file_get_contents(s->tsop_file, &tsop, &got, &gerr)) {
            error_setg(errp, "modchip-xenium: cannot read tsop-path %s: %s", s->tsop_file, gerr->message);
            g_error_free(gerr);
            return;
        }
        if (got != 256 * 1024 && got != 512 * 1024 && got != TSOP_MAX_SIZE) {
            error_setg(errp, "modchip-xenium: tsop-path %s is %" G_GSIZE_FORMAT " bytes; a TSOP image is 256 KiB, "
                       "512 KiB or 1 MiB", s->tsop_file, got);
            g_free(tsop);
            return;
        }
        memcpy(s->tsop, tsop, got);
        g_free(tsop);
        s->tsop_size = (uint32_t)got;
    }
    printf("%s: TSOP %s, %u bytes\n", __func__, s->tsop_size ? s->tsop_file : "none (erased)", s->tsop_size);

    // default state
    if (s->boot_bank != 0xFFFFFFFF) {
        if (s->boot_bank > 10) {
            error_setg(errp, "modchip-xenium: boot-bank must be 0-10");
            return;
        }
        printf("%s: power-on bank %u%s\n", __func__, s->boot_bank, s->boot_bank == 0 ? " (TSOP boot)" : "");
    }
    xenium_power_on(s);
    s->nor.state = XENIUM_MEMORY_STATE_NORMAL;  // Default flash state
    s->nor.cycle = 1;                           // Flash command cycle tracker

    memory_region_init_rom_device(&s->flash_mem, OBJECT(s), &xenium_flash_ops, s, "xenium.bios", ROM_AREA, &err);
    memory_region_rom_device_set_romd(&s->flash_mem, false);

    //Setup memory aliases over the entire Flash ROM mapped region. (0xFF000000 to 0xFFFFFFFF)
    memory_region_init_alias(&s->flash_alias, OBJECT(s), "xenium.bios.alias", &s->flash_mem, 0, ROM_AREA);
    memory_region_add_subregion(rom_memory__, ROM_START, &s->flash_alias);

    /* MCPX boot ROM, overlaid on the flash at the top of the ROM window. The
     * real part only drives the last 512 bytes, but the overlay has to be page
     * aligned to stay off the slow path, so the rest of the page is primed
     * with what the flash presents there - otherwise the 2BL, which sits right
     * below the boot ROM, reads back as zeroes. Every reset primes it again,
     * for the bank that reset starts in.
     *
     * The subregion has to be named "xbox.mcpx": xbox_lpc_enable_mcpx_rom()
     * looks it up by that name to switch the boot ROM off once the 2BL is done
     * with it, which is why it is added directly rather than by alias.
     *
     * Without a boot ROM there is no overlay: the flash covers the whole window
     * and the CPU boots from the current bank's own reset vector. */
    if (s->have_bootrom) {
        memory_region_init_ram(&s->mcpx_mem, OBJECT(s), "xbox.mcpx", MCPX_PAGE_SIZE, &err);
        memory_region_add_subregion_overlap(rom_memory__, -MCPX_PAGE_SIZE, &s->mcpx_mem, 1);
    }

    //Register Xenium Chip IO
    memory_region_init_io(&s->io, OBJECT(s), &xenium_io_ops, s, "xenium.io", 2);   // 0xEE & 0xEF
    isa_register_ioport(isa, &s->io, XENIUM_REGISTER_BASE);

    /* The write-back of a changed flash: a debounce timer, and an exit notifier for changes made just before quitting. */
    s->flush_timer = timer_new_ms(QEMU_CLOCK_REALTIME, xenium_flash_flush, s);
    s->exit_notifier.notify = xenium_flash_exit_notify;
    qemu_add_exit_notifier(&s->exit_notifier);
}

static const Property xenium_properties[] = {
    DEFINE_PROP_STRING("profile", XeniumState, profile_name),
    DEFINE_PROP_STRING("cpld-write-deny", XeniumState, deny_spec),
    DEFINE_PROP_BOOL("unmeasured-protect", XeniumState, unmeasured_protect, false),
    DEFINE_PROP_STRING("rom-path", XeniumState, rom_file),
    DEFINE_PROP_BOOL("recovery", XeniumState, recovery_switch, false),
    DEFINE_PROP_STRING("tsop-path", XeniumState, tsop_file),
    DEFINE_PROP_UINT32("fail-sector", XeniumState, fail_sector, 0xFFFFFFFF),
    DEFINE_PROP_BOOL("genuine", XeniumState, genuine, false),
    DEFINE_PROP_UINT32("misdirect-sector", XeniumState, misdirect_sector, 0xFFFFFFFF),
    DEFINE_PROP_UINT32("misdirect-to", XeniumState, misdirect_to, 0),
    DEFINE_PROP_STRING("save-path", XeniumState, save_file),
    DEFINE_PROP_UINT32("boot-bank", XeniumState, boot_bank, 0xFFFFFFFF),
    DEFINE_PROP_UINT32("cut-after-writes", XeniumState, cut_after_writes, 0),
    DEFINE_PROP_BOOL("cut-tear", XeniumState, cut_tear, false),
    DEFINE_PROP_BOOL("report-writes", XeniumState, report_writes, false),
};

/* A snapshot keeps the CPLD's registers and latches, the flash's mode and command cycle, and the whole array. The
 * profile is saved to be checked, not restored: the device that loads it must have been started with the same one.
 * Version 1 saved nothing; such snapshots are refused rather than resumed with a fresh device. */
static int xenium_pre_save(void *opaque)
{
    XeniumState *s = opaque;
    s->saved_profile = s->profile;
    return 0;
}

static int xenium_post_load(void *opaque, int version_id)
{
    XeniumState *s = opaque;
    if (s->saved_profile != s->profile) {
        error_report("modchip-xenium: the snapshot is of profile %s, this device is %s",
                     s->saved_profile < ARRAY_SIZE(xenium_profile_name) ? xenium_profile_name[s->saved_profile] : "?",
                     xenium_profile_name[s->profile]);
        return -EINVAL;
    }
    if (s->nor.state > XENIUM_MEMORY_STATE_ERROR || s->nor.cycle < 1 || s->nor.cycle > 6 || s->cpld.bank > 15 ||
        s->cpld.window < 1 || s->cpld.window > 10 || s->cpld.prior_nibble > 15) {
        error_report("modchip-xenium: the snapshot's state is not one the device can be in");
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_xenium = {
    .name = "modchip-xenium",
    .version_id = 2,
    .minimum_version_id = 2,
    .pre_save = xenium_pre_save,
    .post_load = xenium_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(saved_profile, XeniumState),
        VMSTATE_UINT8(cpld.led, XeniumState),
        VMSTATE_UINT8(cpld.bank, XeniumState),
        VMSTATE_UINT8(cpld.window, XeniumState),
        VMSTATE_BOOL(cpld.sck, XeniumState),
        VMSTATE_BOOL(cpld.cs, XeniumState),
        VMSTATE_BOOL(cpld.mosi, XeniumState),
        VMSTATE_BOOL(cpld.miso_1, XeniumState),
        VMSTATE_BOOL(cpld.miso_4, XeniumState),
        VMSTATE_BOOL(cpld.recovery, XeniumState),
        VMSTATE_BOOL(cpld.tsop_boot, XeniumState),
        VMSTATE_UINT8(cpld.prior_nibble, XeniumState),
        VMSTATE_UINT32(nor.state, XeniumState),
        VMSTATE_UINT8(nor.cycle, XeniumState),
        VMSTATE_BUFFER_POINTER_UNSAFE(nor.array, XeniumState, 0, XENIUM_FLASH_SIZE),
        VMSTATE_END_OF_LIST()
    }
};

static void xenium_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = xenium_realize;
    device_class_set_legacy_reset(dc, xenium_reset);
    dc->vmsd = &vmstate_xenium;
    device_class_set_props(dc, xenium_properties);
}

static const TypeInfo xenium_type_info = {
    .name          = "modchip-xenium",
    .parent        = TYPE_ISA_DEVICE,
    .instance_size = sizeof(XeniumState),
    .class_init    = xenium_class_init,
};

static void xenium_register_types(void)
{
    type_register_static(&xenium_type_info);
}

type_init(xenium_register_types)
