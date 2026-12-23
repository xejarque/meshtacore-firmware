// SPDX-License-Identifier: AGPL-3.0-only
#pragma once

#include <stdint.h>

/** RadioLib's SX126x setSyncWord(syncWord, controlBits) packs both nibble-wise into the 16-bit register:
 *  MSB = syncWord.hi | controlBits.hi, LSB = syncWord.lo | controlBits.lo. The hybrid receive value is written raw. */
struct Sx126xSyncWordParts {
    uint8_t syncWord;
    uint8_t controlBits;
};

constexpr Sx126xSyncWordParts splitSx126xSyncWordRegister(uint16_t registerValue)
{
    const uint8_t msb = registerValue >> 8;
    const uint8_t lsb = registerValue & 0xFF;
    return {static_cast<uint8_t>((msb & 0xF0) | (lsb >> 4)), static_cast<uint8_t>(((msb & 0x0F) << 4) | (lsb & 0x0F))};
}
