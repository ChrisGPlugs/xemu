/*
 * Aladdin XT modchip with 1 MiB of flash on its stock CPLD (the 1MB_LPCmod_OSSupport build of
 * https://github.com/Team-Resurgent/Aladdin-Lattice, by Benjamin Fiset-Deschenes, LGPL-3.0), and its
 * SST49LF080A LPC flash (Microchip/SST data sheet DS20005086B).
 *
 * SPDX-License-Identifier: LGPL-2.1-or-later
 * SPDX-FileCopyrightText: 2026 OMOS contributors
 *
 * This model was written from the CPLD's VHDL and the flash's data sheet (OMOS docs/aladdin.md cites
 * each fact); no code was copied from them.
 *
 * The CPLD:
 * - I/O 0xF700-0xF71F: every read returns the build's ID, 0x11. Writes to 0xF70F (and its alias
 *   0xF71F) set the control register: bits 1-0 the bank, bit 2 = 0 disables the chip (D0 released: the
 *   console's own flash until power-off), bit 5 the kill bit. The first write hands the bank choice
 *   from the pads to the register.
 * - The flash's A19 and A18 come from the bank: power-on (pads open) the top 256 KiB, 0x0C0000; BT
 *   grounded 0x080000 (256 KiB); H0 grounded 0x000000 (512 KiB). Register: 0x/x0 with bit 1 = 0 the
 *   512 KiB bank at 0, 10 0x080000, 11 0x0C0000. The window repeats the bank.
 * - Nothing is cleared by the LPC reset (a warm reset: the SMC's reset or 0xCF9): only by losing power (the
 *   SMC's power cycle, or a reset from the host, which has no equivalent on a console).
 *
 * The flash: commands AA at 5555, 55 at 2AAA (A15-A0), then A0 + byte program, 90 software ID
 * (0xBF, 0x5B at A19-A1 = 0), 80 AA 55 + 30 sector erase (4 KiB) or 50 block erase (64 KiB); F0
 * leaves ID mode. Operations finish at once, so status reads return the data. WP# low protects
 * every block but the top one, TBL# low the top one (0x0F0000): a refused program or erase does
 * nothing, as on the chip. Chip erase is parallel mode only, so not here.
 *
 * Properties: rom-path (the 1 MiB image), size (1048576; the 2 MiB build is not modelled yet),
 * fail-sector (an address whose sector will not erase: a worn sector, for tests), save-path (the flash
 * saved there after writes, for tests), cut-after-writes / cut-tear / report-writes (a power cut at a chosen flash
 * write cycle, lost or half applied, and the count of them, for tests: as modchip-xenium's),
 * tsop-path (the console's own flash, for a disabled chip), pad-h0 / pad-bt (true: grounded at
 * power-on), wp / tbl (false: the pin is low, writes refused).
 */

#include "qemu/osdep.h"
#include "qemu/option.h"
#include "qemu/datadir.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "system/runstate.h"
#include "system/system.h"
#include "hw/hw.h"
#include "hw/loader.h"
#include "hw/isa/isa.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "smbus.h"

#define ALADDIN_IO_BASE 0xF700
#define ALADDIN_IO_SIZE 0x20
#define ALADDIN_ID_1MB 0x11
#define ALADDIN_FLASH_SIZE (1024 * 1024)
#define ALADDIN_MANUFACTURER_ID 0xBF
#define ALADDIN_DEVICE_ID 0x5B
#define ALADDIN_SECTOR_SIZE 0x1000
#define ALADDIN_BLOCK_SIZE 0x10000
#define ALADDIN_TSOP_MAX_SIZE (1024 * 1024)
#define ALADDIN_ROM_START 0xFF000000u
#define ALADDIN_ROM_SIZE 0x1000000u

#define CONTROL_ENABLE 0x04
#define CONTROL_KILL 0x20

typedef enum {
    FLASH_READ,
    FLASH_SOFTWARE_ID,
} AladdinFlashMode;

