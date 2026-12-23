/*
 * QTest of the Xenium modchip device (hw/xbox/modchip_xenium.c) through the guest's real paths: port I/O on 0xEE/0xEF
 * and memory accesses in the flash window at 0xFF000000.
 *
 * The expected values come from the Xenium/OpenXenium implementation specification v0.1 (bank map section 2.1),
 * written out here independently of the device's own tables, so the test does not check the model against itself.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define FLASH_SIZE      0x200000
#define WINDOW          0xFF000000ULL
#define WINDOW_SIZE     0x100000
#define PORT_EE         0xEE
#define PORT_EF         0xEF

/* Spec 2.1: bank ID -> physical base and size. Index 0 (the TSOP handoff) is not a flash window. */
static const struct { uint32_t base, size; } spec_bank[11] = {
    [1]  = { 0x180000, 0x040000 },
    [2]  = { 0x100000, 0x080000 },
    [3]  = { 0x000000, 0x040000 },
    [4]  = { 0x040000, 0x040000 },
    [5]  = { 0x080000, 0x040000 },
    [6]  = { 0x0C0000, 0x040000 },
    [7]  = { 0x000000, 0x080000 },
    [8]  = { 0x080000, 0x080000 },
    [9]  = { 0x000000, 0x100000 },
    [10] = { 0x1C0000, 0x040000 },
};

/* Spec 2.1, the quarters column: the physical 256 KiB content quarter (P0-P7) each window quarter Q0-Q3 shows. */
static const uint8_t spec_quarters[11][4] = {
    [1] = { 6, 6, 6, 6 }, [2] = { 4, 5, 4, 5 }, [3] = { 0, 0, 0, 0 }, [4] = { 1, 1, 1, 1 },
    [5] = { 2, 2, 2, 2 }, [6] = { 3, 3, 3, 3 }, [7] = { 0, 1, 0, 1 }, [8] = { 2, 3, 2, 3 },
    [9] = { 0, 1, 2, 3 }, [10] = { 7, 7, 7, 7 },
};

/* The synthetic fixture: eight distinct 256 KiB quarters. At any one offset, no two quarters hold the same byte. */
static uint8_t fixture_byte(uint32_t p)
{
    return (uint8_t)((p & 0xFF) ^ (((p >> 8) & 0xFF) * 3) ^ ((p >> 18) * 0x45));
}

typedef struct Rig {
    QTestState *qts;
    char *dir;
    char *image;
    uint8_t *flash;     /* what the image holds */
} Rig;

static void rig_start_full(Rig *r, const char *extra, const char *args);
static void rig_clean(Rig *r);

static void rig_start(Rig *r, const char *extra)
{
    rig_start_full(r, extra, NULL);
}

/* Start xemu with the fixture as the flash; `extra` are more device properties, `args` more command-line arguments. */
static void rig_start_full(Rig *r, const char *extra, const char *args)
{
    GError *err = NULL;
    r->dir = g_dir_make_tmp("xenium-test-XXXXXX", &err);
    g_assert_no_error(err);

    r->flash = g_malloc(FLASH_SIZE);
    for (uint32_t p = 0; p < FLASH_SIZE; p++) {
        r->flash[p] = fixture_byte(p);
    }
    r->image = g_build_filename(r->dir, "flash.bin", NULL);
    g_file_set_contents(r->image, (char *)r->flash, FLASH_SIZE, &err);
    g_assert_no_error(err);

    /* xemu reads its settings file before the machine starts: give it an empty one, never the user's. */
    char *toml = g_build_filename(r->dir, "xemu.toml", NULL);
    char *eeprom = g_build_filename(r->dir, "eeprom.bin", NULL);
    char *settings = g_strdup_printf("[general]\nshow_welcome = false\n\n[sys.files]\nbootrom_path = ''\n"
                                     "flashrom_path = ''\neeprom_path = '%s'\nhdd_path = ''\ndvd_path = ''\n", eeprom);
    g_file_set_contents(toml, settings, -1, &err);
    g_assert_no_error(err);

    r->qts = qtest_initf("-config_path %s -machine xbox -display none -device modchip-xenium,rom-path=%s%s%s %s",
                         toml, r->image, extra ? "," : "", extra ? extra : "", args ? args : "");
    g_free(settings);
    g_free(eeprom);
    g_free(toml);
}

static void rig_stop(Rig *r)
{
    /* xemu does not stop on SIGTERM, which is how libqtest ends QEMU: ask it to quit first. */
    qobject_unref(qtest_qmp(r->qts, "{ 'execute': 'quit' }"));
    qtest_quit(r->qts);
    rig_clean(r);
}

static void rig_clean(Rig *r)
{
    g_autofree char *toml = g_build_filename(r->dir, "xemu.toml", NULL);
    g_autofree char *eeprom = g_build_filename(r->dir, "eeprom.bin", NULL);
    unlink(r->image);
    unlink(toml);
    unlink(eeprom);
    rmdir(r->dir);
    g_free(r->image);
    g_free(r->dir);
    g_free(r->flash);
}

/* A bank select for tests that are not about the stale-nibble defect: one EF read primes the port on every profile
 * (its result is ignored), the OUT follows at once, and EF must read the bank back. */
static void select_bank(Rig *r, uint8_t bank)
{
    qtest_inb(r->qts, PORT_EF);
    qtest_outb(r->qts, PORT_EF, bank);
    g_assert_cmphex(qtest_inb(r->qts, PORT_EF) & 0x8F, ==, 0x80 | bank);
}

/* select_bank for a board whose recovery switch is active: EF bit 7 reads 0. */
static void select_bank_masked(Rig *r, uint8_t bank, uint8_t want_low)
{
    qtest_inb(r->qts, PORT_EF);
    qtest_outb(r->qts, PORT_EF, bank);
    g_assert_cmphex(qtest_inb(r->qts, PORT_EF) & 0x8F, ==, want_low);
}

/* The physical address window offset u reaches in bank b, from the spec's table. */
static uint32_t spec_physical(uint8_t b, uint32_t u)
{
    return spec_bank[b].base + (u % spec_bank[b].size);
}

/* Gate 1: every bank 1-10, the whole 1 MiB window, byte for byte, and each quarter is the spec's quarter. */
static void test_bank_map(void)
{
    Rig r;
    rig_start(&r, NULL);
    g_assert_cmphex(qtest_inb(r.qts, PORT_EE), ==, 0x55);
    g_autofree uint8_t *got = g_malloc(WINDOW_SIZE);

    for (uint8_t b = 1; b <= 10; b++) {
        select_bank(&r, b);
        qtest_memread(r.qts, WINDOW, got, WINDOW_SIZE);
        for (uint32_t u = 0; u < WINDOW_SIZE; u++) {
            uint32_t p = spec_physical(b, u);
            if (got[u] != r.flash[p]) {
                g_test_message("bank %u offset 0x%06x: got 0x%02x, flash 0x%06x holds 0x%02x", b, u, got[u], p,
                               r.flash[p]);
                g_assert_not_reached();
            }
        }
        /* The quarter column, independently: the first byte of each window quarter names one content quarter. */
        for (uint32_t q = 0; q < 4; q++) {
            uint32_t want = spec_quarters[b][q] * 0x40000;
            g_assert_cmphex(got[q * 0x40000], ==, r.flash[want]);
            g_assert_cmphex(got[q * 0x40000 + 0x3FFFF], ==, r.flash[want + 0x3FFFF]);
        }
        /* The bank is still the one chosen: reading never lands on bank 0 by accident. */
        g_assert_cmphex(qtest_inb(r.qts, PORT_EF) & 0x8F, ==, 0x80 | b);
    }
    rig_stop(&r);
}

