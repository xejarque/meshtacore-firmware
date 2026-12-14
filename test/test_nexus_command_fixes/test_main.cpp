// Unit tests for the /mtc command fixes ported from Jentastic 2.8.301 (NexusCommands.cpp, NexusModule.cpp,
// NexusMeshtacoreVolt.cpp): replies that were lost, overwritten or wrong, and arguments that stored or acted on bad data.
//
// What is under test:
//   - finishNexusCommandReply(): a command that wrote nothing is still answered; the ones that must be quiet are.
//   - Argument checks: GROUP, FEATURES, SKEY, ZH IMPORT, FSIG.
//   - Replies that another block overwrote or misformatted: SECURITY, WATCH STATS, CHECKSIG.
//   - NETSCAN / CLIENTSCAN when the packet cannot be allocated.
//   - interceptOutgoing(): an emoji reaction must not set the OK-to-MQTT bit.
//   - isRelayedText(): BASETEXTS has to recognize the encrypted duplicate of a text it relayed.
//   - runVoltageAutomations(): a WAKE rule while hibernating, where every check is a single pass.
//
// Why it matters: the command line is often the only way into a remote node. A silent or wrong answer makes the operator
// repeat or trust the wrong thing, a half-written key locks them out, and a WAKE rule that never fires leaves the node
// asleep for good.
//
// Regressions guarded: each case names the behaviour before the fix, and fails when that code is put back.
#include "NodeDB.h"
#include "PowerStatus.h"
#include "TestUtil.h"
#include "support/NexusModuleTestShim.h"
#include <string.h>
#include <unity.h>

namespace
{

using meshtastic::NexusModule;
using meshtastic::NexusModuleTestShim;

// One module for the whole suite: a NexusModule keeps a few bytes for good, and LeakSanitizer reports a destroyed one.
NexusModuleTestShim *module;

void assertReplyHas(const char *expected, const char *reply)
{
    TEST_ASSERT_NOT_NULL_MESSAGE(strstr(reply, expected), reply);
}

void test_a_command_that_wrote_nothing_is_still_answered()
{
    assertReplyHas("'WHATEVER' gave no reply", module->replyForSilentCommand("WHATEVER"));
}

// The signal reports describe the packet that carried the command; this node's own packets have no signal to report.
void test_signal_reports_stay_quiet_about_this_nodes_own_commands()
{
    TEST_ASSERT_EQUAL_STRING("", module->run("SR"));
    TEST_ASSERT_EQUAL_STRING("", module->run("RT"));
    TEST_ASSERT_EQUAL_STRING("", module->run("RSSI"));
}

void test_group_without_a_known_subcommand_shows_its_usage()
{
    assertReplyHas("Groups:", module->run("GROUP"));
    assertReplyHas("ADD <name>", module->run("GROUP NOPE"));
}

void test_features_refuses_a_mask_that_is_only_partly_hex()
{
    assertReplyHas("bad hex", module->run("FEATURES 0x1zz"));
    TEST_ASSERT_EQUAL_UINT32(0, (uint32_t)module->getNexusFeaturesHex());
}

// CLIENT_BASE fill-in and early relay are upstream behaviour: on until disabled.
void test_features_shows_and_disables_the_client_base_behaviours()
{
    assertReplyHas("BASEFILL:ON BASEEARLY:ON", module->run("FEATURES"));
    assertReplyHas("BASEFILL off", module->run("FEATURES BASEFILL OFF"));
    assertReplyHas("BASEFILL:off BASEEARLY:ON", module->run("FEATURES"));
    assertReplyHas("BASEEARLY off", module->run("FEATURES BEARLY OFF"));
    TEST_ASSERT_EQUAL_UINT32(meshtastic::FEATURE_DISABLE_BASEFILL | meshtastic::FEATURE_DISABLE_BASEEARLY,
                             (uint32_t)module->getNexusFeaturesHex());
    module->setNexusFeaturesHex(0);
}

void test_skey_keeps_the_stored_key_when_the_new_one_is_invalid()
{
    assertReplyHas("updated", module->run("SKEY 1 abababababababababababababababababababababababababababababababab"));
    assertReplyHas("SKEY Error", module->run("SKEY 1 !QUJD")); // three bytes, not a key
    TEST_ASSERT_EQUAL_HEX8(0xab, module->secondaryKey(1)[0]);
}

void test_zh_import_says_when_the_text_is_too_long()
{
    assertReplyHas("too long", module->run("ZH IMPORT AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA"));
}

void test_fsig_takes_base64_with_letters_beyond_hex()
{
    assertReplyHas("(base64, 4B)", module->run("FSIG SET 1 c2lnbg=="));
}

void test_security_confirms_a_change_instead_of_printing_the_table()
{
    assertReplyHas("->", module->run("SECURITY AD ON"));
}

void test_watch_stats_says_which_node_it_has_not_heard()
{
    module->run("WATCH ADD !12345678");
    assertReplyHas("No packets seen", module->run("WATCH STATS !12345678"));
}

void test_checksig_marks_a_failed_signature()
{
    meshtastic_MeshPacket mp = NexusModuleTestShim::ownPhonePacket();
    mp.decoded.xeddsa_signature.size = 64;
    mp.xeddsa_signed = false;
    const char *reply = module->run("CHECKSIG", mp);
    TEST_ASSERT_EQUAL_STRING_LEN_MESSAGE("🚫", reply, strlen("🚫"), reply);
}

// The suite has no router, so no packet can be allocated: the scan must not stay "in progress".
void test_a_scan_that_cannot_send_says_so_and_can_be_retried()
{
    assertReplyHas("radio queue full", module->run("NETSCAN"));
    assertReplyHas("radio queue full", module->run("CLIENTSCAN"));
    TEST_ASSERT_FALSE(module->scanActive());
}

// Bit 0 of the bitfield is OK-to-MQTT, which only the operator's setting may turn on.
void test_an_emoji_reaction_does_not_allow_mqtt()
{
    meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
    mp.from = myNodeInfo.my_node_num;
    mp.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    mp.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    mp.decoded.payload.size = snprintf((char *)mp.decoded.payload.bytes, sizeof(mp.decoded.payload.bytes), "/emoji 👍");
    module->interceptOutgoing(&mp);
    TEST_ASSERT_EQUAL_UINT32(1, mp.decoded.emoji);
    TEST_ASSERT_EQUAL_UINT8(0, mp.decoded.bitfield & 1);
}

void test_the_encrypted_duplicate_of_a_relayed_text_is_recognized()
{
    meshtastic_MeshPacket text = meshtastic_MeshPacket_init_zero;
    text.from = 0x11;
    text.id = 7;
    text.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    text.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    meshtastic_MeshPacket duplicate = meshtastic_MeshPacket_init_zero;
    duplicate.from = 0x11;
    duplicate.id = 7;
    duplicate.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;

    module->base_texts = true;
    TEST_ASSERT_FALSE(module->isRelayedText(&duplicate));
    module->noteRelayedText(&text);
    TEST_ASSERT_TRUE(module->isRelayedText(&duplicate));
    duplicate.id = 8;
    TEST_ASSERT_FALSE(module->isRelayedText(&duplicate));
    module->base_texts = false;
    TEST_ASSERT_FALSE(module->isRelayedText(&text));
}

void test_a_wake_rule_fires_in_the_single_pass_a_hibernating_node_gets()
{
    static meshtastic::PowerStatus charged(meshtastic::OptTrue, meshtastic::OptFalse, meshtastic::OptFalse, 4100, 90);
    meshtastic::PowerStatus *const boardStatus = powerStatus; // put back below: LeakSanitizer must still reach it
    powerStatus = &charged;
    NexusModule::NexusVoltRule &wake = module->volt_rules[0];
    wake.mv = 3700;
    wake.direction = NexusModule::NEXUS_VOLT_DIR_HIGH;
    wake.action = NexusModule::NEXUS_VOLT_ACT_WAKE;
    module->setHibernatingForTest(true);

    module->evaluateVoltRules();

    TEST_ASSERT_FALSE(module->hibernating());
    wake = NexusModule::NexusVoltRule{};
    powerStatus = boardStatus;
}

} // namespace

