/*
 * ATA security feature set model for an IDE hard disk (for testing tools that set, unlock and disable drive passwords).
 *
 * The state (enabled, the security level, the user and master passwords) is kept in a small text file, the ide-hd
 * property "security-state", so it outlives the emulator as a drive's own flash does: each start of the emulator is a
 * power-on, and a drive with security enabled comes up locked. A system reset does not lock it (a console's reboot
 * leaves the drive powered).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#ifndef HW_IDE_ATA_SECURITY_H
#define HW_IDE_ATA_SECURITY_H

#include "qapi/error.h"

typedef struct AtaSecurity AtaSecurity;

/* Opens the state file (a missing file is a drive that never had security enabled) and powers the drive on. */
AtaSecurity *ata_security_open(const char *path, Error **errp);
/* IDENTIFY DEVICE word 128. */
uint16_t ata_security_word(const AtaSecurity *security);
bool ata_security_locked(const AtaSecurity *security);
/* SECURITY SET PASSWORD (0xF1), UNLOCK (0xF2) or DISABLE PASSWORD (0xF6) with its 512-byte block: false when the drive
 * aborts it (ABRT). */
bool ata_security_execute(AtaSecurity *security, uint8_t command, const uint8_t *block);

#endif
