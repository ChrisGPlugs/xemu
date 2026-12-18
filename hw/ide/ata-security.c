/*
 * ATA security feature set model for an IDE hard disk (ata-security.h).
 *
 * From the ATA/ATAPI command set (ACS), security feature set:
 *  - SECURITY SET PASSWORD with the user identifier sets the user password and enables security at the level the
 *    control word asks (bit 8: maximum); with the master identifier it sets the master password and changes nothing
 *    else. Aborted while locked or frozen.
 *  - SECURITY UNLOCK takes the user password, or the master password at high level. A wrong password is aborted and
 *    counted; after 5 the count expires (word 128 bit 4) and UNLOCK and DISABLE are aborted until the next power-on.
 *  - SECURITY DISABLE PASSWORD takes the same passwords; aborted while locked or frozen. It disables security and
 *    clears the user password; the master password stays.
 *  - At power-on a drive with security enabled is locked: it aborts media access commands until it is unlocked.
 * SECURITY ERASE PREPARE / ERASE UNIT are not modelled (aborted); FREEZE LOCK is left to the IDE core.
 *
 * Every command's outcome is printed (without passwords), for test logs.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "ata-security.h"

#define PASSWORD_BYTES 32
#define MAX_WRONG_TRIES 5
#define STATE_HEADER "xemu-ata-security 1"

struct AtaSecurity {
    char *path;
    bool enabled;
    bool maximum;
    bool locked;
    bool frozen;
    int wrong_tries;
    bool has_user, has_master;
    uint8_t user[PASSWORD_BYTES];
    uint8_t master[PASSWORD_BYTES];
};

static void put_hex(GString *out, const char *name, bool present, const uint8_t *bytes)
{
    g_string_append_printf(out, "%s=", name);
    if (!present) {
        g_string_append(out, "-");
    } else {
        for (int i = 0; i < PASSWORD_BYTES; i++) {
            g_string_append_printf(out, "%02x", bytes[i]);
        }
    }
    g_string_append_c(out, '\n');
}

static bool get_hex(const char *text, bool *present, uint8_t *bytes)
{
    if (strcmp(text, "-") == 0) {
        *present = false;
        memset(bytes, 0, PASSWORD_BYTES);
        return true;
    }
    if (strlen(text) != 2 * PASSWORD_BYTES) {
        return false;
    }
    for (int i = 0; i < PASSWORD_BYTES; i++) {
        unsigned int value;
        if (sscanf(text + 2 * i, "%2x", &value) != 1) {
            return false;
        }
        bytes[i] = value;
    }
    *present = true;
    return true;
}

static void save(AtaSecurity *s)
{
    GString *out = g_string_new(STATE_HEADER "\n");
    g_autoptr(GError) error = NULL;
    g_string_append_printf(out, "enabled=%d\nmaximum=%d\n", s->enabled, s->maximum);
    put_hex(out, "user", s->has_user, s->user);
    put_hex(out, "master", s->has_master, s->master);
    if (!g_file_set_contents(s->path, out->str, out->len, &error)) {
        warn_report("ata-security: cannot save %s: %s", s->path, error->message);
    }
    g_string_free(out, true);
}

static bool load(AtaSecurity *s, Error **errp)
{
    g_autofree char *text = NULL;
    if (!g_file_get_contents(s->path, &text, NULL, NULL)) {
        return true; /* no file: a drive that never had security enabled */
    }
    g_auto(GStrv) lines = g_strsplit(text, "\n", -1);
    int enabled, maximum;
    if (g_strv_length(lines) < 5 || strcmp(lines[0], STATE_HEADER) != 0 ||
        sscanf(lines[1], "enabled=%d", &enabled) != 1 || sscanf(lines[2], "maximum=%d", &maximum) != 1 ||
        strncmp(lines[3], "user=", 5) != 0 || !get_hex(lines[3] + 5, &s->has_user, s->user) ||
        strncmp(lines[4], "master=", 7) != 0 || !get_hex(lines[4] + 7, &s->has_master, s->master)) {
        error_setg(errp, "ata-security: %s is not a security state file", s->path);
        return false;
    }
    s->enabled = enabled != 0;
    s->maximum = maximum != 0;
    return true;
}

