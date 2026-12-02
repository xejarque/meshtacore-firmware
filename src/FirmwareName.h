// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#pragma once

#include <stddef.h>

// Reply literals spell the firmware's name as this one byte (MTC_NAME ": ..."); writeFirmwareName() spells it out where the
// text leaves the node. 0xFF never occurs in UTF-8, so a validated name cannot carry it; raw text goes through
// stripFirmwareNameMark().
#define MTC_NAME "\xFF"

constexpr char FIRMWARE_NAME_MARK = MTC_NAME[0];
inline constexpr char FIRMWARE_NAME[] = "MESHTACORE";

// Replaces every MTC_NAME byte in untrusted text with '?', so it is never spelled out as the firmware's name.
inline void stripFirmwareNameMark(char *text, size_t length)
{
    for (size_t i = 0; i < length; i++)
        if (text[i] == FIRMWARE_NAME_MARK)
            text[i] = '?';
}

// Hands `text` to `write(const char *segment, size_t length)` in order, with every MTC_NAME byte as FIRMWARE_NAME.
template <typename Write> void writeFirmwareName(const char *text, size_t length, Write write)
{
    const char *segment = text;
    const char *end = text + length;
    for (const char *p = text; p < end; p++) {
        if (*p != FIRMWARE_NAME_MARK)
            continue;
        if (p > segment)
            write(segment, (size_t)(p - segment));
        write(FIRMWARE_NAME, sizeof(FIRMWARE_NAME) - 1);
        segment = p + 1;
    }
    if (end > segment)
        write(segment, (size_t)(end - segment));
}

// Length of `text` once the name is spelled out: what a size check on a marked reply has to compare.
inline size_t expandedFirmwareNameLength(const char *text, size_t length)
{
    size_t total = 0;
    writeFirmwareName(text, length, [&total](const char *, size_t segmentLength) { total += segmentLength; });
    return total;
}

// Copies `text` into `out` with the name spelled out, at most `capacity` bytes and never half a UTF-8 character. Returns the
// bytes written; `out` is not terminated.
size_t expandFirmwareName(char *out, size_t capacity, const char *text, size_t length);
