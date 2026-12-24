/*
 * QTest of the 1 MB Aladdin modchip device's power-cut properties (hw/xbox/modchip_aladdin.c), through the guest's real
 * paths: port I/O on 0xF70F and memory accesses in the flash window.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include "libqtest.h"
#include "qobject/qdict.h"

#define FLASH_SIZE 0x100000
#define WINDOW     0xFF000000ULL
#define USER_BANK  0x080000     /* control 0x06: 256 KiB */

typedef struct CutCase {
    uint8_t erase;      /* 0: a byte program, 0x30: a 4 KiB sector erase, 0x50: a 64 KiB block erase */
    bool tear;
} CutCase;

static const CutCase program_lost = { 0, false }, program_torn = { 0, true };
static const CutCase sector_lost = { 0x30, false }, sector_torn = { 0x30, true };
static const CutCase block_lost = { 0x50, false }, block_torn = { 0x50, true };

static uint8_t fixture_byte(uint32_t p)
{
    return (uint8_t)((p & 0x7F) ^ (((p >> 8) & 0x7F) * 3) ^ ((p >> 18) * 0x15)) & 0x7F;     /* never FF */
}

static void unlock(QTestState *qts, uint8_t command)
{
    qtest_writeb(qts, WINDOW + 0x5555, 0xAA);
    qtest_writeb(qts, WINDOW + 0x2AAA, 0x55);
    qtest_writeb(qts, WINDOW + 0x5555, command);
}

/* The power goes at the last cycle of a program (4 cycles) or an erase (6): that cycle lost, or half applied (a program's
 * low four bits, an erase's first half); nothing after it reaches the flash; the flash is saved at once. */
static void test_power_cut(const void *data)
{
    const CutCase *c = data;
    GError *err = NULL;
    g_autofree char *dir = g_dir_make_tmp("aladdin-cut-XXXXXX", &err);
    g_assert_no_error(err);
    g_autofree char *image = g_build_filename(dir, "flash.bin", NULL);
    g_autofree char *saved = g_build_filename(dir, "saved.bin", NULL);
    g_autofree char *toml = g_build_filename(dir, "xemu.toml", NULL);
    g_autofree char *eeprom = g_build_filename(dir, "eeprom.bin", NULL);
    g_autofree uint8_t *want = g_malloc(FLASH_SIZE);
    for (uint32_t p = 0; p < FLASH_SIZE; p++) {
        want[p] = fixture_byte(p);
    }
    g_assert_true(g_file_set_contents(image, (char *)want, FLASH_SIZE, NULL));
    /* xemu reads its settings file before the machine starts: give it an empty one, never the user's. */
    g_autofree char *settings = g_strdup_printf("[general]\nshow_welcome = false\n\n[sys.files]\nbootrom_path = ''\n"
                                                "flashrom_path = ''\neeprom_path = '%s'\nhdd_path = ''\ndvd_path = ''\n", eeprom);
    g_assert_true(g_file_set_contents(toml, settings, -1, NULL));
    QTestState *qts = qtest_initf("-config_path %s -machine xbox -display none -no-shutdown "
                                  "-device modchip-aladdin,rom-path=%s,save-path=%s,cut-after-writes=%d%s,report-writes=on",
                                  toml, image, saved, c->erase ? 6 : 4, c->tear ? ",cut-tear=on" : "");
    const uint32_t at = 0x011234, unit = c->erase == 0x50 ? 0x10000 : 0x1000, start = USER_BANK + (at & ~(unit - 1));

    qtest_outb(qts, 0xF70F, 0x06);
    if (c->erase) {
        unlock(qts, 0x80);
        qtest_writeb(qts, WINDOW + 0x5555, 0xAA);
        qtest_writeb(qts, WINDOW + 0x2AAA, 0x55);
        qtest_writeb(qts, WINDOW + at, c->erase);
        if (c->tear) {
            memset(want + start, 0xFF, unit / 2);
        }
    } else {
        unlock(qts, 0xA0);
        qtest_writeb(qts, WINDOW + at, 0x00);
        if (c->tear) {
            want[USER_BANK + at] &= 0xF0;
        }
    }
    qtest_qmp_eventwait(qts, "SHUTDOWN");
    unlock(qts, 0xA0);
    qtest_writeb(qts, WINDOW + 0x020000, 0x00);     /* after the cut: dropped */

    g_autofree gchar *got = NULL;
    gsize len = 0;
    g_assert_true(g_file_get_contents(saved, &got, &len, NULL));
    g_assert_cmpmem(got, len, want, FLASH_SIZE);
    g_assert_cmphex(qtest_readb(qts, WINDOW + at), ==, want[USER_BANK + at]);
    g_assert_cmphex(qtest_readb(qts, WINDOW + 0x020000), ==, want[USER_BANK + 0x020000]);

    /* xemu does not stop on SIGTERM, which is how libqtest ends QEMU: ask it to quit first. */
    qobject_unref(qtest_qmp(qts, "{ 'execute': 'quit' }"));
    qtest_quit(qts);
    unlink(saved);
    unlink(image);
    unlink(toml);
    unlink(eeprom);
    rmdir(dir);
}

int main(int argc, char **argv)
{
    g_test_init(&argc, &argv, NULL);
    qtest_add_data_func("/aladdin/power-cut/program-lost", &program_lost, test_power_cut);
    qtest_add_data_func("/aladdin/power-cut/program-torn", &program_torn, test_power_cut);
    qtest_add_data_func("/aladdin/power-cut/sector-erase-lost", &sector_lost, test_power_cut);
    qtest_add_data_func("/aladdin/power-cut/sector-erase-torn", &sector_torn, test_power_cut);
    qtest_add_data_func("/aladdin/power-cut/block-erase-lost", &block_lost, test_power_cut);
    qtest_add_data_func("/aladdin/power-cut/block-erase-torn", &block_torn, test_power_cut);
    return g_test_run();
}