/* Gate 1: the logical banks share one array. A byte programmed through bank 3 is the byte banks 7 and 9 show. */
static void test_shared_alias(void)
{
    Rig r;
    rig_start(&r, NULL);
    const uint32_t u = 0x1235;  /* window offset in bank 3 = physical 0x001235 */
    uint8_t old = r.flash[u];
    uint8_t val = old & 0x5A;
    g_assert_cmphex(val, !=, old);

    select_bank(&r, 3);
    qtest_writeb(r.qts, WINDOW + 0xAAAA, 0xAA);
    qtest_writeb(r.qts, WINDOW + 0x5555, 0x55);
    qtest_writeb(r.qts, WINDOW + 0xAAAA, 0xA0);
    qtest_writeb(r.qts, WINDOW + u, val);

    for (uint32_t q = 0; q < 4; q++) {  /* bank 3 mirrors P0 four times */
        g_assert_cmphex(qtest_readb(r.qts, WINDOW + q * 0x40000 + u), ==, val);
    }
    select_bank(&r, 7);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + u), ==, val);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x80000 + u), ==, val);
    select_bank(&r, 9);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + u), ==, val);
    /* Bank 4 (P1) is other storage: the same window offset there is untouched. */
    select_bank(&r, 4);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + u), ==, r.flash[0x40000 + u]);
    rig_stop(&r);
}

/* Spec 2.1: IDs 11-15 are undefined and must not alias silently. The model (from the public OpenXenium VHDL, not
 * measured): EF reads the value back, the window keeps the last valid bank's map, and the device stays on the bus
 * (no bank 0 TSOP handoff). A valid select afterwards works as usual. */
static void test_undefined_banks(void)
{
    Rig r;
    rig_start(&r, NULL);
    static const uint8_t before[5] = { 4, 6, 9, 10, 2 };
    for (uint8_t v = 11; v <= 15; v++) {
        uint8_t prev = before[v - 11];
        select_bank(&r, prev);
        qtest_outb(r.qts, PORT_EF, v);
        g_assert_cmphex(qtest_inb(r.qts, PORT_EF) & 0x8F, ==, 0x80 | v);
        g_assert_cmphex(qtest_inb(r.qts, PORT_EE), ==, 0x55);       /* still decoding: no TSOP handoff */
        for (uint32_t q = 0; q < 4; q++) {
            uint32_t u = q * 0x40000 + 0x1357;
            g_assert_cmphex(qtest_readb(r.qts, WINDOW + u), ==, r.flash[spec_physical(prev, u)]);
        }
    }
    select_bank(&r, 3);     /* a valid bank after an undefined one */
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x1357), ==, r.flash[0x1357]);
    rig_stop(&r);
}

/* Wide reads put the lowest address in the lowest byte (little-endian LPC byte cycles). */
static void test_wide_reads(void)
{
    Rig r;
    rig_start(&r, NULL);
    select_bank(&r, 9);
    const uint32_t u = 0x2468;
    uint32_t want32 = r.flash[u] | r.flash[u + 1] << 8 | r.flash[u + 2] << 16 | (uint32_t)r.flash[u + 3] << 24;
    g_assert_cmphex(qtest_readl(r.qts, WINDOW + u), ==, want32);
    g_assert_cmphex(qtest_readw(r.qts, WINDOW + u + 2), ==, r.flash[u + 2] | r.flash[u + 3] << 8);
    rig_stop(&r);
}

/* ---- Protection: flash-internal status and CPLD gating, kept apart (spec 2.7) ---- */

/* The 11 measured sector starts and where to reach them: bank 1 covers 0x180000-0x1BFFFF, bank 10 0x1C0000-0x1FFFFF. */
static const uint32_t measured_start[11] = {
    0x180000, 0x190000, 0x1A0000, 0x1B0000, 0x1C0000, 0x1D0000, 0x1E0000, 0x1F0000, 0x1F8000, 0x1FA000, 0x1FC000,
};

static uint8_t bank_for(uint32_t p)
{
    return p >= 0x1C0000 ? 10 : p >= 0x180000 ? 1 : 9;
}

static void unlock(Rig *r, uint8_t cmd)
{
    qtest_writeb(r->qts, WINDOW + 0xAAAA, 0xAA);
    qtest_writeb(r->qts, WINDOW + 0x5555, 0x55);
    qtest_writeb(r->qts, WINDOW + 0xAAAA, cmd);
}

static void array_mode(Rig *r)
{
    qtest_writeb(r->qts, WINDOW, 0xF0);
}

/* Autoselect status of the sector at physical p, read twice (both must agree), then back to array mode. */
static uint8_t protect_status(Rig *r, uint32_t p)
{
    uint8_t b = bank_for(p);
    select_bank(r, b);
    unlock(r, 0x90);
    g_assert_cmphex(qtest_readb(r->qts, WINDOW + 0), ==, 0x01);
    g_assert_cmphex(qtest_readb(r->qts, WINDOW + 2), ==, 0xC4);
    uint32_t u = p - spec_bank[b].base;
    uint8_t first = qtest_readb(r->qts, WINDOW + u + 4);
    uint8_t second = qtest_readb(r->qts, WINDOW + u + 4);
    g_assert_cmphex(first, ==, second);
    array_mode(r);
    return first;
}

/* Program one byte at physical p (clearing bits only); returns what the array then holds there. */
static uint8_t program(Rig *r, uint32_t p, uint8_t val)
{
    uint8_t b = bank_for(p);
    select_bank(r, b);
    unlock(r, 0xA0);
    qtest_writeb(r->qts, WINDOW + p - spec_bank[b].base, val);
    array_mode(r);
    return qtest_readb(r->qts, WINDOW + p - spec_bank[b].base);
}

typedef struct ProtectCase {
    const char *props;
    uint8_t want[11];
} ProtectCase;

/* Spec 2.7's table, per profile. */
static const ProtectCase case_genuine_ice = { "profile=genuine-ice", { 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 0 } };
static const ProtectCase case_legacy = { "profile=openxenium-legacy", { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } };
static const ProtectCase case_xemu = { NULL, { 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 } };
static const ProtectCase case_xemu_genuine = { "genuine=on", { 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1 } };

/* Gate 3, protection: the 11 measured statuses, each read twice, and array mode afterwards byte for byte as before. */
static void test_protection_map(const void *data)
{
    const ProtectCase *c = data;
    Rig r;
    rig_start(&r, c->props);
    g_autofree uint8_t *got = g_malloc(0x40000);
    for (unsigned i = 0; i < 11; i++) {
        uint8_t status = protect_status(&r, measured_start[i]);
        if (status != c->want[i]) {
            g_test_message("%s: sector 0x%06x reports %02x, the spec says %02x", c->props ? c->props : "profile=xemu",
                           measured_start[i], status, c->want[i]);
            g_assert_not_reached();
        }
    }
    for (uint8_t b = 1; b <= 10; b += 9) {
        select_bank(&r, b);
        qtest_memread(r.qts, WINDOW, got, 0x40000);
        g_assert_cmpmem(got, 0x40000, r.flash + spec_bank[b].base, 0x40000);
    }
    rig_stop(&r);
}

