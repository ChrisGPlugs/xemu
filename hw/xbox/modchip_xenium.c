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

#include "qemu/osdep.h"
#include "qemu/option.h"
#include "qemu/datadir.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "system/system.h"
#include "hw/hw.h"
#include "hw/loader.h"
#include "hw/char/serial.h"
#include "hw/isa/isa.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "qemu/notify.h"
#include "exec/translation-block.h"
#include "exec/target_page.h"

/* smbus_xbox_smc.c: was the reset in progress requested as a warm reset? */
bool xbox_smc_take_warm_reset(void);

#define XENIUM_REGISTER_BASE 0xEE
#define XENIUM_REGISTER0 0
#define XENIUM_REGISTER1 1

/* Debug verbosity as a bitmask, so the two channels are independent:
 *   bit 0 (0x1) GENERAL - general modchip logging (DPRINTF): IO registers,
 *               memory mapping, per-access chatter. This is the "everything
 *               else" firehose.
 *   bit 1 (0x2) FLASH   - detailed flash-transaction logging (XFLOG): command
 *               decode, state transitions, program/erase, persistence. This is
 *               the channel for debugging guest BIOS flashing.
 * Combine as needed:  0x0 silent, 0x1 general only, 0x2 flash only, 0x3 both.
 * FLASH is routed to stderr and flushed so it survives the windowed build - run
 * xemu-modchip.exe from a console (or redirect 2> flash.log) to capture it. */
#define XENIUM_DEBUG_LEVEL 0x0

#if (XENIUM_DEBUG_LEVEL & 0x1)
# define DPRINTF(format, ...) printf(format, ## __VA_ARGS__)
#else
# define DPRINTF(format, ...) do { } while (0)
#endif

#if (XENIUM_DEBUG_LEVEL & 0x2)
# define XFLOG(fmt, ...) do { \
        fprintf(stderr, "[xenium-flash] " fmt "\n", ## __VA_ARGS__); \
        fflush(stderr); \
    } while (0)
#else
# define XFLOG(fmt, ...) do { } while (0)
#endif

#define XENIUM_FLASH_MANUF_ID (0x01)
#define XENIUM_FLASH_DEV_ID (0xC4)
#define XENIUM_FLASH_SIZE (2 * 1024 * 1024)
#define XENIUM_MAX_BANK_SIZE (1024 * 1024)

/* After the last flash write/erase, wait this long with no further activity
 * before persisting the image back to the ROM file. Debouncing coalesces the
 * thousands of byte-program cycles of a bank flash into a single disk write. */
#define XENIUM_FLASH_FLUSH_DELAY_MS 2000
#define MCPX_SIZE (512)

extern MemoryRegion *rom_memory__; //FIXME

/* True when the Xenium modchip is active. Set early by the machine setup (vl.c)
 * so the normal BIOS flash init is skipped, and also on device realize. Gates
 * the NV2A hooks (PRMCIO detection, PCRTC banking) so stock behaviour is used
 * when the modchip is disabled. */
bool xenium_enabled = false;

extern bool modchip_enabled;

uint8_t xenium_raw[XENIUM_FLASH_SIZE];
uint8_t mcpx_raw[MCPX_SIZE];
/* The console's own flash (the TSOP), which bank 0 hands the LPC bus to: property "tsop-path". */
#define TSOP_MAX_SIZE (1024 * 1024)
static uint8_t tsop_raw[TSOP_MAX_SIZE];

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

typedef enum {
    XENIUM_MEMORY_STATE_NORMAL,
    XENIUM_MEMORY_STATE_CFI,
    XENIUM_MEMORY_STATE_AUTOSELECT,
    XENIUM_MEMORY_STATE_SECTOR_ERASE,
    XENIUM_MEMORY_STATE_WRITE,
} XeniumMemoryState;

G_GNUC_UNUSED static const char *xenium_state_name(XeniumMemoryState st)
{
    switch (st) {
        case XENIUM_MEMORY_STATE_NORMAL:       return "NORMAL";
        case XENIUM_MEMORY_STATE_CFI:          return "CFI";
        case XENIUM_MEMORY_STATE_AUTOSELECT:   return "AUTOSELECT";
        case XENIUM_MEMORY_STATE_SECTOR_ERASE: return "SECTOR_ERASE";
        case XENIUM_MEMORY_STATE_WRITE:        return "WRITE";
    }
    return "?";
}