typedef struct AladdinState {
    ISADevice dev;
    MemoryRegion io;
    MemoryRegion flash_mem;

    uint8_t *flash;           /* the flash's 1 MiB */
    uint8_t *tsop;            /* the console's own flash, for a disabled chip */
    uint32_t tsop_size;

    /* The CPLD's registers: set by writes only, kept across resets (power-up values in realize). */
    bool register_control;    /* a write took the bank choice from the pads */
    uint8_t bank_select;      /* the register's bits 1-0 */
    bool disabled;            /* bit 2 written 0: D0 released, the CPLD ignores the bus */
    bool killed;              /* bit 5 */

    /* The flash's command decoder. */
    AladdinFlashMode mode;
    int cycle;                /* the next cycle of an AA/55 sequence: 1, 2, 3, then 4-6 for erases */
    bool program_next;        /* A0 was given: the next write is the byte to program */
    bool erase_armed;         /* 80 was given: 4-6 lead to a sector or block erase */

    /* Properties. */
    char *rom_file;
    char *tsop_file;
    uint32_t size;
    bool pad_h0;              /* grounded at power-on */
    bool pad_bt;
    bool wp;                  /* WP# high: writes allowed below the top block */
    bool tbl;                 /* TBL# high: writes allowed in the top block */
    char *save_file;          /* the flash written here, whole, half a second after its last write (for tests) */
    QEMUTimer *save_timer;
    uint32_t cut_after_writes; /* the power goes at this flash write cycle of the guest (from 1, commands included): that
                               * cycle is lost, the flash is saved and the machine shuts down; 0 never */
    bool cut_tear;            /* the cut cycle lands half done: a program's low four bits, an erase's first half */
    bool report_writes;       /* each save-path save prints the guest's write cycles so far */
    uint32_t write_cycles;    /* the guest's flash write cycles since xemu started */
    bool powered_off;         /* the cut struck: nothing reaches the flash any more */
    bool tearing;             /* the cycle being applied is the torn one */
    uint32_t fail_sector;     /* a flash address whose sector will not erase (a worn sector, for tests); 0xFFFFFFFF none */
} AladdinState;

#define ALADDIN_DEVICE(obj) OBJECT_CHECK(AladdinState, (obj), "modchip-aladdin")

extern bool modchip_enabled;        /* the machine (hw/xbox/xbox.c): a modchip provides the flash window */
extern MemoryRegion *rom_memory__;  /* the machine's flash window (hw/xbox), as modchip_xenium.c uses it */

/* The bank the console sees: where it starts in the flash and its size. */
static void aladdin_bank(AladdinState *s, uint32_t *start, uint32_t *size)
{
    bool a19, pass_a18, a18;
    if (!s->register_control) {
        a19 = !s->pad_h0;           /* the pads are pulled up: open reads 1 */
        pass_a18 = s->pad_h0;
        a18 = !s->pad_bt;
    } else {
        a19 = (s->bank_select & 2) != 0;
        pass_a18 = !a19;
        a18 = (s->bank_select & 1) != 0;
    }
    if (pass_a18) {
        *start = 0;
        *size = 512 * 1024;
    } else {
        *start = (a19 ? 0x80000u : 0) | (a18 ? 0x40000u : 0);
        *size = 256 * 1024;
    }
}

/* The flash address a window offset reaches through the bank. */
static uint32_t aladdin_address(AladdinState *s, hwaddr offset)
{
    uint32_t start, size;
    aladdin_bank(s, &start, &size);
    return start + (uint32_t)(offset % size);
}

static const char *aladdin_bank_name(AladdinState *s)
{
    uint32_t start, size;
    aladdin_bank(s, &start, &size);
    static char name[48];
    snprintf(name, sizeof(name), "flash %06x, %u KiB", start, size / 1024);
    return name;
}

static bool aladdin_writable(AladdinState *s, uint32_t address)
{
    bool top = address >= ALADDIN_FLASH_SIZE - ALADDIN_BLOCK_SIZE;
    return top ? s->tbl : s->wp;
}

/* --- The CPLD's I/O */

static uint64_t aladdin_io_read(void *opaque, hwaddr addr, unsigned int size)
{
    AladdinState *s = opaque;
    if (s->disabled) {
        return 0xFF;    /* the CPLD no longer answers */
    }
    return ALADDIN_ID_1MB;
}

static void aladdin_io_write(void *opaque, hwaddr addr, uint64_t val, unsigned int size)
{
    AladdinState *s = opaque;
    if (s->disabled || (addr & 0xF) != 0xF) {
        return;         /* only 0xF70F and 0xF71F take writes */
    }
    s->bank_select = val & 3;
    s->disabled = (val & CONTROL_ENABLE) == 0;
    s->killed = (val & CONTROL_KILL) != 0;
    s->register_control = true;
    printf("aladdin_io_write: control 0x%02x: %s%s\n", (unsigned)(val & 0xFF),
           s->disabled ? "chip off, the console's own flash until power-off" : aladdin_bank_name(s),
           s->killed ? ", kill" : "");
    fflush(stdout);
}