/* Status 00 is not permission, and status 01 is enforced by the flash itself. With no CPLD gate (the public CPLD
 * has none), the unprotected settings and EEPROM sectors take a program; the protected 0x1C0000 does not. With a CPLD
 * gate over the settings and EEPROM sectors, the status there still reads 00, but the program is dropped. */
static void test_status_is_not_permission(void)
{
    static const uint32_t small[3] = { 0x1F8000, 0x1FA000, 0x1FC000 };
    Rig r;

    rig_start(&r, "profile=genuine-ice");
    for (unsigned i = 0; i < 3; i++) {
        g_assert_cmphex(protect_status(&r, small[i]), ==, 0x00);
        uint8_t old = r.flash[small[i] + 0x10];
        g_assert_cmphex(program(&r, small[i] + 0x10, old & 0x0F), ==, old & 0x0F);  /* no gate: written */
    }
    g_assert_cmphex(protect_status(&r, 0x1C0000), ==, 0x01);
    uint8_t old = r.flash[0x1C0010];
    g_assert_cmphex(program(&r, 0x1C0010, old & 0x0F), ==, old);     /* refused by the flash */
    rig_stop(&r);

    rig_start(&r, "profile=genuine-ice,cpld-write-deny=1F8000-1FFFFF");
    for (unsigned i = 0; i < 3; i++) {
        g_assert_cmphex(protect_status(&r, small[i]), ==, 0x00);   /* the flash still says unprotected */
        uint8_t was = r.flash[small[i] + 0x10];
        g_assert_cmphex(program(&r, small[i] + 0x10, was & 0x0F), ==, was);     /* but the CPLD drops the write */
    }
    old = r.flash[0x1E0010];
    g_assert_cmphex(program(&r, 0x1E0010, old & 0x0F), ==, old & 0x0F);   /* outside the gate: written */
    rig_stop(&r);
}

/* Sectors below 0x180000 were never measured: the lab default reports them unprotected; unmeasured-protect=on
 * reports them protected and the flash then refuses writes there. Measured sectors keep their profile values. */
static void test_unmeasured_sectors(void)
{
    Rig r;
    rig_start(&r, "profile=genuine-ice");
    g_assert_cmphex(protect_status(&r, 0x000000), ==, 0x00);
    g_assert_cmphex(protect_status(&r, 0x170000), ==, 0x00);
    rig_stop(&r);

    rig_start(&r, "profile=genuine-ice,unmeasured-protect=on");
    g_assert_cmphex(protect_status(&r, 0x000000), ==, 0x01);
    g_assert_cmphex(protect_status(&r, 0x170000), ==, 0x01);
    g_assert_cmphex(protect_status(&r, 0x180000), ==, 0x00);
    g_assert_cmphex(protect_status(&r, 0x1C0000), ==, 0x01);
    uint8_t old = r.flash[0x000010];
    g_assert_cmphex(program(&r, 0x000010, old & 0x0F), ==, old);
    rig_stop(&r);
}

/* Erase honours the flash's protection: genuine-ice refuses 0x1D0000 and erases 0x1E0000. */
static void test_erase_protection(void)
{
    Rig r;
    rig_start(&r, "profile=genuine-ice");
    select_bank(&r, 10);
    unlock(&r, 0x80);
    qtest_writeb(r.qts, WINDOW + 0xAAAA, 0xAA);
    qtest_writeb(r.qts, WINDOW + 0x5555, 0x55);
    qtest_writeb(r.qts, WINDOW + 0x10000, 0x30);     /* 0x1D0000 */
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x10000), ==, r.flash[0x1D0000]);
    unlock(&r, 0x80);
    qtest_writeb(r.qts, WINDOW + 0xAAAA, 0xAA);
    qtest_writeb(r.qts, WINDOW + 0x5555, 0x55);
    qtest_writeb(r.qts, WINDOW + 0x20000, 0x30);     /* 0x1E0000 */
    g_autofree uint8_t *got = g_malloc(0x10000);
    qtest_memread(r.qts, WINDOW + 0x20000, got, 0x10000);
    for (uint32_t i = 0; i < 0x10000; i++) {
        g_assert_cmphex(got[i], ==, 0xFF);
    }
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x30000), ==, r.flash[0x1F0000]);  /* the neighbour is untouched */
    rig_stop(&r);
}

/* fail-sector: the erase leaves the sector, the chip reports the failure (DQ7 0, DQ5 1, DQ6 toggling) and takes no
 * command but F0, which brings back the unchanged data. */
static void test_fail_sector(void)
{
    Rig r;
    rig_start(&r, "profile=genuine-ice,fail-sector=0x1E0000");
    select_bank(&r, 10);
    unlock(&r, 0x80);
    qtest_writeb(r.qts, WINDOW + 0xAAAA, 0xAA);
    qtest_writeb(r.qts, WINDOW + 0x5555, 0x55);
    qtest_writeb(r.qts, WINDOW + 0x20000, 0x30);     /* 0x1E0000 */
    uint8_t first = qtest_readb(r.qts, WINDOW + 0x20000), second = qtest_readb(r.qts, WINDOW + 0x20000);
    g_assert_cmphex(first & 0xA0, ==, 0x20);
    g_assert_cmphex(second & 0xA0, ==, 0x20);
    g_assert_cmphex((first ^ second) & 0x40, ==, 0x40);
    unlock(&r, 0x90);                                /* refused: still the error status */
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x20000) & 0xA0, ==, 0x20);
    array_mode(&r);
    g_autofree uint8_t *got = g_malloc(0x10000);
    qtest_memread(r.qts, WINDOW + 0x20000, got, 0x10000);
    g_assert(memcmp(got, r.flash + 0x1E0000, 0x10000) == 0);
    rig_stop(&r);
}

/* ---- The stale-nibble response (spec 2.3) and the guarded selection (spec 2.4) ---- */

/* Three consecutive reads of a port: the first is ignored, the second and third must agree (masked); returns them. */
static uint8_t triplet(Rig *r, uint16_t port, uint8_t mask)
{
    qtest_inb(r->qts, port);
    uint8_t second = qtest_inb(r->qts, port) & mask;
    uint8_t third = qtest_inb(r->qts, port) & mask;
    g_assert_cmphex(second, ==, third);
    return second;
}

/* Spec 2.4's select, steps as written: stable EE and EF, the prescribed flash read at window offset 10002, EF three
 * times, the OUT at once, then stable EE and EF showing the target. */
static void guarded_select(Rig *r, uint8_t current, uint8_t target)
{
    g_assert_cmphex(triplet(r, PORT_EE, 0xFF), ==, 0x55);
    g_assert_cmphex(triplet(r, PORT_EF, 0x8F), ==, 0x80 | current);
    qtest_readb(r->qts, WINDOW + 0x10002);
    g_assert_cmphex(triplet(r, PORT_EF, 0x8F), ==, 0x80 | current);
    qtest_outb(r->qts, PORT_EF, target);
    g_assert_cmphex(triplet(r, PORT_EE, 0xFF), ==, 0x55);
    g_assert_cmphex(triplet(r, PORT_EF, 0x8F), ==, 0x80 | target);
}

typedef struct NibbleCase {
    const char *props;
    bool stale;
} NibbleCase;

static const NibbleCase nibble_legacy = { "profile=openxenium-legacy", true };
static const NibbleCase nibble_genuine = { "profile=genuine-ice", false };
static const NibbleCase nibble_xemu = { NULL, false };