void setUp(void) {}
void tearDown(void) {}

void setup()
{
    initializeTestEnvironment();
    nodeDB = new NodeDB();
    module = new NexusModuleTestShim();
    meshtastic::nexusModule = module;
    UNITY_BEGIN();
    RUN_TEST(test_a_command_that_wrote_nothing_is_still_answered);
    RUN_TEST(test_signal_reports_stay_quiet_about_this_nodes_own_commands);
    RUN_TEST(test_group_without_a_known_subcommand_shows_its_usage);
    RUN_TEST(test_features_refuses_a_mask_that_is_only_partly_hex);
    RUN_TEST(test_features_shows_and_disables_the_client_base_behaviours);
    RUN_TEST(test_skey_keeps_the_stored_key_when_the_new_one_is_invalid);
    RUN_TEST(test_zh_import_says_when_the_text_is_too_long);
    RUN_TEST(test_fsig_takes_base64_with_letters_beyond_hex);
    RUN_TEST(test_security_confirms_a_change_instead_of_printing_the_table);
    RUN_TEST(test_watch_stats_says_which_node_it_has_not_heard);
    RUN_TEST(test_checksig_marks_a_failed_signature);
    RUN_TEST(test_a_scan_that_cannot_send_says_so_and_can_be_retried);
    RUN_TEST(test_an_emoji_reaction_does_not_allow_mqtt);
    RUN_TEST(test_the_encrypted_duplicate_of_a_relayed_text_is_recognized);
    RUN_TEST(test_a_wake_rule_fires_in_the_single_pass_a_hibernating_node_gets);
    exit(UNITY_END());
}

void loop() {}
