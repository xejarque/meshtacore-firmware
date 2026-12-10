#pragma once

#include <cstdint>

constexpr bool isLr20x0HighBand(float frequencyMHz)
{
    return frequencyMHz > 1500.0f;
}

// Whose PA table drives the sub-GHz amplifier.
enum class Lr20x0LfPaTable : uint8_t { RadioLib, Semtech, Board };

// Semtech's table and the boards' own (LR2021_CUSTOM_PA_TABLE) are measured around 868/915 MHz. Outside 500-1000 MHz
// RadioLib's, swept at 434 MHz, stays: Semtech's falls several dB short there at low powers (ZephCore LLD 05 §20).
constexpr Lr20x0LfPaTable lr20x0LfPaTable(float frequencyMHz, bool boardHasTable)
{
    return frequencyMHz < 500.0f || frequencyMHz > 1000.0f ? Lr20x0LfPaTable::RadioLib
           : boardHasTable                                 ? Lr20x0LfPaTable::Board
                                                           : Lr20x0LfPaTable::Semtech;
}

constexpr bool isLr20x0BandHop(float previousMHz, float requestedMHz)
{
    return previousMHz > 0.0f && requestedMHz > 0.0f && isLr20x0HighBand(previousMHz) != isLr20x0HighBand(requestedMHz);
}

// Path taken by LR20x0Interface::reconfigure() for a frequency change.
enum class Lr20x0ReconfigurePath : uint8_t { Incremental, FullBegin };

constexpr Lr20x0ReconfigurePath lr20x0ReconfigurePath(float previousMHz, float requestedMHz)
{
    return isLr20x0BandHop(previousMHz, requestedMHz) ? Lr20x0ReconfigurePath::FullBegin : Lr20x0ReconfigurePath::Incremental;
}