/* Gate 2, the matrix: for each prior flash address nibble 0-F, the first EE (and, as a separate trial, EF) read, then
 * a second consecutive read. Legacy: FF/FF after 0-D, good after E-F, good second. Genuine and xemu: always good. */
static void test_stale_matrix(const void *data)
{
    const NibbleCase *c = data;
    Rig r;
    rig_start(&r, c->props);
    for (int port = PORT_EE; port <= PORT_EF; port++) {
        uint8_t good = port == PORT_EE ? 0x55 : 0x81;      /* power-on bank 1, recovery switch inactive */
        for (uint32_t n = 0; n < 16; n++) {
            qtest_readb(r.qts, WINDOW + 0x10000 + n);
            uint8_t first = qtest_inb(r.qts, port);
            uint8_t second = qtest_inb(r.qts, port);
            uint8_t want = c->stale && n < 0xE ? 0xFF : good;
            if (first != want || second != good) {
                g_test_message("%s: port %02x after nibble %x: first %02x (want %02x), second %02x (want %02x)",
                               c->props ? c->props : "xemu", port, n, first, want, second, good);
                g_assert_not_reached();
            }
        }
    }
    rig_stop(&r);
}

/* Gate 2: a flash write leaves its nibble too, and a wide access leaves its last byte's (MODEL). */
static void test_stale_wide_and_write(void)
{
    Rig r;
    rig_start(&r, "profile=openxenium-legacy");
    qtest_readl(r.qts, WINDOW + 0x1000C);      /* bytes C-F: ends on F */
    g_assert_cmphex(qtest_inb(r.qts, PORT_EE), ==, 0x55);
    qtest_readl(r.qts, WINDOW + 0x10000);      /* bytes 0-3: ends on 3 */
    g_assert_cmphex(qtest_inb(r.qts, PORT_EE), ==, 0xFF);
    qtest_readw(r.qts, WINDOW + 0x1000E);      /* bytes E-F */
    g_assert_cmphex(qtest_inb(r.qts, PORT_EE), ==, 0x55);
    qtest_writeb(r.qts, WINDOW, 0xF0);         /* a reset command at nibble 0 */
    g_assert_cmphex(qtest_inb(r.qts, PORT_EE), ==, 0xFF);
    rig_stop(&r);
}

/* Gate 2: an unprimed OUT is dropped (the bank does not change), the guarded select works, and the guarded restore
 * brings back the original bank and the same window contents. */
static void test_unprimed_out_and_guarded_select(const void *data)
{
    const NibbleCase *c = data;
    Rig r;
    rig_start(&r, c->props);
    g_autofree uint8_t *before = g_malloc(0x10000);
    g_autofree uint8_t *after = g_malloc(0x10000);
    qtest_memread(r.qts, WINDOW, before, 0x10000);              /* bank 1's fingerprint (its first 64 KiB) */

    qtest_readb(r.qts, WINDOW + 0x10002);                       /* nibble 2 */
    qtest_outb(r.qts, PORT_EF, 3);
    if (c->stale) {
        g_assert_cmphex(triplet(&r, PORT_EF, 0x8F), ==, 0x81);   /* still bank 1 */
        g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x1357), ==, r.flash[0x181357]);
        guarded_select(&r, 1, 3);
    } else {
        g_assert_cmphex(triplet(&r, PORT_EF, 0x8F), ==, 0x83);
    }
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x1357), ==, r.flash[0x001357]);   /* P0: bank 3 */

    guarded_select(&r, 3, 1);
    qtest_memread(r.qts, WINDOW, after, 0x10000);
    g_assert_cmpmem(before, 0x10000, after, 0x10000);
    g_assert_cmphex(triplet(&r, PORT_EF, 0x8F), ==, 0x81);
    rig_stop(&r);
}

/* ---- Mode commands: autoselect on every pair and bank, CFI fixtures, invalid sequences (spec 2.5, 2.6) ---- */

/* Spec 2.6's four unlock pairs: first/third cycle offset, second cycle offset (window offsets). */
static const uint32_t unlock_pair[4][2] = {
    { 0x00AAAA, 0x005555 }, { 0x000AAA, 0x000555 }, { 0x0CAAAA, 0x0C5555 }, { 0x0C0AAA, 0x0C0555 },
};

/* Gate 3: 4 pairs x 10 banks = 40 sessions. Each: the ID pair 01 C4 twice at the start of each window quarter, F0 at
 * offset 0, then the whole window byte for byte as before (mode commands change no array byte) and the bank unchanged. */
static void test_autoselect_all(const void *data)
{
    const char *props = data;
    Rig r;
    rig_start(&r, props);
    g_autofree uint8_t *got = g_malloc(WINDOW_SIZE);
    unsigned sessions = 0, pairs = 0;
    for (uint8_t b = 1; b <= 10; b++) {
        for (unsigned k = 0; k < 4; k++) {
            select_bank(&r, b);
            qtest_writeb(r.qts, WINDOW + unlock_pair[k][0], 0xAA);
            qtest_writeb(r.qts, WINDOW + unlock_pair[k][1], 0x55);
            qtest_writeb(r.qts, WINDOW + unlock_pair[k][0], 0x90);
            for (unsigned rep = 0; rep < 2; rep++) {
                for (uint32_t q = 0; q < 4; q++) {
                    uint8_t man = qtest_readb(r.qts, WINDOW + q * 0x40000);
                    uint8_t dev = qtest_readb(r.qts, WINDOW + q * 0x40000 + 2);
                    if (man != 0x01 || dev != 0xC4) {
                        g_test_message("bank %u pair %u quarter %u: ID %02x %02x", b, k, q, man, dev);
                        g_assert_not_reached();
                    }
                    pairs++;
                }
            }
            qtest_writeb(r.qts, WINDOW, 0xF0);
            qtest_memread(r.qts, WINDOW, got, WINDOW_SIZE);
            for (uint32_t u = 0; u < WINDOW_SIZE; u++) {
                if (got[u] != r.flash[spec_physical(b, u)]) {
                    g_test_message("bank %u pair %u: after F0, offset 0x%06x reads %02x, not %02x", b, k, u, got[u],
                                   r.flash[spec_physical(b, u)]);
                    g_assert_not_reached();
                }
            }
            g_assert_cmphex(triplet(&r, PORT_EF, 0x8F), ==, 0x80 | b);
            sessions++;
        }
    }
    g_assert_cmpuint(sessions, ==, 40);
    g_assert_cmpuint(pairs, ==, 320);
    /* Independent audit: the image itself, read back through bank 9 and bank 2/1/10, is the fixture. */
    select_bank(&r, 9);
    qtest_memread(r.qts, WINDOW, got, WINDOW_SIZE);
    g_assert_cmpmem(got, WINDOW_SIZE, r.flash, WINDOW_SIZE);
    rig_stop(&r);
}

/* Spec 2.5's observed CFI fields 10h-4Fh, as printed there (16 fields per row). */
static const char *const cfi_amd_rows[4] = {
    "51525902004000000000002736000007", "000a0001000400150200000004000040",
    "0001002000000080001e000001000000", "50524931330802010104000000000000",
};
static const char *const cfi_spansion_rows[4] = {
    "51525902004000000000002736000003", "00090005000400150200000004000040",
    "0001002000000080001e000001000000", "50524931330c02010104000000000003",
};

typedef struct CfiCase {
    const char *props;
    const char *const *rows;
    uint32_t entry;     /* the window offset 98 is written to */
    uint8_t bank;
} CfiCase;

