// SPDX-License-Identifier: AGPL-3.0-only
// Unit tests for RadioLibInterface::applyNexusSyncwordOverride(), the one place the Nexus /mtc SYNCWORD value reaches a driver.
//
// What is under test:
//   - A non-zero override replaces the Meshtastic sync word the driver reads on its next modem configuration.
//   - Zero (/mtc SYNCWORD RESET) puts the default 0x2B back. It used to leave the old word in place until a reboot, so the
//     node kept transmitting on a sync word its own RX no longer listened for.
//   - With no Nexus module at all the default stands.
#include "MeshTypes.h"
#include "TestUtil.h"
#include <unity.h>

#include "configuration.h"
#include "mesh/MeshRadio.h"
#include "mesh/RadioLibInterface.h"
#include "modules/NexusModule.h"

namespace
{

// Only the sync word is read, so the pure virtuals are stubs and the chip is never touched.
class SyncWordRadio : public RadioLibInterface
{
  public:
    SyncWordRadio() : RadioLibInterface(nullptr, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC, RADIOLIB_NC) {}
    ~SyncWordRadio() { instance = nullptr; }

    uint8_t currentSyncWord() const { return syncWord; }
    void applyOverride() { applyNexusSyncwordOverride(); }

    uint32_t getPacketTime(uint32_t, bool = false) override { return 0; }
    bool isChannelActive() override { return false; }
    bool isActivelyReceiving() override { return false; }
    void addReceiveMetadata(meshtastic_MeshPacket *) override {}
    void setRadioIsr(void (*)()) override {}
    void clearRadioIsr() override {}
    int16_t getCurrentRSSI() override { return 0; }
};

void test_a_nonzero_override_replaces_the_sync_word()
{
    meshtastic::NexusModule nexus;
    meshtastic::nexusModule = &nexus;
    SyncWordRadio radio;
    nexus.syncword_override = 0x34;
    radio.applyOverride();
    TEST_ASSERT_EQUAL_HEX8(0x34, radio.currentSyncWord());
    meshtastic::nexusModule = nullptr;
}

void test_a_reset_override_restores_the_meshtastic_default_without_a_reboot()
{
    meshtastic::NexusModule nexus;
    meshtastic::nexusModule = &nexus;
    SyncWordRadio radio;
    nexus.syncword_override = 0x34;
    radio.applyOverride();
    TEST_ASSERT_EQUAL_HEX8(0x34, radio.currentSyncWord());

    nexus.syncword_override = 0; // /mtc SYNCWORD RESET
    radio.applyOverride();
    TEST_ASSERT_EQUAL_HEX8(0x2B, radio.currentSyncWord());
    meshtastic::nexusModule = nullptr;
}

void test_without_a_nexus_module_the_default_stands()
{
    meshtastic::nexusModule = nullptr;
    SyncWordRadio radio;
    radio.applyOverride();
    TEST_ASSERT_EQUAL_HEX8(0x2B, radio.currentSyncWord());
}

} // namespace

void setUp(void)
{
    // RadioInterface computes slotTimeMsec while it is constructed and needs a valid myRegion.
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_US;
    initRegion();
}
void tearDown(void) {}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_a_nonzero_override_replaces_the_sync_word);
    RUN_TEST(test_a_reset_override_restores_the_meshtastic_default_without_a_reboot);
    RUN_TEST(test_without_a_nexus_module_the_default_stands);
    exit(UNITY_END());
}

void loop() {}