static const MemoryRegionOps aladdin_io_ops = {
    .read = aladdin_io_read,
    .write = aladdin_io_write,
    .valid = {
        .min_access_size = 1,
        .max_access_size = 1,
    },
};

/* --- The flash */

static uint8_t aladdin_read_byte(AladdinState *s, hwaddr offset)
{
    if (s->disabled) {
        return s->tsop_size ? s->tsop[offset & (s->tsop_size - 1)] : 0xFF;
    }
    uint32_t address = aladdin_address(s, offset);
    if (s->mode == FLASH_SOFTWARE_ID) {
        if ((address & 0xFFFFE) == 0) {
            return (address & 1) ? ALADDIN_DEVICE_ID : ALADDIN_MANUFACTURER_ID;
        }
        return 0xFF;
    }
    return s->flash[address];
}

static uint64_t aladdin_flash_read(void *opaque, hwaddr offset, unsigned size)
{
    AladdinState *s = opaque;
    uint64_t value = 0;
    for (unsigned i = 0; i < size; i++) {
        value |= (uint64_t)aladdin_read_byte(s, offset + i) << (8 * i);
    }
    return value;
}

static void aladdin_erase(AladdinState *s, uint32_t address, uint32_t unit, const char *what)
{
    uint32_t start = address & ~(unit - 1);
    if (!aladdin_writable(s, start)) {
        printf("aladdin_flash: %s erase at %06x refused (%s low)\n", what, start,
               start >= ALADDIN_FLASH_SIZE - ALADDIN_BLOCK_SIZE ? "TBL#" : "WP#");
    } else if (s->fail_sector >= start && s->fail_sector - start < unit) {
        printf("aladdin_flash: %s erase %06x failed (fail-sector)\n", what, start);
    } else {
        memset(s->flash + start, 0xFF, s->tearing ? unit / 2 : unit);    /* torn: the first half only */
        printf("aladdin_flash: %s erase %06x, %u bytes\n", what, start, unit);
    }
    fflush(stdout);
}

static void aladdin_save(void *opaque)
{
    AladdinState *s = opaque;
    FILE *f = fopen(s->save_file, "wb");
    if (f == NULL || fwrite(s->flash, 1, ALADDIN_FLASH_SIZE, f) != ALADDIN_FLASH_SIZE) {
        printf("aladdin_flash: could not save the flash to %s\n", s->save_file);
    }
    if (f != NULL) {
        fclose(f);
    }
    if (s->report_writes) {
        printf("aladdin_flash: %u write cycles\n", s->write_cycles);
    }
    fflush(stdout);
}

static void aladdin_write_cycle(void *opaque, hwaddr offset, uint64_t value, unsigned size);

/* cut-after-writes: counts the guest's write cycles and, at the chosen one, cuts the power: that cycle lost (or, with
 * cut-tear, half applied), the flash saved as it is, the machine shut down. Nothing after it reaches the flash. */
static void aladdin_flash_write(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    AladdinState *s = opaque;
    if (s->powered_off) {
        return;
    }
    s->write_cycles++;
    if (s->cut_after_writes == 0 || s->write_cycles != s->cut_after_writes) {
        aladdin_write_cycle(opaque, offset, value, size);
        return;
    }
    if (s->cut_tear) {
        s->tearing = true;
        aladdin_write_cycle(opaque, offset, value, size);
        s->tearing = false;
    }
    s->powered_off = true;
    /* The flash comes back from a power cut reading its array: no command half entered. */
    s->mode = FLASH_READ;
    s->cycle = 1;
    s->program_next = false;
    s->erase_armed = false;
    printf("aladdin_flash: power cut at write cycle %u (%06" HWADDR_PRIx " = %02" PRIx64 ", %s)\n", s->write_cycles, offset, value,
           s->cut_tear ? "torn" : "lost");
    if (s->save_timer) {
        timer_del(s->save_timer);
        aladdin_save(s);
    }
    fflush(stdout);
    qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
}