typedef struct XeniumState {
    ISADevice dev;
    SysBusDevice dev_sysbus;
    MemoryRegion io;
    MemoryRegion flash_mem;

    // SPI
    bool sck;
    bool cs;
    bool mosi;
    bool miso_1;    // pin 1
    bool miso_4;    // pin 4

    unsigned char led;              // XXXXXBGR
    unsigned short bank_control;    // determines flash address mask

    bool recovery;  // 0 is active
    bool recovery_switch; // property "recovery": the switch is set, so every reset starts bank 10

    char *rom_file;
    char *tsop_file;        // property "tsop-path": the TSOP's image (256 KiB to 1 MiB), mirrored; none: an erased TSOP
    uint32_t tsop_size;     // its size, a power of two
    char *save_file;        // property "save-path": the flash written here, whole, half a second after its last write (for tests),
                            // instead of back to rom-path
    QEMUTimer *save_timer;
    uint32_t fail_sector;   // property "fail-sector": a flash address whose sector will not erase (a worn sector, for tests); 0xFFFFFFFF none
    bool genuine;           // property "genuine": a model of a genuine Xenium's lock: the flash protects 0x1C0000-0x1FFFFF
    uint32_t refused_at;    // the last sector a protected program was refused in (one message per sector)
    uint32_t misdirect_sector;  // property "misdirect-sector": erases and programs in the sector holding this address
    uint32_t misdirect_to;      // land at the same offset from "misdirect-to" instead (tests a write that goes astray)
    bool tsop_boot;         // bank 0 was chosen: as OpenXenium's TSOPBOOT latch, the CPLD ignores the LPC bus until power-off
    uint32_t boot_bank;     // property "boot-bank": the bank at power-on instead of the bootloader's (0: the TSOP boots, for a
                            // BIOS in tsop-path, as a console whose Xenium boots its own flash); 0xFFFFFFFF: as the CPLD does
    XeniumMemoryState flash_state;
    unsigned char flash_cycle;

    // Deferred (debounced) write-back of the flash image to rom_file
    QEMUTimer *flush_timer;
    Notifier exit_notifier;
    bool flash_dirty;

    // The page holding the MCPX boot ROM; NULL when no boot ROM is configured
    MemoryRegion *mcpx_mem;
} XeniumState;

#define XENIUM_DEVICE(obj) \
    OBJECT_CHECK(XeniumState, (obj), "modchip-xenium")

static void xenium_io_write(void *opaque, hwaddr addr, uint64_t val,
                               unsigned int size)
{
    XeniumState *s = opaque;

    DPRINTF("%s: Write 0x%llX to IO register 0x%llX\n",
        __func__, val, XENIUM_REGISTER_BASE + addr);

    if (s->tsop_boot) {
        DPRINTF("%s: TSOP boot: the Xenium ignores the bus\n", __func__);
        return;
    }

    switch(addr) {
        case XENIUM_REGISTER0:
            assert((val >> 3) == 0);    // un-known/used
            s->led = val;
            DPRINTF("%s: Set LED color(s) to %d\n", __func__, s->led);
            XFLOG("IO write reg0 (LED) = 0x%02x", (uint8_t)val);
        break;
        case XENIUM_REGISTER1: {
            assert((val & (1 << 7)) == 0);    // un-known/used
            s->sck = val & (1 << 6);
            s->cs = val & (1 << 5);
            s->mosi = val & (1 << 4);
            s->bank_control = val & 0xF;
            if (s->bank_control >= ARRAY_SIZE(XeniumBank)) {
                XFLOG("IO BANK 0x%x OUT OF RANGE (max %u) - clamping to 0",
                      s->bank_control, (unsigned)ARRAY_SIZE(XeniumBank) - 1);
                s->bank_control = 0;
            }
            G_GNUC_UNUSED unsigned int flash_off  = XeniumBank[s->bank_control].offset;
            G_GNUC_UNUSED unsigned int flash_size = XeniumBank[s->bank_control].size;
            DPRINTF("%s: Set Bank to %d, Offset: %08x, Size: %d bytes\n", __func__, s->bank_control,
                                                                          flash_off, flash_size);
            XFLOG("IO write reg1=0x%02x -> BANK=%u off=0x%06x size=%uK  sck=%d cs=%d mosi=%d",
                  (uint8_t)val, s->bank_control, flash_off, flash_size / 1024,
                  s->sck, s->cs, s->mosi);
            if (s->bank_control == 0) {
                /* OpenXenium: bank 0 sets TSOPBOOT at the next LPC cycle; the CPLD then stops decoding the bus
                 * (memory and I/O alike) and releases D0 until it loses power. */
                s->tsop_boot = true;
                DPRINTF("%s: TSOP boot: the console's own flash from now on, until power-off\n", __func__);
            }
        } break;
        default: assert(false);
    }
}

