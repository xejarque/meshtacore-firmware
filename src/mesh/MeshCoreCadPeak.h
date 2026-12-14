// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 (MIT): LICENSES/MIT-ZephCore.txt. The SX126x and LR11xx rows are Semtech's LoRa Basics Modem
// v4.9.0 ral_sx126x.c / ral_lr11xx.c get_lora_cad_det_peak(), with ZephCore's measured sub-125 kHz rows (sx126x native driver
// patch, lr11xx_cad_peak.h); the LR20xx rows are the datasheet's Table 6-19 (lr20xx_lora.c).
#pragma once

#include <cstdint>

// The base detPeak the MeshCore listen-before-talk CAD runs at, per radio family, and the range each driver programs. The
// adaptive CAD learns an offset from this base. Meshtastic's own CAD keeps its tables.
namespace MeshCoreCadPeak
{

constexpr uint8_t SX126X_MIN = 12; // two counts above detMin (10): at or below it the peak is no threshold at all
constexpr uint8_t SX126X_MAX = 48;
constexpr uint8_t LR11X0_MIN = 40;
constexpr uint8_t LR11X0_MAX = 100;
constexpr uint8_t LR20X0_MIN = 48;
constexpr uint8_t LR20X0_MAX = 90;

constexpr uint8_t clampSf(uint8_t sf, uint8_t fallback)
{
    return (sf < 5 || sf > 12) ? fallback : sf;
}

// More symbols are more looks at the same correlation: the same detection quality at a lower threshold.
constexpr int symbolCorrection(uint8_t symbols)
{
    return symbols >= 8 ? -2 : (symbols >= 4 ? -1 : 0);
}

/** SX126x: Semtech brackets >= 500 and >= 125 kHz; below that the 125 kHz row less one. */
inline uint8_t sx126x(uint8_t sf, uint32_t bwHz, uint8_t symbols)
{
    //                                SF5 SF6 SF7 SF8 SF9 SF10 SF11 SF12
    static const uint8_t bw500[8] = {22, 23, 25, 26, 30, 31, 33, 35};
    static const uint8_t bw125[8] = {20, 21, 22, 24, 24, 25, 27, 27};
    sf = sf < 5 ? 5 : (sf > 12 ? 12 : sf);
    int peak;
    if (bwHz >= 500000U)
        peak = bw500[sf - 5];
    else if (bwHz >= 125000U)
        peak = bw125[sf - 5];
    else
        peak = bw125[sf - 5] - 1;
    return static_cast<uint8_t>(peak + symbolCorrection(symbols));
}

/** LR11x0: strongly bandwidth dependent; below 125 kHz the 125 kHz row less seven, as ZephCore measured at SF7/62.5 kHz. */
inline uint8_t lr11x0(uint8_t sf, uint32_t bwHz, uint8_t symbols)
{
    //                                   SF5 SF6 SF7 SF8 SF9 SF10 SF11 SF12
    static const uint8_t bw500[8] = {65, 70, 77, 85, 78, 80, 79, 82};
    static const uint8_t bw250[8] = {60, 61, 64, 72, 63, 71, 73, 75};
    static const uint8_t bw125[8] = {56, 52, 52, 58, 58, 62, 66, 68};
    static const uint8_t bwSub125[8] = {49, 45, 45, 51, 51, 55, 59, 61};
    sf = clampSf(sf, 9);
    const uint8_t *row = bwHz >= 500000U ? bw500 : (bwHz >= 250000U ? bw250 : (bwHz >= 125000U ? bw125 : bwSub125));
    return static_cast<uint8_t>(row[sf - 5] + symbolCorrection(symbols));
}

/** LR20x0: rows by CAD symbol count (1..4, longer windows take the 4-symbol row), bandwidth blind. */
inline uint8_t lr20x0(uint8_t sf, uint8_t symbols)
{
    static const uint8_t table[4][8] = {
        // SF5 SF6 SF7 SF8 SF9 SF10 SF11 SF12
        {60, 60, 60, 64, 64, 66, 70, 74},
        {56, 56, 56, 58, 58, 60, 64, 68},
        {51, 51, 52, 54, 56, 60, 60, 65},
        {51, 51, 51, 54, 56, 60, 60, 64},
    };
    sf = clampSf(sf, 9);
    symbols = symbols < 1 ? 1 : (symbols > 4 ? 4 : symbols);
    return table[symbols - 1][sf - 5];
}

/** base + offset, held inside the driver's range. */
inline uint8_t withOffset(uint8_t base, int8_t offset, uint8_t min, uint8_t max)
{
    const int peak = static_cast<int>(base) + offset;
    return static_cast<uint8_t>(peak < min ? min : (peak > max ? max : peak));
}

} // namespace MeshCoreCadPeak
