// Unit tests for what a node does with a TELEDIA part it receives (NexusModule::handleReceived, NexusTeleDia.cpp).
//
// What is under test: a part on a Nexus channel is relayed, logged and kept from the phone; anything else goes on as usual.
//
// Why it matters: the module answers STOP, so RoutingModule, which relays, never sees the packet. Without the explicit relay
// the telemetry dies at the first hop; without STOP the phone shows a line of binary text every day.
//
// Regressions guarded: dropping the sniffForRelay() call, or the channel check, fails the matching case.
#include "Channels.h"
#include "NodeDB.h"
#include "Router.h"
#include "TestUtil.h"
#include "support/NexusModuleTestShim.h"
#include <string.h>
#include <unity.h>

namespace
{

using meshtastic::NexusModuleTestShim;

constexpr uint8_t NEXUS_CHANNEL = 1;

class RelayCountingRouter : public Router
{
  public:
    int relayed = 0;

  protected:
    void sniffReceived(const meshtastic_MeshPacket *, const meshtastic_Routing *) override { relayed++; }
};

NexusModuleTestShim *module;
RelayCountingRouter *relay;

meshtastic_MeshPacket partFrom(NodeNum from, uint8_t channel, const char *text)
{
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = from;
    mp.to = NODENUM_BROADCAST;
    mp.channel = channel;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    mp.decoded.payload.size = snprintf((char *)mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes), "%s", text);
    return mp;
}

void test_a_part_on_the_nexus_channel_is_relayed_and_kept_from_the_phone()
{
    relay->relayed = 0;
    TEST_ASSERT_TRUE(module->receive(partFrom(0x11, NEXUS_CHANNEL,
                                              "TB:ab\x01"
                                              "cdefgh")) == ProcessMessage::STOP);
    TEST_ASSERT_EQUAL_INT(1, relay->relayed);
}

void test_the_same_text_on_another_channel_goes_on_as_usual()
{
    relay->relayed = 0;
    TEST_ASSERT_TRUE(module->receive(partFrom(0x11, 0,
                                              "TB:ab\x01"
                                              "cdefgh")) == ProcessMessage::CONTINUE);
    TEST_ASSERT_EQUAL_INT(0, relay->relayed);
}

void test_an_ordinary_text_on_the_nexus_channel_is_not_a_part()
{
    relay->relayed = 0;
    TEST_ASSERT_TRUE(module->receive(partFrom(0x11, NEXUS_CHANNEL, "TB: hi")) == ProcessMessage::CONTINUE);
    TEST_ASSERT_EQUAL_INT(0, relay->relayed);
}

} // namespace

void setUp(void) {}
void tearDown(void) {}

void setup()
{
    initializeTestEnvironment();
    nodeDB = new NodeDB();
    meshtastic_Channel &nexus = channels.getByIndex(NEXUS_CHANNEL);
    nexus.role = meshtastic_Channel_Role_SECONDARY;
    strncpy(nexus.settings.name, "Nexus", sizeof(nexus.settings.name) - 1);
    module = new NexusModuleTestShim();
    meshtastic::nexusModule = module;
    relay = new RelayCountingRouter();
    router = relay;
    UNITY_BEGIN();
    RUN_TEST(test_a_part_on_the_nexus_channel_is_relayed_and_kept_from_the_phone);
    RUN_TEST(test_the_same_text_on_another_channel_goes_on_as_usual);
    RUN_TEST(test_an_ordinary_text_on_the_nexus_channel_is_not_a_part);
    exit(UNITY_END());
}

void loop() {}