static uint64_t xenium_io_read(void *opaque, hwaddr addr, unsigned int size)
{
    XeniumState *s = opaque;
    uint32_t val = 0;

    if (s->tsop_boot) {
        return 0xFF;    // nothing answers: the Xenium ignores the bus
    }

    switch(addr) {
        case XENIUM_REGISTER0:
            val = 0x55;     // genuine xenium!
        break;
        case XENIUM_REGISTER1:
            val = (s->recovery << 7) |
                (s->miso_1 << 5) |
                (s->miso_4 << 4) |
                s->bank_control;
        break;
        default: assert(false);
    }

    DPRINTF("%s: Read 0x%X from IO register 0x%llX\n",
        __func__, val, XENIUM_REGISTER_BASE + addr);

    XFLOG("IO read reg%u = 0x%02x  (recovery=%d miso1=%d miso4=%d bank=%u)",
          (unsigned)addr, val, s->recovery, s->miso_1, s->miso_4, s->bank_control);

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

/* Persist the in-memory flash image back to the backing ROM file. Invoked from
 * the debounce timer a short time after the last write/erase, and again from an
 * exit notifier so a flash issued just before quitting is not lost. With
 * save-path the image goes there instead, and the ROM file stays as it was. */
static void xenium_flash_flush(XeniumState *s)
{
    if (s->save_timer != NULL) {
        return;
    }
    if (!s->flash_dirty || s->rom_file == NULL || *s->rom_file == '\0') {
        return;
    }

    int fd = qemu_open(s->rom_file, O_WRONLY | O_BINARY, NULL);
    if (fd < 0) {
        fprintf(stderr, "xenium: could not open '%s' to persist flash\n", s->rom_file);
        return;
    }

    ssize_t written = write(fd, xenium_raw, XENIUM_FLASH_SIZE);
    close(fd);

    if (written != (ssize_t)XENIUM_FLASH_SIZE) {
        fprintf(stderr, "xenium: short write persisting flash to '%s' (%zd/%d)\n",
                s->rom_file, written, XENIUM_FLASH_SIZE);
        return;
    }

    s->flash_dirty = false;
    DPRINTF("%s Flash image persisted to '%s'\n", __func__, s->rom_file);
    XFLOG("PERSIST wrote %d bytes back to '%s'", XENIUM_FLASH_SIZE, s->rom_file);
}

static void xenium_flash_flush_cb(void *opaque)
{
    xenium_flash_flush((XeniumState *)opaque);
}

static void xenium_flash_exit_notify(Notifier *n, void *opaque)
{
    XeniumState *s = container_of(n, XeniumState, exit_notifier);
    xenium_flash_flush(s);
}

/* Mark the flash image modified and (re)arm the debounce timer. */
static void xenium_flash_mark_dirty(XeniumState *s)
{
    s->flash_dirty = true;
    if (s->flush_timer) {
        timer_mod(s->flush_timer,
            qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + XENIUM_FLASH_FLUSH_DELAY_MS);
    }
}

/* The genuine model: sectors from 0x1C0000 up are protected, as the flash's sector protection would hold them. An
 * erase or program there ends at once and changes nothing; autoselect reports them protected. An approximation of the
 * real chip's lock, for tests: the real rules come from OMOS's diagnostic on a genuine Xenium. */
#define XENIUM_GENUINE_PROTECTED_START 0x1C0000
static bool xenium_protected(XeniumState *s, uint32_t addr)
{
    return s->genuine && addr >= XENIUM_GENUINE_PROTECTED_START;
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
    static uint32_t told = 0xFFFFFFFF;
    if (told != start) {
        printf("xenium_flash: writes to sector %06x land at %06x (misdirect)\n", start, s->misdirect_to);
        fflush(stdout);
        told = start;
    }
    return to < XENIUM_FLASH_SIZE ? to : addr;
}

static uint64_t flash_read(void *opaque, hwaddr offset, unsigned size)
{
    XeniumState *s = opaque;
    if (s->tsop_boot) {
        /* The TSOP answers: its image mirrored over the window (erased when there is none). */
        uint64_t v = 0;
        for (unsigned i = 0; i < size; i++) {
            uint8_t b = s->tsop_size ? tsop_raw[(offset + i) & (s->tsop_size - 1)] : 0xFF;
            v |= (uint64_t)b << (8 * i);
        }
        return v;
    }
    if(s->flash_state == XENIUM_MEMORY_STATE_NORMAL) {
        //Handle mirroring
        offset %= XeniumBank[s->bank_control].size;
        //Handle banking
        offset |= XeniumBank[s->bank_control].offset;
        if (size == 1) {
            uint8_t *flash_mem = (uint8_t *)xenium_raw;
            return flash_mem[offset];
        }
        else if (size == 2) {
            uint16_t *flash_mem = (uint16_t *)xenium_raw;
            return flash_mem[offset/2];
        }
        else if (size == 4) {
            uint32_t *flash_mem = (uint32_t *)xenium_raw;
            return flash_mem[offset/4];
        }
        else {
            DPRINTF("%s Unsupported read len %d\n", __FUNCTION__, size);
            assert(0);
        }
    }

    DPRINTF("%s offset: %08x size: %d\n", __FUNCTION__, (uint32_t)offset, size);
    XFLOG("READ   state=%s off=0x%06x size=%u", xenium_state_name(s->flash_state),
          (uint32_t)offset, size);

    if(s->flash_state == XENIUM_MEMORY_STATE_CFI) {
        uint8_t cfi = XeniumFlashCFI[(size == 1 ? offset : offset << 1) % sizeof(XeniumFlashCFI)];
        XFLOG("READ   CFI[0x%02x] -> 0x%02x", (uint32_t)offset, cfi);
        return cfi;
    }

    if(s->flash_state == XENIUM_MEMORY_STATE_AUTOSELECT) {
        /* Byte mode: the low address bits pick the field; 04h is the protect status of the sector the high bits address. */
        uint32_t addr = (uint32_t)(offset % XeniumBank[s->bank_control].size) | XeniumBank[s->bank_control].offset;
        switch (offset & 0xFF) {
            case 0:
                DPRINTF("%s Sending Manufacturer ID %02x\n", __FUNCTION__, XENIUM_FLASH_MANUF_ID);
                XFLOG("READ   AUTOSELECT manufacturer id -> 0x%02x", XENIUM_FLASH_MANUF_ID);
                return XENIUM_FLASH_MANUF_ID;
            // The flash driver reads the device ID at byte offset 1
            // (manuf=lpcMemMap[0]; devid=lpcMemMap[1]); offset 2 is accepted
            // too for the x16-style autoselect convention.
            case 1:
            case 2:
                DPRINTF("%s Sending Device ID %02x\n", __FUNCTION__, XENIUM_FLASH_DEV_ID);
                XFLOG("READ   AUTOSELECT device id (off %u) -> 0x%02x", (uint32_t)offset, XENIUM_FLASH_DEV_ID);
                return XENIUM_FLASH_DEV_ID;
            case 4:
                return xenium_protected(s, addr) ? 1 : 0;
        }
        DPRINTF("%s Invalid Chip ID offset: %08x\n", __FUNCTION__, (uint32_t)offset);
        XFLOG("READ   AUTOSELECT unknown offset 0x%06x -> 0x00", (uint32_t)offset);
    }

    return 0;
}

static void xenium_save(void *opaque)
{
    XeniumState *s = opaque;
    FILE *f = fopen(s->save_file, "wb");
    if (f == NULL || fwrite(xenium_raw, 1, XENIUM_FLASH_SIZE, f) != XENIUM_FLASH_SIZE) {
        printf("xenium_flash: could not save the flash to %s\n", s->save_file);
    }
    if (f != NULL) {
        fclose(f);
    }
    fflush(stdout);
}

static void flash_write(void *opaque, hwaddr offset, uint64_t value,
        unsigned int size)
{
    XeniumState *s = opaque;
    if (s->save_timer) {
        timer_mod(s->save_timer, qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + 500);
    }

    DPRINTF("%s offset: %08x value: %02x size: %d, cycle: %d\n", __FUNCTION__, (uint32_t)offset, (uint8_t)value, size, s->flash_cycle);
    XFLOG("WRITE  off=0x%06x val=0x%02x size=%u  [state=%s cycle=%u bank=%u]",
          (uint32_t)offset, (uint8_t)value, size,
          xenium_state_name(s->flash_state), s->flash_cycle, s->bank_control);

    if (s->tsop_boot) {
        return;     // the TSOP is write-protected here; the Xenium's flash is out of reach
    }

    // A data-program cycle takes priority over command decoding: while in the
    // WRITE state the next access programs a flash byte and must not be
    // re-parsed as a command. In particular data byte 0xF0 written to offset 0
    // is real flash data here, not a reset - checking reset first would silently
    // drop that byte and hang the guest's program-verify poll.
    if (s->flash_state == XENIUM_MEMORY_STATE_WRITE)
    {
        DPRINTF("%s Flash Write offset = %08x, value %02x\n", __FUNCTION__, (uint32_t)offset, (uint8_t)value);

        //Handle mirroring
        offset %= XeniumBank[s->bank_control].size;
        //Handle banking
        offset |= XeniumBank[s->bank_control].offset;
        offset = xenium_misdirect(s, (uint32_t)offset);
        /* Programming only clears bits, as on the chip: erasing is the only way back to 1. */
        if (xenium_protected(s, (uint32_t)offset)) {
            uint32_t start, length;
            xenium_flash_sector((uint32_t)offset, &start, &length);
            if (s->refused_at != start) {
                printf("xenium_flash: program in sector %06x refused (genuine: protected)\n", start);
                fflush(stdout);
                s->refused_at = start;
            }
        }
        else if (size == 1) {
            uint8_t *flash_mem = (uint8_t *)xenium_raw;
            G_GNUC_UNUSED uint8_t old = flash_mem[offset];
            flash_mem[offset] &= (uint8_t)value;
            XFLOG("PROGRAM abs=0x%06x  0x%02x -> 0x%02x%s", (uint32_t)offset, old, (uint8_t)value,
                  (~old & (uint8_t)value) ? "   (cannot set 1 bits: needs prior erase)" : "");
        }
        else if (size == 2) {
            uint16_t *flash_mem = (uint16_t *)xenium_raw;
            flash_mem[offset/2] &= (uint16_t)value;
            XFLOG("PROGRAM abs=0x%06x  16-bit 0x%04x", (uint32_t)offset, (uint16_t)value);
        }
        else if (size == 4) {
            uint32_t *flash_mem = (uint32_t *)xenium_raw;
            flash_mem[offset/4] &= (uint32_t)value;
            XFLOG("PROGRAM abs=0x%06x  32-bit 0x%08x", (uint32_t)offset, (uint32_t)value);
        }
        else {
            DPRINTF("%s Unsupported write len %d\n", __FUNCTION__, size);
            assert(0);
        }

        xenium_flash_mark_dirty(s);

        s->flash_state = XENIUM_MEMORY_STATE_NORMAL;
        s->flash_cycle = 1;
        return;
    }

    // Reset (exits CFI / Autoselect and aborts an in-progress command sequence)
    if(offset == 0x00 && value == 0xF0 && size == 1) {
        DPRINTF("%s Flash Reset (Entering Normal flash state)\n", __FUNCTION__);
        XFLOG("CMD    reset (F0) -> NORMAL");

        s->flash_state = XENIUM_MEMORY_STATE_NORMAL;
        s->flash_cycle = 1;
        return;
    }

    // Command / unlock addresses are decoded on the low 12 bits only, so both
    // the 16-bit (0xAAAA / 0x5555) and short 12-bit (0xAAA / 0x555) unlock
    // address conventions are accepted (0xAAAA & 0xFFF == 0xAAA, etc.).
    hwaddr cmd = offset & 0xFFF;

    switch (s->flash_cycle)
    {
        case 1:
            // Enter CFI Mode
            if(cmd == 0xAA && value == 0x98 && size == 1) {
                DPRINTF("%s Entering CFI Mode flash state\n", __FUNCTION__);
                XFLOG("CMD    CFI query (98) -> CFI state");

                s->flash_state = XENIUM_MEMORY_STATE_CFI;
            }
            else if(cmd == 0xAAA && value == 0xAA && size == 1) {
                XFLOG("CMD    unlock 1/2 ok (AA@AAAA) -> cycle 2");
                s->flash_cycle++;
            }
            else {
                DPRINTF("%s Unimplemented Flash command\n", __FUNCTION__);
                XFLOG("CMD    UNEXPECTED at cycle 1: val=0x%02x off=0x%06x size=%u"
                      " (want AA@0xAAA/0xAAAA or 98@0xAA)", (uint8_t)value, (uint32_t)offset, size);
            }
            break;
        case 2:
            if(cmd == 0x555 && value == 0x55 && size == 1) {
                XFLOG("CMD    unlock 2/2 ok (55@5555) -> cycle 3");
                s->flash_cycle++;
            }
            else {
                DPRINTF("%s Unimplemented Flash command\n", __FUNCTION__);
                XFLOG("CMD    UNEXPECTED at cycle 2: val=0x%02x off=0x%06x size=%u"
                      " (want 55@0x555/0x5555) - resetting sequence", (uint8_t)value, (uint32_t)offset, size);
                s->flash_cycle = 1;
            }
            break;
        case 3:
            if(cmd == 0xAAA && value == 0x80 && size == 1) {
                XFLOG("CMD    erase setup (80) -> cycle 4");
                s->flash_cycle++;
            }
            else if(cmd == 0xAAA && value == 0x90 && size == 1) {
                DPRINTF("%s Entering Autoselect Mode flash state\n", __FUNCTION__);
                XFLOG("CMD    autoselect (90) -> AUTOSELECT state");

                s->flash_state = XENIUM_MEMORY_STATE_AUTOSELECT;
            }
            else if(cmd == 0xAAA && value == 0xA0 && size == 1) {
                DPRINTF("%s Entering flash write state\n", __FUNCTION__);
                XFLOG("CMD    program (A0) -> WRITE state (next access is the data byte)");

                s->flash_state = XENIUM_MEMORY_STATE_WRITE;
            }
            else {
                DPRINTF("%s Unimplemented Flash command\n", __FUNCTION__);
                XFLOG("CMD    UNEXPECTED at cycle 3: val=0x%02x off=0x%06x size=%u"
                      " (want 80/90/A0@0xAAA/0xAAAA) - resetting sequence",
                      (uint8_t)value, (uint32_t)offset, size);
                s->flash_cycle = 1;
            }
            break;
        case 4:
            if(cmd == 0xAAA && value == 0xAA && size == 1) {
                XFLOG("CMD    erase unlock 1/2 ok (AA@AAAA) -> cycle 5");
                s->flash_cycle++;
            }
            else {
                XFLOG("CMD    UNEXPECTED at cycle 4: val=0x%02x off=0x%06x size=%u"
                      " (want AA@0xAAA/0xAAAA) - resetting sequence", (uint8_t)value, (uint32_t)offset, size);
                s->flash_cycle = 1;
            }
            break;
        case 5:
            if(cmd == 0x555 && value == 0x55 && size == 1) {
                XFLOG("CMD    erase unlock 2/2 ok (55@5555) -> cycle 6 (await 0x30 confirm)");
                s->flash_cycle++;
            }
            else {
                XFLOG("CMD    UNEXPECTED at cycle 5: val=0x%02x off=0x%06x size=%u"
                      " (want 55@0x555/0x5555) - resetting sequence", (uint8_t)value, (uint32_t)offset, size);
                s->flash_cycle = 1;
            }
            break;
        case 6:
            if(value == 0x30 && size == 1) {
                /* The sector holding the address the bank maps this offset to. */
                uint32_t addr = (uint32_t)(offset % XeniumBank[s->bank_control].size) | XeniumBank[s->bank_control].offset;
                addr = xenium_misdirect(s, addr);
                uint32_t start, length;
                xenium_flash_sector(addr, &start, &length);
                if (s->fail_sector >= start && s->fail_sector - start < length) {
                    printf("xenium_flash: sector erase %06x failed (fail-sector)\n", start);
                    fflush(stdout);
                } else if (xenium_protected(s, start)) {
                    printf("xenium_flash: sector erase %06x refused (genuine: protected)\n", start);
                    fflush(stdout);
                } else {
                    memset(xenium_raw + start, 0xFF, length);
                }
                DPRINTF("%s Sector Erase: flash %06x, %u bytes\n", __FUNCTION__, start, length);
                XFLOG("CMD    sector-erase confirm (30) bank-rel 0x%06x -> sector 0x%06x size=%uK",
                      (uint32_t)offset, start, length / 1024);
                xenium_flash_mark_dirty(s);

                // Erase completes immediately; return to normal so the guest's
                // toggle / read-back poll sees the erased (0xFF) sector and exits.
                s->flash_state = XENIUM_MEMORY_STATE_NORMAL;
                s->flash_cycle = 1;
            }
            else if(cmd == 0xAAA && value == 0x10 && size == 1) {
                /* A chip erase skips protected sectors, as the chip does. */
                memset(xenium_raw, 0xFF, s->genuine ? XENIUM_GENUINE_PROTECTED_START : XENIUM_FLASH_SIZE);
                DPRINTF("%s Chip Erase\n", __FUNCTION__);
                XFLOG("CMD    chip-erase confirm (10)");
                xenium_flash_mark_dirty(s);
                s->flash_state = XENIUM_MEMORY_STATE_NORMAL;
                s->flash_cycle = 1;
            }
            else {
                XFLOG("CMD    UNEXPECTED at cycle 6: val=0x%02x off=0x%06x size=%u"
                      " (want 30 or 10@0xAAA/0xAAAA) - resetting sequence", (uint8_t)value, (uint32_t)offset, size);
                s->flash_cycle = 1;
            }
            break;
    }
}

static const MemoryRegionOps xenium_flash_ops = {
    .read = flash_read,
    .write = flash_write,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

#define ROM_START 0xFF000000
#define ROM_AREA  0x01000000
#define MCPX_PAGE_SIZE 4096u  /* unsigned: its negative is an address in the 4 GiB space */

/* Fill the boot ROM's page: the boot ROM in its last 512 bytes and, below it,
 * what the flash presents there in the current bank. */
static void xenium_prime_mcpx_page(XeniumState *s)
{
    if (s->mcpx_mem == NULL) {
        return;
    }

    uint8_t *data = memory_region_get_ram_ptr(s->mcpx_mem);
    for (unsigned int i = 0; i < MCPX_PAGE_SIZE - MCPX_SIZE; i++) {
        hwaddr off = ROM_AREA - MCPX_PAGE_SIZE + i;
        if (s->tsop_boot) {
            data[i] = s->tsop_size ? tsop_raw[off & (s->tsop_size - 1)] : 0xFF;
            continue;
        }
        off %= XeniumBank[s->bank_control].size;
        off |= XeniumBank[s->bank_control].offset;
        data[i] = xenium_raw[off];
    }
    memcpy(data + MCPX_PAGE_SIZE - MCPX_SIZE, mcpx_raw, MCPX_SIZE);

    ram_addr_t ram = memory_region_get_ram_addr(s->mcpx_mem);
    tb_invalidate_phys_range(NULL, ram, ram + MCPX_PAGE_SIZE - 1);
    memory_region_set_dirty(s->mcpx_mem, 0, MCPX_PAGE_SIZE);
}

/* The CPLD's registers at power-on. */
static void xenium_power_on(XeniumState *s)
{
    s->bank_control = s->recovery_switch ? 10 : 1; // the recovery switch forces bank 10; else the bootloader
    s->recovery = !s->recovery_switch;             // 0xEF bit 7: 1 inactive
    s->led = 1;                                    // red
    s->tsop_boot = false;
    if (s->boot_bank != 0xFFFFFFFF) {
        s->bank_control = s->boot_bank;
        s->tsop_boot = s->boot_bank == 0;
        DPRINTF("%s: power-on bank %u%s\n", __func__, s->boot_bank, s->tsop_boot ? " (TSOP boot)" : "");
    }
}

/* The bank register survives a warm reset (that is how a slot is booted),
 * unless the recovery switch is set, which forces bank 10; a power cycle, or a
 * reset from the host UI, comes up on the bootloader. */
static void xenium_reset(DeviceState *dev)
{
    XeniumState *s = XENIUM_DEVICE(dev);

    if (!xbox_smc_take_warm_reset()) {
        xenium_power_on(s);
    } else if (s->recovery_switch && !s->tsop_boot) {  // TSOPBOOT outlives the LPC reset, and the switch then does nothing
        s->bank_control = 10;
    }
    s->flash_state = XENIUM_MEMORY_STATE_NORMAL;
    s->flash_cycle = 1;
    /* The LPC bridge shows the boot ROM again on every reset, and the bank may
     * have changed since the last one. */
    xenium_prime_mcpx_page(s);
}

static void xenium_realize(DeviceState *dev, Error **errp)
{
    XeniumState *s = XENIUM_DEVICE(dev);
    ISADevice *isa = ISA_DEVICE(dev);
    Error *err = NULL;

    xenium_enabled = true;
    modchip_enabled = true;

    //Read Xenium Flash Dump (2MB file)
    int fd = qemu_open(s->rom_file, O_RDONLY | O_BINARY, NULL);
    assert(fd >= 0);
    read(fd, xenium_raw, XENIUM_FLASH_SIZE);
    close(fd);
    if (s->save_file && *s->save_file) {
        s->save_timer = timer_new_ms(QEMU_CLOCK_REALTIME, xenium_save, s);
        xenium_save(s);
    }

    //Read MCPX Dump (512 bytes)
    const char *bootrom_file =
        object_property_get_str(qdev_get_machine(), "bootrom", NULL);
    bool have_bootrom = false;

    if ((bootrom_file != NULL) && *bootrom_file) {
        char *filename = qemu_find_file(QEMU_FILE_TYPE_BIOS, bootrom_file);
        assert(filename);

        /* Read in MCPX ROM over last 512 bytes of BIOS data */
        int fd = qemu_open(filename, O_RDONLY | O_BINARY, NULL);
        assert(fd >= 0);
        have_bootrom = read(fd, mcpx_raw, MCPX_SIZE) == MCPX_SIZE;
        close(fd);
        g_free(filename);
    }

    // The TSOP's image: 256 KiB, 512 KiB or 1 MiB, mirrored over the window as a smaller chip is.
    s->tsop_size = 0;
    if (s->tsop_file && *s->tsop_file) {
        int tfd = qemu_open(s->tsop_file, O_RDONLY | O_BINARY, NULL);
        assert(tfd >= 0);
        ssize_t got = read(tfd, tsop_raw, TSOP_MAX_SIZE);
        close(tfd);
        assert(got == 256 * 1024 || got == 512 * 1024 || got == TSOP_MAX_SIZE);
        s->tsop_size = (uint32_t)got;
    }
    DPRINTF("%s: TSOP %s, %u bytes\n", __func__, s->tsop_size ? s->tsop_file : "none (erased)", s->tsop_size);

    // default state
    if (s->boot_bank != 0xFFFFFFFF && s->boot_bank > 10) {
        error_setg(errp, "modchip-xenium: boot-bank must be 0-10");
        return;
    }
    xenium_power_on(s);
    s->flash_state = XENIUM_MEMORY_STATE_NORMAL; // Default flash state
    s->flash_cycle = 1;                          // Flash command cycle tracker

    // Deferred flash persistence: a debounce timer writes the image back to the
    // ROM file ~2s after the last write, and an exit notifier flushes any
    // pending changes when xemu quits.
    s->flash_dirty = false;
    s->flush_timer = timer_new_ms(QEMU_CLOCK_REALTIME, xenium_flash_flush_cb, s);
    s->exit_notifier.notify = xenium_flash_exit_notify;
    qemu_add_exit_notifier(&s->exit_notifier);

    memory_region_init_rom_device(&s->flash_mem, OBJECT(s), &xenium_flash_ops, s, "xenium.bios", ROM_AREA, &err);
    memory_region_rom_device_set_romd(&s->flash_mem, false);

    //Setup memory aliases over the entire Flash ROM mapped region. (0xFF000000 to 0xFFFFFFFF)
    MemoryRegion *mr_bios = g_malloc(sizeof(MemoryRegion));
    assert(mr_bios != NULL);
    memory_region_init_alias(mr_bios, NULL, "xenium.bios.alias", &s->flash_mem, 0, ROM_AREA);
    memory_region_add_subregion(rom_memory__, ROM_START, mr_bios);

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
    if (have_bootrom) {
        s->mcpx_mem = g_malloc(sizeof(MemoryRegion));
        memory_region_init_ram(s->mcpx_mem, NULL, "xbox.mcpx", MCPX_PAGE_SIZE,
                               &err);
        memory_region_add_subregion_overlap(rom_memory__, -MCPX_PAGE_SIZE,
                                            s->mcpx_mem, 1);
    }

    //Register Xenium Chip IO
    memory_region_init_io(&s->io, OBJECT(s), &xenium_io_ops, s, "xenium.io", 2);   // 0xEE & 0xEF
    isa_register_ioport(isa, &s->io, XENIUM_REGISTER_BASE);
}

static const Property xenium_properties[] = {
    DEFINE_PROP_STRING("rom-path", XeniumState, rom_file),
    DEFINE_PROP_BOOL("recovery", XeniumState, recovery_switch, false),
    DEFINE_PROP_STRING("tsop-path", XeniumState, tsop_file),
    DEFINE_PROP_UINT32("fail-sector", XeniumState, fail_sector, 0xFFFFFFFF),
    DEFINE_PROP_BOOL("genuine", XeniumState, genuine, false),
    DEFINE_PROP_UINT32("misdirect-sector", XeniumState, misdirect_sector, 0xFFFFFFFF),
    DEFINE_PROP_UINT32("misdirect-to", XeniumState, misdirect_to, 0),
    DEFINE_PROP_STRING("save-path", XeniumState, save_file),
    DEFINE_PROP_UINT32("boot-bank", XeniumState, boot_bank, 0xFFFFFFFF),
};

static const VMStateDescription vmstate_xenium = {
    .name = "modchip-xenium",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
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