static const CfiCase cfi_genuine = { "profile=genuine-ice", cfi_amd_rows, 0x0000AA, 1 };
static const CfiCase cfi_genuine_alias = { "profile=genuine-ice", cfi_amd_rows, 0x0C00AA, 10 };
static const CfiCase cfi_legacy = { "profile=openxenium-legacy", cfi_spansion_rows, 0x0000AA, 1 };
/* The default profile keeps its original table: its fields 10h-4Fh are the Spansion values. */
static const CfiCase cfi_xemu = { NULL, cfi_spansion_rows, 0x0000AA, 1 };

/* Gate 3, CFI: enter with 98, fields 10h-4Fh at byte address 2i equal the observed fixture, F0 back to array data. */
static void test_cfi_fixture(const void *data)
{
    const CfiCase *c = data;
    Rig r;
    rig_start(&r, c->props);
    select_bank(&r, c->bank);
    qtest_writeb(r.qts, WINDOW + c->entry, 0x98);
    for (unsigned row = 0; row < 4; row++) {
        for (unsigned i = 0; i < 16; i++) {
            unsigned field = 0x10 + row * 16 + i;
            char hex[3] = { c->rows[row][2 * i], c->rows[row][2 * i + 1], 0 };
            uint8_t want = strtoul(hex, NULL, 16);
            uint8_t got = qtest_readb(r.qts, WINDOW + 2 * field);
            if (got != want) {
                g_test_message("%s: CFI field %02xh reads %02x, the spec's fixture says %02x",
                               c->props ? c->props : "xemu", field, got, want);
                g_assert_not_reached();
            }
        }
    }
    qtest_writeb(r.qts, WINDOW, 0xF0);
    uint32_t u = 0x2468;
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + u), ==, r.flash[spec_physical(c->bank, u)]);
    rig_stop(&r);
}

/* Unobserved CFI fields read 00 in the measured profiles, not invented vendor bytes (MODEL). */
static void test_cfi_unobserved_fields(void)
{
    Rig r;
    rig_start(&r, "profile=genuine-ice");
    select_bank(&r, 1);
    qtest_writeb(r.qts, WINDOW + 0xAA, 0x98);
    for (unsigned field = 0; field < 0x80; field++) {
        if (field < 0x10 || field > 0x4F) {
            g_assert_cmphex(qtest_readb(r.qts, WINDOW + 2 * field), ==, 0x00);
        }
    }
    qtest_writeb(r.qts, WINDOW, 0xF0);
    rig_stop(&r);
}

/* Invalid and interrupted sequences start over and never change the array; F0 works at any address; in CFI mode only
 * F0 counts; a program or erase is not accepted from autoselect (MODEL: F0 first). */
static void test_invalid_sequences(void)
{
    Rig r;
    rig_start(&r, "profile=genuine-ice");
    select_bank(&r, 9);
    const uint32_t u = 0x3579;
    uint8_t array0 = r.flash[0], arrayu = r.flash[u];

    /* Wrong second address: the 90 that follows is not a command. */
    qtest_writeb(r.qts, WINDOW + 0xAAA, 0xAA);
    qtest_writeb(r.qts, WINDOW + 0x554, 0x55);
    qtest_writeb(r.qts, WINDOW + 0xAAA, 0x90);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW), ==, array0);

    /* A valid sequence right after works; F0 at a non-zero address returns to array data. */
    unlock(&r, 0x90);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 2), ==, 0xC4);
    qtest_writeb(r.qts, WINDOW + 0x12345, 0xF0);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW), ==, array0);

    /* F0 in the middle of a sequence aborts it. */
    qtest_writeb(r.qts, WINDOW + 0xAAA, 0xAA);
    qtest_writeb(r.qts, WINDOW + 0x555, 0x55);
    qtest_writeb(r.qts, WINDOW, 0xF0);
    qtest_writeb(r.qts, WINDOW + 0xAAA, 0x90);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW), ==, array0);

    /* In CFI mode an autoselect sequence is ignored; F0 leaves. */
    qtest_writeb(r.qts, WINDOW + 0xAA, 0x98);
    unlock(&r, 0x90);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x20), ==, 'Q');
    qtest_writeb(r.qts, WINDOW, 0xF0);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW), ==, array0);

    /* CFI from autoselect, then F0. */
    unlock(&r, 0x90);
    qtest_writeb(r.qts, WINDOW + 0xAA, 0x98);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x22), ==, 'R');
    qtest_writeb(r.qts, WINDOW, 0xF0);

    /* No program from autoselect: the data byte changes nothing. */
    unlock(&r, 0x90);
    unlock(&r, 0xA0);
    qtest_writeb(r.qts, WINDOW + u, 0x00);
    qtest_writeb(r.qts, WINDOW, 0xF0);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + u), ==, arrayu);

    /* A wide write is never a command cycle. */
    qtest_writew(r.qts, WINDOW + 0xAAA, 0x00AA);
    qtest_writeb(r.qts, WINDOW + 0x555, 0x55);
    qtest_writeb(r.qts, WINDOW + 0xAAA, 0x90);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW), ==, array0);

    /* Programming through the short pair works too, and only clears bits. */
    qtest_writeb(r.qts, WINDOW + 0xAAA, 0xAA);
    qtest_writeb(r.qts, WINDOW + 0x555, 0x55);
    qtest_writeb(r.qts, WINDOW + 0xAAA, 0xA0);
    uint8_t val = (uint8_t)~arrayu;             /* asks for every 0 bit to become 1 and every 1 bit to become 0 */
    qtest_writeb(r.qts, WINDOW + u, val);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + u), ==, arrayu & val);     /* only the clears happen: 00 */
    rig_stop(&r);
}

/* ---- Configurations the device must refuse ---- */

/* Start QEMU with a flash image of image_size bytes (and a TSOP image of tsop_size bytes, if not 0), these device
 * properties and, if given, an -incoming URI, and expect it to fail at once, naming the problem. */
