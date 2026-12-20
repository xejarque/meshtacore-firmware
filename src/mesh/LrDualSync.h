#pragma once

#include <stdint.h>

namespace LrDualSync
{
constexpr uint8_t DEFAULT_MT_SYNC = 0x2B;
constexpr uint8_t DEFAULT_MC_SYNC = 0x12;
constexpr uint16_t DEFAULT_MT_PREAMBLE = 16;
constexpr uint16_t DEFAULT_MC_PREAMBLE_LOW_SF = 32;
constexpr uint64_t MAX_WINDOW_US = 5000000ULL;

struct Config {
    bool enabled = false;
    uint8_t baseSyncWord = DEFAULT_MT_SYNC;
    uint8_t altSyncWord = DEFAULT_MC_SYNC;
    uint32_t switchUs = 0;
    uint32_t holdUs = 0;
};

enum class Phase : uint8_t { Idle, WaitSwitch, HoldAlt };

enum class ActionType : uint8_t { None, WriteAlt, WriteBase };

struct Action {
    ActionType type = ActionType::None;
    uint8_t syncWord = 0;
    uint32_t generation = 0;
};

struct IrqFlags {
    bool preamble = false;
    bool headerValid = false;
    bool terminal = false; // RX_DONE, TIMEOUT, CRC_ERR, or unmasked HEADER_ERR
};

inline uint32_t bwKhzToHz(float bwKhz)
{
    if (!(bwKhz > 0.0f) || bwKhz > 2000.0f)
        return 0;
    return static_cast<uint32_t>(bwKhz * 1000.0f + 0.5f);
}

inline uint16_t meshCorePreambleForSf(uint8_t sf)
{
    return sf <= 8 ? DEFAULT_MC_PREAMBLE_LOW_SF : DEFAULT_MT_PREAMBLE;
}

inline Config computeConfig(bool hybridEnabled, bool altModem, uint8_t mtSyncWord, uint8_t mcSyncWord, uint16_t mtPreambleLen,
                            uint8_t sf, uint32_t bwHz)
{
    if (!hybridEnabled || altModem || mtSyncWord != DEFAULT_MT_SYNC || mcSyncWord != DEFAULT_MC_SYNC || bwHz == 0)
        return {};
    if (sf < 5 || sf > 8)
        return {};
    const uint16_t mcPreambleLen = meshCorePreambleForSf(sf);
    if (mtPreambleLen != DEFAULT_MT_PREAMBLE || mcPreambleLen <= mtPreambleLen)
        return {};

    // Scale ZephtaCore's measured SF7/BW62.5 (Ts=2048 us) window: +40 ms switch, +62 ms hold.
    const uint64_t scale = 1000000ULL << sf;
    const uint64_t divisor = 2048ULL * bwHz;
    const uint64_t switchUs = (40000ULL * scale + divisor / 2) / divisor;
    const uint64_t holdUs = (62000ULL * scale + divisor / 2) / divisor;
    if (switchUs == 0 || holdUs == 0 || switchUs > MAX_WINDOW_US || holdUs > MAX_WINDOW_US)
        return {};

    return {true, DEFAULT_MT_SYNC, DEFAULT_MC_SYNC, static_cast<uint32_t>(switchUs), static_cast<uint32_t>(holdUs)};
}

class State
{
  public:
    void configure(const Config &cfg)
    {
        cancel();
        config_ = cfg;
    }

    void cancel()
    {
        phase_ = Phase::Idle;
        startUs_ = 0;
        deadlineUs_ = 0;
        restorePending_ = false;
        ++generation_;
    }

    void noteChipSyncWord(uint8_t word, bool ok)
    {
        chipSyncWord_ = ok ? word : 0;
        chipSyncWordValid_ = ok;
    }

    bool isEnabled() const { return config_.enabled; }
    bool isActive() const { return phase_ != Phase::Idle; }
    bool isWaitingSwitch() const { return phase_ == Phase::WaitSwitch; }
    bool isHoldingAlt() const { return phase_ == Phase::HoldAlt; }
    bool isRestorePending() const { return restorePending_; }
    Phase phase() const { return phase_; }
    const Config &config() const { return config_; }
    uint32_t generation() const { return generation_; }
    uint8_t chipSyncWord() const { return chipSyncWord_; }
    bool chipSyncWordValid() const { return chipSyncWordValid_; }

