// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 drivers/lora/lr20xx/lr20xx_lora.c (MIT): LICENSES/MIT-ZephCore.txt. The values are Semtech's
// smtc_shield_lr2021_common_pa_{lf,hf}_pwr_cfg (usp v1.3.0, examples/radio_hal/pa_tables_lr20xx_common.c, Clear BSD).
#pragma once

#include <cstddef>
#include <cstdint>

// The LR2021 power amplifier settings Semtech measured for each whole dBm. The three fields are a matched set: never
// change one alone. These are the default; a board with its own calibration (LR2021_CUSTOM_PA_TABLE) keeps its table.
namespace LR2021SemtechPa
{

struct Level {
    int8_t halfDbm;    // SetTxParams power, in half-dBm
    uint8_t dutyCycle; // SetPaConfig duty cycle of the PA in use (LF: 0-7, HF: 16-31)
    uint8_t lfSlices;  // SetPaConfig LF slices; 7 ("LF PA unused") on the HF path
};

constexpr int8_t LF_MIN_DBM = -10;
constexpr int8_t LF_MAX_DBM = 22;
constexpr int8_t HF_MIN_DBM = -17;
constexpr int8_t HF_MAX_DBM = 12;

constexpr Level LF[] = {
    {-8, 3, 0},  {-6, 3, 0},  {0, 1, 0},  {2, 1, 0},  {2, 2, 0},  {4, 2, 0},  {8, 0, 1},  {6, 1, 2},  {6, 5, 0},
    {12, 1, 1},  {16, 1, 0},  {18, 1, 0}, {18, 2, 0}, {20, 2, 0}, {22, 2, 0}, {16, 5, 1}, {28, 0, 1}, {28, 0, 2},
    {28, 4, 0},  {30, 1, 2},  {32, 1, 2}, {28, 4, 2}, {30, 4, 2}, {32, 4, 2}, {34, 4, 2}, {36, 4, 2}, {34, 7, 3},
    {38, 4, 4},  {38, 5, 7},  {40, 5, 7}, {42, 5, 6}, {44, 5, 6}, {44, 7, 7},
};

constexpr Level HF[] = {
    {-39, 28, 7}, {-38, 18, 7}, {-35, 19, 7}, {-31, 24, 7}, {-29, 19, 7}, {-26, 24, 7}, {-24, 17, 7}, {-21, 23, 7},
    {-19, 18, 7}, {-17, 16, 7}, {-14, 21, 7}, {-12, 18, 7}, {-10, 16, 7}, {-8, 16, 7},  {-5, 24, 7},  {-2, 27, 7},
    {1, 29, 7},   {2, 26, 7},   {4, 25, 7},   {7, 28, 7},   {8, 20, 7},   {11, 28, 7},  {13, 27, 7},  {16, 30, 7},
    {17, 28, 7},  {17, 16, 7},  {22, 30, 7},  {24, 30, 7},  {24, 26, 7},  {24, 16, 7},
};

static_assert(sizeof(LF) / sizeof(LF[0]) == LF_MAX_DBM - LF_MIN_DBM + 1, "LF table must cover every dBm in its range");
static_assert(sizeof(HF) / sizeof(HF[0]) == HF_MAX_DBM - HF_MIN_DBM + 1, "HF table must cover every dBm in its range");

constexpr int8_t clampDbm(int8_t dbm, int8_t lo, int8_t hi)
{
    return dbm < lo ? lo : (dbm > hi ? hi : dbm);
}

/** Semtech's setting for a power on one band, the power clamped to that band's table as ZephCore does. */
constexpr const Level &level(int8_t dbm, bool highFreq)
{
    return highFreq ? HF[clampDbm(dbm, HF_MIN_DBM, HF_MAX_DBM) - HF_MIN_DBM]
                    : LF[clampDbm(dbm, LF_MIN_DBM, LF_MAX_DBM) - LF_MIN_DBM];
}

// RadioLib's LR2021 table layout (setPaTable): 32 entries from -9 dBm on LF and from -19 dBm on HF, and the HF duty cycle
// stored as an offset from 16 so it fits the entry's 4-bit field.
constexpr size_t RADIOLIB_TABLE_LEN = 32;
constexpr int8_t RADIOLIB_LF_FIRST_DBM = -9;
constexpr int8_t RADIOLIB_HF_FIRST_DBM = -19;
constexpr uint8_t RADIOLIB_HF_DUTY_BASE = 16;

/** The power a RadioLib table entry stands for. */
constexpr int8_t radioLibEntryDbm(size_t index, bool highFreq)
{
    return static_cast<int8_t>((highFreq ? RADIOLIB_HF_FIRST_DBM : RADIOLIB_LF_FIRST_DBM) + static_cast<int>(index));
}

/** Fill a RadioLib LR2021 PA table (any entry type with paDutyCycle, paSlices and paVal) with Semtech's levels. */
template <typename Entry> void fillRadioLibTable(Entry (&table)[RADIOLIB_TABLE_LEN], bool highFreq)
{
    for (size_t i = 0; i < RADIOLIB_TABLE_LEN; i++) {
        const Level &l = level(radioLibEntryDbm(i, highFreq), highFreq);
        table[i].paDutyCycle = static_cast<uint8_t>(highFreq ? l.dutyCycle - RADIOLIB_HF_DUTY_BASE : l.dutyCycle);
        table[i].paSlices = l.lfSlices;
        table[i].paVal = l.halfDbm;
    }
}

} // namespace LR2021SemtechPa