static void aladdin_write_cycle(void *opaque, hwaddr offset, uint64_t value, unsigned size)
{
    AladdinState *s = opaque;
    if (s->save_timer) {
        timer_mod(s->save_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 500);
    }
    if (s->disabled || size != 1) {
        return;         /* the LPC flash takes byte writes only */
    }
    uint32_t address = aladdin_address(s, offset);
    uint32_t command = address & 0xFFFF;
    uint8_t data = (uint8_t)value;

    if (s->program_next) {
        s->program_next = false;
        if (aladdin_writable(s, address)) {
            s->flash[address] &= s->tearing ? (data | 0xF0) : data;  /* only clears bits; torn: the low four only */
        } else {
            static int refused;
            if (refused++ < 8) {
                printf("aladdin_flash: program at %06x refused (%s low)\n", address,
                       address >= ALADDIN_FLASH_SIZE - ALADDIN_BLOCK_SIZE ? "TBL#" : "WP#");
                fflush(stdout);
            }
        }
        return;
    }
    if (data == 0xF0 && s->cycle != 3) {
        s->mode = FLASH_READ;               /* software ID exit, at any address */
        s->cycle = 1;
        s->erase_armed = false;
        return;
    }
    switch (s->cycle) {
    case 1:
    case 4:
        s->cycle = (command == 0x5555 && data == 0xAA) ? s->cycle + 1 : 1;
        if (s->cycle == 1) {
            s->erase_armed = false;
        }
        break;
    case 2:
    case 5:
        s->cycle = (command == 0x2AAA && data == 0x55) ? s->cycle + 1 : 1;
        if (s->cycle == 1) {
            s->erase_armed = false;
        }
        break;
    case 3:
        s->cycle = 1;
        if (command != 0x5555) {
            break;
        }
        if (data == 0xA0) {
            s->program_next = true;
        } else if (data == 0x90) {
            s->mode = FLASH_SOFTWARE_ID;
        } else if (data == 0xF0) {
            s->mode = FLASH_READ;
        } else if (data == 0x80) {
            s->erase_armed = true;
            s->cycle = 4;
        }
        break;
    case 6:
        s->cycle = 1;
        if (s->erase_armed && data == 0x30) {
            aladdin_erase(s, address, ALADDIN_SECTOR_SIZE, "sector");
        } else if (s->erase_armed && data == 0x50) {
            aladdin_erase(s, address, ALADDIN_BLOCK_SIZE, "block");
        }
        s->erase_armed = false;
        break;
    }
}