static void expect_refused_full(gsize image_size, gsize tsop_size, const char *props, const char *incoming,
                                const char *message)
{
    g_autofree char *dir = g_dir_make_tmp("xenium-test-XXXXXX", NULL);
    g_autofree char *image = g_build_filename(dir, "flash.bin", NULL);
    g_autofree char *toml = g_build_filename(dir, "xemu.toml", NULL);
    g_autofree char *eeprom = g_build_filename(dir, "eeprom.bin", NULL);
    g_autofree char *tsop = g_build_filename(dir, "tsop.bin", NULL);
    g_autofree char *zero = g_malloc0(MAX(image_size, tsop_size) + 1);
    g_assert_true(g_file_set_contents(image, zero, image_size, NULL));
    if (tsop_size) {
        g_assert_true(g_file_set_contents(tsop, zero, tsop_size, NULL));
    }
    g_autofree char *settings = g_strdup_printf("[sys.files]\nbootrom_path = ''\nflashrom_path = ''\n"
                                                "eeprom_path = '%s'\nhdd_path = ''\ndvd_path = ''\n", eeprom);
    g_assert_true(g_file_set_contents(toml, settings, -1, NULL));
    g_autofree char *device = g_strdup_printf("modchip-xenium,rom-path=%s%s%s%s%s", image,
                                              tsop_size ? ",tsop-path=" : "", tsop_size ? tsop : "",
                                              props ? "," : "", props ? props : "");
    const char *argv[] = { qtest_qemu_binary(NULL), "-config_path", toml, "-machine", "xbox", "-display", "none",
                           "-accel", "qtest", "-qtest", "null", "-device", device,
                           incoming ? "-incoming" : NULL, incoming, NULL };
    GPid pid;
    gint err_fd;
    g_assert_true(g_spawn_async_with_pipes(NULL, (char **)argv, NULL, G_SPAWN_DO_NOT_REAP_CHILD |
                                           G_SPAWN_STDOUT_TO_DEV_NULL, NULL, NULL, &pid, NULL, NULL, &err_fd, NULL));
    int status = 0;
    pid_t done = 0;
    for (int i = 0; i < 300 && done == 0; i++) {     /* 30 s */
        done = waitpid(pid, &status, WNOHANG);
        if (done == 0) {
            g_usleep(100 * 1000);
        }
    }
    if (done == 0) {
        kill(pid, SIGKILL);
        waitpid(pid, &status, 0);
    }
    GString *err = g_string_new(NULL);
    char buf[512];
    ssize_t n;
    while ((n = read(err_fd, buf, sizeof(buf))) > 0) {
        g_string_append_len(err, buf, n);
    }
    close(err_fd);
    g_assert_cmpint(done, ==, pid);         /* it stopped by itself, without running the machine */
    /* Refused: exit status 1, or a crash in xemu's existing exit race (exit() from the QEMU thread while the NV2A
     * renderer thread is starting GL); never a clean exit 0. The message below is what proves the refusal. */
    g_assert_true((WIFEXITED(status) && WEXITSTATUS(status) != 0) || WIFSIGNALED(status));
    if (!strstr(err->str, message)) {
        g_test_message("stderr: %s", err->str);
        g_assert_not_reached();
    }
    g_string_free(err, true);
    unlink(image);
    unlink(tsop);
    unlink(toml);
    unlink(eeprom);
    rmdir(dir);
}

static void expect_refused(const char *props, const char *message)
{
    expect_refused_full(FLASH_SIZE, 0, props, NULL, message);
}

static void test_refused_configurations(void)
{
    expect_refused("genuine=on,profile=genuine-ice", "genuine=on cannot be combined with profile=genuine-ice");
    expect_refused("genuine=on,profile=openxenium-legacy", "genuine=on cannot be combined with profile=openxenium-legacy");
    expect_refused("profile=genuine", "unknown profile 'genuine'");
    expect_refused("cpld-write-deny=1F8000", "cpld-write-deny range '1F8000'");
    expect_refused("cpld-write-deny=1FFFFF-1F8000", "cpld-write-deny range");
    expect_refused("cpld-write-deny=1F8000-200000", "cpld-write-deny range");
}

/* ---- Gate 5: images, persistence, snapshots ---- */

/* Malformed image lengths are refused at start, never read short or padded. */
static void test_image_lengths(void)
{
    expect_refused_full(FLASH_SIZE - 1, 0, NULL, NULL, "bytes; a Xenium flash image is 2097152");
    expect_refused_full(FLASH_SIZE + 1, 0, NULL, NULL, "bytes; a Xenium flash image is 2097152");
    expect_refused_full(0x100000, 0, NULL, NULL, "bytes; a Xenium flash image is 2097152");
    expect_refused_full(FLASH_SIZE, 300000, NULL, NULL, "a TSOP image is 256 KiB, 512 KiB or 1 MiB");
    expect_refused_full(FLASH_SIZE, 0, "rom-path=", NULL, "rom-path (a 2 MiB flash image) is required");
}

/* save-path gets the whole flash after writes; the image given in rom-path is never written (an isolated copy). */
static void test_save_path(void)
{
    Rig r;
    GError *err = NULL;
    g_autofree char *dir = g_dir_make_tmp("xenium-save-XXXXXX", &err);
    g_assert_no_error(err);
    g_autofree char *saved = g_build_filename(dir, "saved.bin", NULL);
    g_autofree char *props = g_strdup_printf("profile=openxenium-legacy,save-path=%s", saved);
    rig_start(&r, props);

    const uint32_t p = 0x0A1234;
    uint8_t val = r.flash[p] & 0x3C;
    g_assert_cmphex(val, !=, r.flash[p]);
    select_bank(&r, 9);
    unlock(&r, 0xA0);
    qtest_writeb(r.qts, WINDOW + p, val);

    /* The device saves half a second after the last write (realtime clock). */
    gchar *got = NULL;
    gsize len = 0;
    bool seen = false;
    for (int i = 0; i < 100 && !seen; i++) {
        g_usleep(100 * 1000);
        g_free(got);
        got = NULL;
        seen = g_file_get_contents(saved, &got, &len, NULL) && len == FLASH_SIZE && (uint8_t)got[p] == val;
    }
    g_assert_true(seen);
    r.flash[p] = val;
    g_assert_cmpmem(got, len, r.flash, FLASH_SIZE);     /* exactly one byte differs from the fixture */
    g_free(got);

    gchar *image = NULL;
    g_assert_true(g_file_get_contents(r.image, &image, &len, NULL));
    g_assert_cmphex((uint8_t)image[p], ==, fixture_byte(p));   /* rom-path untouched */
    g_free(image);
    rig_stop(&r);
    unlink(saved);
    rmdir(dir);
}

/* cut-after-writes: the power goes at the Nth guest write cycle; that cycle is lost, or with cut-tear half applied (a
 * program: its low four bits; a sector erase: the sector's first half); nothing after it reaches the flash; the flash
 * is saved at once and the machine shuts down (here -no-shutdown keeps it, stopped, for the checks). */
typedef struct CutCase {
    bool erase;
    bool tear;
} CutCase;

static const CutCase cut_program_lost = { false, false };
static const CutCase cut_program_torn = { false, true };
static const CutCase cut_erase_lost = { true, false };
static const CutCase cut_erase_torn = { true, true };

static void test_power_cut(const void *data)
{
    const CutCase *c = data;
    Rig r;
    GError *err = NULL;
    g_autofree char *dir = g_dir_make_tmp("xenium-cut-XXXXXX", &err);
    g_assert_no_error(err);
    g_autofree char *saved = g_build_filename(dir, "saved.bin", NULL);
    /* A program is 4 cycles (AA 55 A0 data), a sector erase 6 (AA 55 80 AA 55 30): the cut takes the last. */
    g_autofree char *props = g_strdup_printf("profile=genuine-ice,save-path=%s,cut-after-writes=%d%s,report-writes=on", saved,
                                             c->erase ? 6 : 4, c->tear ? ",cut-tear=on" : "");
    rig_start_full(&r, props, "-no-shutdown");
    const uint32_t p = 0x0A1234, sector = 0x0A0000, length = 0x10000;
    uint8_t val = 0x0F;
    select_bank(&r, 9);
    if (c->erase) {
        unlock(&r, 0x80);
        qtest_writeb(r.qts, WINDOW + 0xAAAA, 0xAA);
        qtest_writeb(r.qts, WINDOW + 0x5555, 0x55);
        qtest_writeb(r.qts, WINDOW + sector, 0x30);
    } else {
        unlock(&r, 0xA0);
        qtest_writeb(r.qts, WINDOW + p, val);
    }
    qtest_qmp_eventwait(r.qts, "SHUTDOWN");
    /* After the cut, nothing reaches the flash: a program elsewhere is dropped. */
    unlock(&r, 0xA0);
    qtest_writeb(r.qts, WINDOW + 0x020000, 0x00);
    uint8_t *want = g_memdup2(r.flash, FLASH_SIZE);
    if (c->erase && c->tear) {
        memset(want + sector, 0xFF, length / 2);
    } else if (!c->erase && c->tear) {
        want[p] &= (uint8_t)(val | 0xF0);
    }
    gchar *got = NULL;
    gsize len = 0;
    g_assert_true(g_file_get_contents(saved, &got, &len, NULL));     /* saved at the cut, not half a second later */
    g_assert_cmpmem(got, len, want, FLASH_SIZE);
    g_autofree uint8_t *live = g_malloc(length);
    array_mode(&r);
    qtest_memread(r.qts, WINDOW + sector, live, length);
    g_assert(memcmp(live, want + sector, length) == 0);
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x020000), ==, r.flash[0x020000]);
    g_free(got);
    g_free(want);
    rig_stop(&r);
    unlink(saved);
    rmdir(dir);
}

