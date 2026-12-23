// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#include "FirmwareName.h"

#include <stdint.h>
#include <string.h>

// Length of `text` without a trailing UTF-8 character that a cut left incomplete.
static size_t withoutPartialCharacter(const char *text, size_t length)
{
    size_t lead = length;
    while (lead > 0 && ((uint8_t)text[lead - 1] & 0xC0) == 0x80)
        lead--;
    if (lead == 0 || ((uint8_t)text[lead - 1] & 0x80) == 0)
        return length;
    const uint8_t first = (uint8_t)text[lead - 1];
    const size_t expected = (first & 0xE0) == 0xC0 ? 2 : (first & 0xF0) == 0xE0 ? 3 : 4;
    return length - (lead - 1) < expected ? lead - 1 : length;
}

size_t expandFirmwareName(char *out, size_t capacity, const char *text, size_t length)
{
    size_t used = 0;
    bool truncated = false;
    writeFirmwareName(text, length, [&](const char *segment, size_t segmentLength) {
        const size_t take = segmentLength < capacity - used ? segmentLength : capacity - used;
        memcpy(out + used, segment, take);
        used += take;
        truncated |= take < segmentLength;
    });
    return truncated ? withoutPartialCharacter(out, used) : used;
}