static const MemoryRegionOps aladdin_flash_ops = {
    .read = aladdin_flash_read,
    .write = aladdin_flash_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

/* The CPLD's power-up values, from the VHDL's declarations: the pads choose, chip on, not killed. */
static void aladdin_power_on(AladdinState *s)
{
    s->register_control = false;
    s->bank_select = 3;
    s->disabled = false;
    s->killed = false;
}

/* A warm reset is the LPC reset: the CPLD keeps its registers. A power cycle or a host reset powers it up again.
 * Either way the flash leaves any command mode. */
static void aladdin_reset(DeviceState *dev)
{
    AladdinState *s = ALADDIN_DEVICE(dev);
    if (!xbox_smc_take_warm_reset()) {
        aladdin_power_on(s);
    }
    s->mode = FLASH_READ;
    s->cycle = 1;
    s->program_next = false;
    s->erase_armed = false;
    printf("aladdin_reset: reset, %s%s\n", s->disabled ? "chip off (the console's own flash)" : aladdin_bank_name(s),
           s->register_control ? "" : " (the pads' choice)");
    fflush(stdout);
}

static void aladdin_realize(DeviceState *dev, Error **errp)
{
    AladdinState *s = ALADDIN_DEVICE(dev);
    ISADevice *isa = ISA_DEVICE(dev);

    if (s->size != ALADDIN_FLASH_SIZE) {
        error_setg(errp, "modchip-aladdin: size %u: only the 1 MiB build (1048576) is modelled", s->size);
        return;
    }
    if (!s->rom_file || !*s->rom_file) {
        error_setg(errp, "modchip-aladdin: rom-path is required");
        return;
    }
    s->flash = g_malloc(ALADDIN_FLASH_SIZE);
    int fd = qemu_open(s->rom_file, O_RDONLY | O_BINARY, errp);
    if (fd < 0) {
        return;
    }
    ssize_t got = read(fd, s->flash, ALADDIN_FLASH_SIZE);
    close(fd);
    if (got != ALADDIN_FLASH_SIZE) {
        error_setg(errp, "modchip-aladdin: %s holds %zd bytes, not 1 MiB", s->rom_file, got);
        return;
    }
    if (s->save_file && *s->save_file) {
        s->save_timer = timer_new_ms(QEMU_CLOCK_REALTIME, aladdin_save, s);
        aladdin_save(s);
    }

    s->tsop = g_malloc(ALADDIN_TSOP_MAX_SIZE);
    s->tsop_size = 0;
    if (s->tsop_file && *s->tsop_file) {
        int tfd = qemu_open(s->tsop_file, O_RDONLY | O_BINARY, errp);
        if (tfd < 0) {
            return;
        }
        got = read(tfd, s->tsop, ALADDIN_TSOP_MAX_SIZE);
        close(tfd);
        if (got != 256 * 1024 && got != 512 * 1024 && got != ALADDIN_TSOP_MAX_SIZE) {
            error_setg(errp, "modchip-aladdin: tsop-path must be 256 KiB, 512 KiB or 1 MiB");
            return;
        }
        s->tsop_size = (uint32_t)got;
    }

    modchip_enabled = true;
    aladdin_power_on(s);
    s->mode = FLASH_READ;
    s->cycle = 1;

    /* No MCPX boot ROM: the flash window covers the whole 16 MiB, reset vector included. */
    Error *err = NULL;
    memory_region_init_rom_device(&s->flash_mem, OBJECT(s), &aladdin_flash_ops, s, "aladdin.bios", ALADDIN_ROM_SIZE, &err);
    if (err) {
        error_propagate(errp, err);
        return;
    }
    memory_region_rom_device_set_romd(&s->flash_mem, false);
    memory_region_add_subregion(rom_memory__, ALADDIN_ROM_START, &s->flash_mem);

    memory_region_init_io(&s->io, OBJECT(s), &aladdin_io_ops, s, "aladdin.io", ALADDIN_IO_SIZE);
    isa_register_ioport(isa, &s->io, ALADDIN_IO_BASE);

    printf("aladdin_realize: 1 MiB, power-on %s, WP# %s, TBL# %s, TSOP %s\n", aladdin_bank_name(s),
           s->wp ? "high" : "LOW", s->tbl ? "high" : "LOW", s->tsop_size ? s->tsop_file : "none");
    fflush(stdout);
}

static const Property aladdin_properties[] = {
    DEFINE_PROP_STRING("rom-path", AladdinState, rom_file),
    DEFINE_PROP_STRING("tsop-path", AladdinState, tsop_file),
    DEFINE_PROP_UINT32("size", AladdinState, size, ALADDIN_FLASH_SIZE),
    DEFINE_PROP_BOOL("pad-h0", AladdinState, pad_h0, false),
    DEFINE_PROP_BOOL("pad-bt", AladdinState, pad_bt, false),
    DEFINE_PROP_BOOL("wp", AladdinState, wp, true),
    DEFINE_PROP_BOOL("tbl", AladdinState, tbl, true),
    DEFINE_PROP_UINT32("fail-sector", AladdinState, fail_sector, 0xFFFFFFFF),
    DEFINE_PROP_STRING("save-path", AladdinState, save_file),
    DEFINE_PROP_UINT32("cut-after-writes", AladdinState, cut_after_writes, 0),
    DEFINE_PROP_BOOL("cut-tear", AladdinState, cut_tear, false),
    DEFINE_PROP_BOOL("report-writes", AladdinState, report_writes, false),
};

static const VMStateDescription vmstate_aladdin = {
    .name = "modchip-aladdin",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_END_OF_LIST()
    }
};

static void aladdin_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = aladdin_realize;
    device_class_set_legacy_reset(dc, aladdin_reset);
    dc->vmsd = &vmstate_aladdin;
    device_class_set_props(dc, aladdin_properties);
}

static const TypeInfo aladdin_type_info = {
    .name = "modchip-aladdin",
    .parent = TYPE_ISA_DEVICE,
    .instance_size = sizeof(AladdinState),
    .class_init = aladdin_class_init,
};

static void aladdin_register_types(void)
{
    type_register_static(&aladdin_type_info);
}

type_init(aladdin_register_types)
