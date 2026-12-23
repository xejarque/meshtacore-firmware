// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

// /mtc OXIBACKUP [NOW|RESTORE [CONFIRM]]: the Oxi Backup page (src/mesh/OxiBackupStore.h) from the CLI.
// Ported from Jentastic 2.8.301's OXIBACKUP command, kept out of NexusCommands.cpp so a Jentastic merge
// does not collide with it.

#include <stddef.h>

namespace meshtastic::nexus
{

/// Runs OXIBACKUP with `args` (what follows the command word, maybe empty) and writes the answer to `reply`.
/// Sets `*rebootNeeded` after RESTORE CONFIRM put the backup back and saved it.
void runOxiBackupCommand(const char *args, char *reply, size_t cap, bool *rebootNeeded);

/// One line on the backup page for /mtcl FS: its sequence and size, or why there is none.
void describeOxiBackup(char *out, size_t cap);

} // namespace meshtastic::nexus