    uint32_t remainingUs(uint32_t nowUs) const
    {
        if (phase_ == Phase::Idle || restorePending_)
            return 0;
        const int32_t diff = static_cast<int32_t>(deadlineUs_ - nowUs);
        return diff > 0 ? static_cast<uint32_t>(diff) : 0;
    }

    bool isDue(uint32_t nowUs) const
    {
        return phase_ != Phase::Idle && !restorePending_ && static_cast<int32_t>(nowUs - deadlineUs_) >= 0;
    }

    // Returns true when a new acquisition starts its WaitSwitch window.
    bool onIrq(const IrqFlags &irq, uint32_t nowUs)
    {
        if (!config_.enabled)
            return false;
        if (irq.terminal) {
            if (phase_ == Phase::WaitSwitch)
                cancel();
            return false;
        }
        if (irq.headerValid) {
            if (phase_ == Phase::WaitSwitch)
                cancel();
            return false;
        }
        if (phase_ != Phase::Idle || !irq.preamble)
            return false;

        phase_ = Phase::WaitSwitch;
        startUs_ = nowUs;
        deadlineUs_ = nowUs + config_.switchUs;
        restorePending_ = false;
        ++generation_;
        return true;
    }

    // Inspects deadline and live IRQ flags without assuming the SPI write succeeded.
    Action takeDueAction(uint32_t nowUs, const IrqFlags &irq)
    {
        if (!config_.enabled || phase_ == Phase::Idle)
            return {};
        if (irq.terminal) {
            if (phase_ == Phase::HoldAlt)
                return {ActionType::WriteBase, config_.baseSyncWord, generation_};
            cancel();
            return {};
        }
        if (phase_ == Phase::WaitSwitch) {
            if (irq.headerValid) {
                cancel();
                return {};
            }
            if (static_cast<int32_t>(nowUs - deadlineUs_) < 0)
                return {};
            return {ActionType::WriteAlt, config_.altSyncWord, generation_};
        }
        // HoldAlt: never disturb a valid in-flight header/payload; restore once the frame ends.
        if (irq.headerValid) {
            restorePending_ = true;
            return {};
        }
        if (!restorePending_ && static_cast<int32_t>(nowUs - deadlineUs_) < 0)
            return {};
        return {ActionType::WriteBase, config_.baseSyncWord, generation_};
    }

    // Returns WriteBase when continuous RX finished a frame while holding altSyncWord.
    Action beginRxEnd(bool chipStillInRx)
    {
        if (phase_ == Phase::HoldAlt) {
            if (chipStillInRx)
                return {ActionType::WriteBase, config_.baseSyncWord, generation_};
            cancel();
            return {};
        }
        if (phase_ == Phase::WaitSwitch)
            cancel();
        return {};
    }

    // Applies the result of a previously requested action if its generation is still current.
    void completeAction(const Action &action, bool ok, uint32_t nowUs)
    {
        if (action.type == ActionType::None || action.generation != generation_)
            return;
        if (action.type == ActionType::WriteAlt) {
            noteChipSyncWord(action.syncWord, ok);
            if (ok) {
                phase_ = Phase::HoldAlt;
                startUs_ = nowUs;
                deadlineUs_ = nowUs + config_.holdUs;
                restorePending_ = false;
            } else {
                cancel();
            }
        } else if (action.type == ActionType::WriteBase) {
            noteChipSyncWord(action.syncWord, ok);
            cancel();
        }
    }

  private:
    Config config_;
    Phase phase_ = Phase::Idle;
    uint32_t generation_ = 0;
    uint32_t startUs_ = 0;
    uint32_t deadlineUs_ = 0;
    uint8_t chipSyncWord_ = 0;
    bool chipSyncWordValid_ = false;
    bool restorePending_ = false;
};
} // namespace LrDualSync
