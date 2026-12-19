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

static void rig_start(Rig *r, const char *extra)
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

    r->qts = qtest_initf("-config_path %s -machine xbox -display none -device modchip-xenium,rom-path=%s%s%s",
                         toml, r->image, extra ? "," : "", extra ? extra : "");
    g_free(settings);
    g_free(eeprom);
    g_free(toml);
}

static void rig_stop(Rig *r)
{
    /* xemu does not stop on SIGTERM, which is how libqtest ends QEMU: ask it to quit first. */
    qobject_unref(qtest_qmp(r->qts, "{ 'execute': 'quit' }"));
    qtest_quit(r->qts);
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

/* A bank select on a profile without the stale-nibble defect: one OUT, then EF must read it back. */
static void select_bank(Rig *r, uint8_t bank)
{
    qtest_outb(r->qts, PORT_EF, bank);
    g_assert_cmphex(qtest_inb(r->qts, PORT_EF) & 0x8F, ==, 0x80 | bank);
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

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_func("/xenium/bank-map", test_bank_map);
    qtest_add_func("/xenium/shared-alias", test_shared_alias);
    qtest_add_func("/xenium/wide-reads", test_wide_reads);
    return g_test_run();
}
