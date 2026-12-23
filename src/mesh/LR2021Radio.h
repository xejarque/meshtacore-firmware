#pragma once
#if RADIOLIB_EXCLUDE_LR2021 != 1
#include <RadioLib.h>

/**
 * RadioLib's LR2021 plus the chip commands its module does not expose yet.
 */
class LR2021Radio : public LR2021
{
  public:
    using LR2021::LR2021;

    /** SetTempCompCfg modes (LR2021 datasheet, SetTempCompCfg). */
    enum class XtalTempComp : uint8_t { Disabled = 0x00, Relative = 0x01, Absolute = 0x02 };

    /**
     * Have the chip correct the drift of a plain 32 MHz crystal as it warms up during a transmission, without an NTC.
     * Only for boards without a TCXO; the setting is lost on reset, so it is sent again after each begin().
     */
    int16_t setXtalTempComp(XtalTempComp mode)
    {
        const uint8_t arg = static_cast<uint8_t>(mode);
        return getMod()->SPIwriteStream(CMD_SET_TEMP_COMP_CFG, &arg, sizeof(arg));
    }

  private:
    static constexpr uint16_t CMD_SET_TEMP_COMP_CFG = 0x0132;
};
#endif