/* The guest's own reset, through the reset control register: an LPC reset, which leaves the CPLD powered. */
static void warm_reset(Rig *r)
{
    qtest_outb(r->qts, 0xCF9, 0x0E);
    qtest_qmp_eventwait(r->qts, "RESET");
}

/* A reset from the host, which the board takes for a power cycle. */
static void cold_reset(Rig *r)
{
    qtest_qmp_assert_success(r->qts, "{ 'execute': 'system_reset' }");
    qtest_qmp_eventwait(r->qts, "RESET");
}

/* Power-on and reset (SOURCE: public OpenXenium; provisional, spec 3.1). Power-on bank 1 with the switch inactive
 * (EF bit 7 set); the LPC reset keeps the bank and puts the flash back in array mode, a power cycle returns to bank 1;
 * the recovery switch forces bank 10 at power-on and at every reset (EF bit 7 clear); boot-bank picks the power-on bank
 * for tests; bank 0 hands the bus to the TSOP until power-off, through warm resets. */
static void test_reset_lifecycle(void)
{
    Rig r;

    rig_start(&r, "profile=genuine-ice");
    g_assert_cmphex(triplet(&r, PORT_EF, 0xFF) & 0x8F, ==, 0x81);
    select_bank(&r, 3);
    unlock(&r, 0x90);
    warm_reset(&r);
    g_assert_cmphex(triplet(&r, PORT_EF, 0x8F), ==, 0x83);                  /* bank kept */
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x1357), ==, r.flash[0x1357]);   /* array mode, bank 3 */
    unlock(&r, 0x90);
    cold_reset(&r);
    g_assert_cmphex(triplet(&r, PORT_EF, 0x8F), ==, 0x81);                  /* powered up again: bank 1 */
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x1357), ==, r.flash[0x181357]);
    rig_stop(&r);

    rig_start(&r, "profile=genuine-ice,recovery=on");
    g_assert_cmphex(triplet(&r, PORT_EF, 0x8F), ==, 0x0A);                  /* bank 10, switch active */
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x1357), ==, r.flash[0x1C1357]);
    select_bank_masked(&r, 3, 0x03);
    warm_reset(&r);
    g_assert_cmphex(triplet(&r, PORT_EF, 0x8F), ==, 0x0A);                  /* forced back to 10 */
    rig_stop(&r);

    rig_start(&r, "profile=genuine-ice,boot-bank=3");
    g_assert_cmphex(triplet(&r, PORT_EF, 0x8F), ==, 0x83);
    rig_stop(&r);

    rig_start(&r, "profile=genuine-ice,boot-bank=0");
    g_assert_cmphex(qtest_inb(r.qts, PORT_EE), ==, 0xFF);                   /* the CPLD is off the bus */
    g_assert_cmphex(qtest_readb(r.qts, WINDOW + 0x1357), ==, 0xFF);         /* an erased TSOP answers */
    warm_reset(&r);
    g_assert_cmphex(qtest_inb(r.qts, PORT_EE), ==, 0xFF);                   /* still, until power-off */
    rig_stop(&r);

    rig_start(&r, "profile=genuine-ice");
    select_bank(&r, 3);
    qtest_outb(r.qts, PORT_EF, 0);                                          /* the TSOP handoff */
    warm_reset(&r);
    g_assert_cmphex(qtest_inb(r.qts, PORT_EE), ==, 0xFF);                   /* kept */
    cold_reset(&r);
    g_assert_cmphex(triplet(&r, PORT_EF, 0x8F), ==, 0x81);                  /* power-off ends it */
    rig_stop(&r);
}

/* The page at the top of the window with an MCPX boot ROM (a synthetic one): the boot ROM in its last 512 bytes, below
 * it the flash of the bank the last reset started in. The bank a guest boots with a warm reset must bring its own bytes
 * there, not those of the bank the machine powered on with. */
static void check_boot_rom_page(Rig *r, uint32_t bank_base)
{
    uint8_t got[0x1000];
    qtest_memread(r->qts, 0xFFFFF000ULL, got, sizeof(got));
    g_assert_cmpmem(got, 0xE00, r->flash + bank_base + 0x3F000, 0xE00);
    for (unsigned i = 0xE00; i < sizeof(got); i++) {
        g_assert_cmphex(got[i], ==, 0xA5);
    }
}

static void test_boot_rom_page(void)
{
    Rig r;
    GError *err = NULL;
    g_autofree char *dir = g_dir_make_tmp("xenium-mcpx-XXXXXX", &err);
    g_assert_no_error(err);
    g_autofree char *file = g_build_filename(dir, "mcpx.bin", NULL);
    char mcpx[512];
    memset(mcpx, 0xA5, sizeof(mcpx));
    g_file_set_contents(file, mcpx, sizeof(mcpx), &err);
    g_assert_no_error(err);
    g_autofree char *args = g_strdup_printf("-machine bootrom=%s", file);

    rig_start_full(&r, NULL, args);
    check_boot_rom_page(&r, 0x180000);
    select_bank(&r, 3);
    warm_reset(&r);
    check_boot_rom_page(&r, 0x000000);
    cold_reset(&r);
    check_boot_rom_page(&r, 0x180000);
    rig_stop(&r);
    unlink(file);
    rmdir(dir);
}

/* A changed flash is written back to rom-path when xemu quits (and 2 s after the last change); with save-path it goes
 * there, and rom-path stays as it was. */
static void test_write_back(void)
{
    for (int with_save = 0; with_save <= 1; with_save++) {
        Rig r;
        GError *err = NULL;
        g_autofree char *dir = g_dir_make_tmp("xenium-back-XXXXXX", &err);
        g_assert_no_error(err);
        g_autofree char *saved = g_build_filename(dir, "saved.bin", NULL);
        g_autofree char *props = with_save ? g_strdup_printf("save-path=%s", saved) : NULL;
        const uint32_t p = 0x001235;

        rig_start(&r, props);
        uint8_t val = r.flash[p] & 0x5A;
        g_assert_cmphex(val, !=, r.flash[p]);
        g_assert_cmphex(program(&r, p, val), ==, val);
        qobject_unref(qtest_qmp(r.qts, "{ 'execute': 'quit' }"));
        qtest_wait_qemu(r.qts);

        g_autofree char *now = NULL;
        gsize length = 0;
        g_file_get_contents(r.image, &now, &length, &err);
        g_assert_no_error(err);
        if (!with_save) {
            r.flash[p] = val;
        }
        g_assert_cmpmem(now, length, r.flash, FLASH_SIZE);
        qtest_quit(r.qts);
        r.qts = NULL;
        rig_clean(&r);
        unlink(saved);
        rmdir(dir);
    }
}

