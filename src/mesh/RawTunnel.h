// SPDX-License-Identifier: AGPL-3.0-only
// Raw MeshCore tunnel over the phone API, wire compatible with Jentastic's
// NexusRawTunnel. See docs/raw-tunnel.md.
#pragma once

#include "MeshTypes.h"
#include <stddef.h>
#include <stdint.h>

namespace rawtunnel
{
constexpr size_t HEADER_LEN = 9;
constexpr size_t CHUNK_SIZE = sizeof(((meshtastic_MeshPacket *)nullptr)->encrypted.bytes) - HEADER_LEN;
constexpr size_t MAX_FRAME_LEN = 255; // MeshCore's largest frame
constexpr uint8_t VERSION = 1;
constexpr uint8_t TYPE_MESHCORE = 1;

/// Hands a heard MeshCore frame to the phone. Does nothing with FEATURES RAW
/// off, with no phone or with a filling queue.
void forwardToPhone(const uint8_t *frame, size_t len, float snr, int32_t rssi, float freqErr, uint8_t codingRate);

/// For local phone packets only. True when p is a tunnel wrapper, which must go no further even if its frame was not
/// sent. client tells connections apart while a two-chunk frame is assembled.
bool handleFromPhone(const meshtastic_MeshPacket &p, const void *client);
} // namespace rawtunnel