AtaSecurity *ata_security_open(const char *path, Error **errp)
{
    AtaSecurity *s = g_new0(AtaSecurity, 1);
    s->path = g_strdup(path);
    if (!load(s, errp)) {
        g_free(s->path);
        g_free(s);
        return NULL;
    }
    s->locked = s->enabled; /* power-on */
    printf("ata-security: power-on, security %s%s\n", s->enabled ? "enabled" : "disabled",
           s->enabled ? (s->maximum ? ", maximum, locked" : ", high, locked") : "");
    return s;
}

uint16_t ata_security_word(const AtaSecurity *s)
{
    return 0x0001 | (s->enabled ? 0x0002 : 0) | (s->locked ? 0x0004 : 0) | (s->frozen ? 0x0008 : 0) |
           (s->wrong_tries >= MAX_WRONG_TRIES ? 0x0010 : 0) | (s->maximum ? 0x0100 : 0);
}

bool ata_security_locked(const AtaSecurity *s)
{
    return s->locked;
}

/* The block's password against the user password, or the master password at high level. */
static bool matches(const AtaSecurity *s, const uint8_t *block)
{
    if (block[0] & 0x01) {
        return s->has_master && !s->maximum && memcmp(block + 2, s->master, PASSWORD_BYTES) == 0;
    }
    return s->has_user && memcmp(block + 2, s->user, PASSWORD_BYTES) == 0;
}

static bool refuse(const char *command, const char *why)
{
    printf("ata-security: %s aborted: %s\n", command, why);
    return false;
}

static bool wrong(AtaSecurity *s, const char *command)
{
    s->wrong_tries++;
    printf("ata-security: %s aborted: wrong password (%d)%s\n", command, s->wrong_tries,
           s->wrong_tries >= MAX_WRONG_TRIES ? ", count expired" : "");
    return false;
}

bool ata_security_execute(AtaSecurity *s, uint8_t command, const uint8_t *block)
{
    bool master = block[0] & 0x01;
    switch (command) {
    case 0xF1:
        if (s->locked || s->frozen) {
            return refuse("SET PASSWORD", s->locked ? "locked" : "frozen");
        }
        if (master) {
            memcpy(s->master, block + 2, PASSWORD_BYTES);
            s->has_master = true;
        } else {
            memcpy(s->user, block + 2, PASSWORD_BYTES);
            s->has_user = true;
            s->enabled = true;
            s->maximum = block[1] & 0x01;
        }
        save(s);
        printf("ata-security: SET PASSWORD %s%s: done\n", master ? "master" : "user",
               master ? "" : (s->maximum ? ", maximum" : ", high"));
        return true;
    case 0xF2:
        if (s->wrong_tries >= MAX_WRONG_TRIES) {
            return refuse("UNLOCK", "count expired");
        }
        if (!matches(s, block)) {
            return wrong(s, "UNLOCK");
        }
        s->locked = false;
        printf("ata-security: UNLOCK %s: done\n", master ? "master" : "user");
        return true;
    case 0xF6:
        if (s->locked || s->frozen || s->wrong_tries >= MAX_WRONG_TRIES) {
            return refuse("DISABLE PASSWORD", s->locked ? "locked" : s->frozen ? "frozen" : "count expired");
        }
        if (!matches(s, block)) {
            return wrong(s, "DISABLE PASSWORD");
        }
        s->enabled = false;
        s->maximum = false;
        s->has_user = false;
        memset(s->user, 0, PASSWORD_BYTES);
        save(s);
        printf("ata-security: DISABLE PASSWORD %s: done\n", master ? "master" : "user");
        return true;
    default:
        return refuse("security command", "not modelled");
    }
}