static void wait_migration(QTestState *qts)
{
    for (int i = 0; i < 600; i++) {
        QDict *rsp = qtest_qmp(qts, "{ 'execute': 'query-migrate' }");
        QDict *ret = qdict_get_qdict(rsp, "return");
        const char *status = ret && qdict_haskey(ret, "status") ? qdict_get_str(ret, "status") : "";
        bool done = !strcmp(status, "completed");
        bool failed = !strcmp(status, "failed");
        qobject_unref(rsp);
        if (done) {
            return;
        }
        g_assert_false(failed);
        g_usleep(100 * 1000);
    }
    g_assert_not_reached();
}

/* A snapshot taken mid-command keeps everything the guest can observe next: the bank, the latched stale nibble, the
 * flash in autoselect mode and a programmed byte. A device of another profile refuses it. */
static void test_snapshot(void)
{
    Rig a, b;
    GError *err = NULL;
    g_autofree char *dir = g_dir_make_tmp("xenium-snap-XXXXXX", &err);
    g_assert_no_error(err);
    g_autofree char *file = g_build_filename(dir, "state.bin", NULL);
    g_autofree char *uri = g_strdup_printf("file:%s", file);

    rig_start(&a, "profile=openxenium-legacy");
    const uint32_t p = 0x0B4321;
    uint8_t val = a.flash[p] & 0x5A;
    g_assert_cmphex(val, !=, a.flash[p]);
    select_bank(&a, 9);
    unlock(&a, 0xA0);
    qtest_writeb(a.qts, WINDOW + p, val);
    select_bank(&a, 5);
    unlock(&a, 0x90);
    g_assert_cmphex(qtest_readb(a.qts, WINDOW + 2), ==, 0xC4);
    qtest_readb(a.qts, WINDOW + 0xF);   /* leaves nibble F latched: a fresh device (nibble 0) would answer FF first */
    qtest_qmp_assert_success(a.qts, "{ 'execute': 'migrate', 'arguments': { 'uri': %s } }", uri);
    wait_migration(a.qts);
    rig_stop(&a);

    g_autofree char *incoming = g_strdup_printf("-incoming %s", uri);
    rig_start_full(&b, "profile=openxenium-legacy", incoming);
    wait_migration(b.qts);
    g_assert_cmphex(qtest_inb(b.qts, PORT_EE), ==, 0x55);      /* the latched nibble F came along */
    g_assert_cmphex(qtest_inb(b.qts, PORT_EF) & 0x8F, ==, 0x85);
    g_assert_cmphex(qtest_readb(b.qts, WINDOW + 0), ==, 0x01);   /* still in autoselect */
    g_assert_cmphex(qtest_readb(b.qts, WINDOW + 2), ==, 0xC4);
    qtest_writeb(b.qts, WINDOW, 0xF0);
    select_bank(&b, 9);
    g_assert_cmphex(qtest_readb(b.qts, WINDOW + p), ==, val);    /* the programmed byte came along */
    g_assert_cmphex(qtest_readb(b.qts, WINDOW + p + 1), ==, b.flash[p + 1]);
    rig_stop(&b);

    expect_refused_full(FLASH_SIZE, 0, "profile=genuine-ice", uri,
                        "the snapshot is of profile openxenium-legacy, this device is genuine-ice");
    unlink(file);
    rmdir(dir);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/xenium/bank-map", test_bank_map);
    qtest_add_func("/xenium/shared-alias", test_shared_alias);
    qtest_add_func("/xenium/wide-reads", test_wide_reads);
    qtest_add_func("/xenium/undefined-banks", test_undefined_banks);
    qtest_add_data_func("/xenium/protection/genuine-ice", &case_genuine_ice, test_protection_map);
    qtest_add_data_func("/xenium/protection/openxenium-legacy", &case_legacy, test_protection_map);
    qtest_add_data_func("/xenium/protection/xemu", &case_xemu, test_protection_map);
    qtest_add_data_func("/xenium/protection/xemu-genuine-deprecated", &case_xemu_genuine, test_protection_map);
    qtest_add_func("/xenium/protection/status-is-not-permission", test_status_is_not_permission);
    qtest_add_func("/xenium/protection/unmeasured", test_unmeasured_sectors);
    qtest_add_func("/xenium/protection/erase", test_erase_protection);
    qtest_add_func("/xenium/commands/fail-sector", test_fail_sector);
    qtest_add_func("/xenium/config/refused", test_refused_configurations);
    qtest_add_func("/xenium/lifecycle/image-lengths", test_image_lengths);
    qtest_add_func("/xenium/lifecycle/save-path", test_save_path);
    qtest_add_data_func("/xenium/lifecycle/power-cut/program-lost", &cut_program_lost, test_power_cut);
    qtest_add_data_func("/xenium/lifecycle/power-cut/program-torn", &cut_program_torn, test_power_cut);
    qtest_add_data_func("/xenium/lifecycle/power-cut/erase-lost", &cut_erase_lost, test_power_cut);
    qtest_add_data_func("/xenium/lifecycle/power-cut/erase-torn", &cut_erase_torn, test_power_cut);
    qtest_add_func("/xenium/lifecycle/snapshot", test_snapshot);
    qtest_add_func("/xenium/lifecycle/reset", test_reset_lifecycle);
    qtest_add_func("/xenium/lifecycle/boot-rom-page", test_boot_rom_page);
    qtest_add_func("/xenium/lifecycle/write-back", test_write_back);
    qtest_add_data_func("/xenium/autoselect/genuine-ice", "profile=genuine-ice", test_autoselect_all);
    qtest_add_data_func("/xenium/autoselect/openxenium-legacy", "profile=openxenium-legacy", test_autoselect_all);
    qtest_add_data_func("/xenium/autoselect/xemu", NULL, test_autoselect_all);
    qtest_add_data_func("/xenium/cfi/genuine-ice", &cfi_genuine, test_cfi_fixture);
    qtest_add_data_func("/xenium/cfi/genuine-ice-bank10-alias", &cfi_genuine_alias, test_cfi_fixture);
    qtest_add_data_func("/xenium/cfi/openxenium-legacy", &cfi_legacy, test_cfi_fixture);
    qtest_add_data_func("/xenium/cfi/xemu", &cfi_xemu, test_cfi_fixture);
    qtest_add_func("/xenium/cfi/unobserved-fields", test_cfi_unobserved_fields);
    qtest_add_func("/xenium/commands/invalid-sequences", test_invalid_sequences);
    qtest_add_data_func("/xenium/stale-nibble/matrix/openxenium-legacy", &nibble_legacy, test_stale_matrix);
    qtest_add_data_func("/xenium/stale-nibble/matrix/genuine-ice", &nibble_genuine, test_stale_matrix);
    qtest_add_data_func("/xenium/stale-nibble/matrix/xemu", &nibble_xemu, test_stale_matrix);
    qtest_add_func("/xenium/stale-nibble/wide-and-write", test_stale_wide_and_write);
    qtest_add_data_func("/xenium/stale-nibble/select/openxenium-legacy", &nibble_legacy,
                        test_unprimed_out_and_guarded_select);
    qtest_add_data_func("/xenium/stale-nibble/select/genuine-ice", &nibble_genuine,
                        test_unprimed_out_and_guarded_select);
    return g_test_run();
}
