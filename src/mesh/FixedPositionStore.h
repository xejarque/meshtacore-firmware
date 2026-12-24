// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#pragma once

#include "mesh/generated/meshtastic/mesh.pb.h"

/// Keeps the node's own fixed position in its own small file. The node database cannot be relied on for it: boards built with
/// MESHTASTIC_EXCLUDE_POSITIONDB (Heltec V3) store no positions, so without this file a fixed position is lost on reboot.
namespace FixedPositionStore
{
extern const char *const FILE_NAME;

/// Reads the stored position. False, leaving out untouched, when there is none or the file is damaged.
bool load(meshtastic_Position &out);

/// Makes the file match the config: written when fixed is set and the position is known and new, removed when it is not set.
/// Writes nothing when nothing changed. False only when flash failed.
bool sync(bool fixed, const meshtastic_Position &position);
} // namespace FixedPositionStore
