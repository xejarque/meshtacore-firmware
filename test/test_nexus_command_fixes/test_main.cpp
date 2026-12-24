// Unit tests for the /mtc command fixes ported from Jentastic 2.8.301 (NexusCommands.cpp, NexusModule.cpp,
// NexusMeshtacoreVolt.cpp) and from 2.8.302 (NexusDeferredJobs.cpp): replies that were lost, overwritten or wrong, and arguments
// that stored or acted on bad data.
//
// What is under test:
//   - finishNexusCommandReply(): a command that wrote nothing is still answered; the ones that must be quiet are.
//   - Argument checks: GROUP, FEATURES, SKEY, ZH IMPORT, FSIG.
//   - Replies that another block overwrote or misformatted: SECURITY, WATCH STATS, CHECKSIG.
//   - NETSCAN / CLIENTSCAN when the packet cannot be allocated.
//   - interceptOutgoing(): an emoji reaction must not set the OK-to-MQTT bit.
//   - isRelayedText(): BASETEXTS has to recognize the encrypted duplicate of a text it relayed.
//   - runVoltageAutomations(): a WAKE rule while hibernating, where every check is a single pass.
//   - The deferred jobs (NexusDeferredJobs.cpp): sends, BSAVE and macros wait for runOnce(), off the dispatcher's stack.
//   - FIREWALL <section>, and the CORE_PORTNUMS_ONLY exemption of the Nexus channels.
//   - CONVOLUTIONAL (LR2021): off until asked, and switching it on says who stops hearing this node.
//   - Commands that left a node unreachable or changed: ADDCH, LORA, SECURITY REQ_SIG from the mesh, NAME, OWNER.
//
// Why it matters: the command line is often the only way into a remote node. A silent or wrong answer makes the operator
// repeat or trust the wrong thing, a half-written key locks them out, and a WAKE rule that never fires leaves the node
// asleep for good.
//
// Regressions guarded: each case names the behaviour before the fix, and fails when that code is put back.
#include "Channels.h"
#include "NodeDB.h"
#include "PowerStatus.h"
#include "Router.h"
#include "TestUtil.h"
#include "detect/LoRaRadioType.h"
#include "support/NexusModuleTestShim.h"
#include <string.h>
#include <unity.h>

namespace
{

using meshtastic::NexusModule;
using meshtastic::NexusModuleTestShim;

// One module for the whole suite: a NexusModule keeps a few bytes for good, and LeakSanitizer reports a destroyed one.
NexusModuleTestShim *module;
// Only the send cases install it: the others rely on there being no router.
Router *sendingRouter;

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

// A send from inside the command loops the broadcast back through every module on top of the dispatcher's stack.
void test_a_send_command_leaves_the_packet_for_run_once()
{
    router = sendingRouter;
    assertReplyHas("Text sent", module->dispatch("TEXT hello"));
    TEST_ASSERT_EQUAL_INT(1, module->pendingJobs());
    module->runPendingJobs();
    TEST_ASSERT_EQUAL_INT(0, module->pendingJobs());
    router = nullptr;
}

void test_a_send_that_does_not_fit_in_the_queue_is_not_confirmed()
{
    router = sendingRouter;
    for (int i = 0; i < 4; i++)
        assertReplyHas("Text sent", module->dispatch("TEXT hello"));
    assertReplyHas("queue full", module->dispatch("TEXT hello"));
    module->runPendingJobs();
    router = nullptr;
}

void test_a_config_backup_waits_for_run_once()
{
    TEST_ASSERT_EQUAL_STRING("", module->dispatch("BSAVE"));
    TEST_ASSERT_EQUAL_INT(1, module->pendingJobs());
    module->runPendingJobs();
    TEST_ASSERT_EQUAL_INT(0, module->pendingJobs());
}

void test_a_macro_runs_from_run_once_not_inside_the_command()
{
    module->run("MACRO SET quiet FEATURES BASEFILL OFF");
    module->dispatch("MR quiet");
    TEST_ASSERT_EQUAL_INT(1, module->pendingJobs());
    assertReplyHas("BASEFILL:ON", module->dispatch("FEATURES"));
    module->runPendingJobs();
    assertReplyHas("BASEFILL:off", module->dispatch("FEATURES"));
    module->run("FEATURES OFF");
}

// The length passed to strncasecmp() included the terminator, so a section never matched.
void test_firewall_with_a_section_answers_like_the_section()
{
    static char direct[meshtastic::NEXUS_MAX_REPLY];
    strncpy(direct, module->run("DROPS"), sizeof(direct) - 1);
    TEST_ASSERT_EQUAL_STRING(direct, module->run("FIREWALL DROPS"));
    TEST_ASSERT_EQUAL_STRING(direct, module->run("FW DROPS"));
}

// The next rule, or the hibernation that follows, may put the node to sleep before runOnce() comes round again.
void test_a_volt_rule_sends_before_the_node_can_go_to_sleep()
{
    static meshtastic::PowerStatus low(meshtastic::OptTrue, meshtastic::OptFalse, meshtastic::OptFalse, 3400, 10);
    meshtastic::PowerStatus *const boardStatus = powerStatus;
    powerStatus = &low;
    router = sendingRouter;
    NexusModule::NexusVoltRule &warn = module->volt_rules[1]; // slot 0 has already fired
    warn.mv = 3500;
    warn.direction = NexusModule::NEXUS_VOLT_DIR_LOW;
    warn.action = NexusModule::NEXUS_VOLT_ACT_CMD;
    strncpy(warn.command, "TEXT low battery", sizeof(warn.command) - 1);

    for (int reading = 0; reading < 5; reading++) // past the debounce: the rule fires once
        module->evaluateVoltRules();

    assertReplyHas("Text sent", module->lastReply());
    TEST_ASSERT_EQUAL_INT(0, module->pendingJobs());
    warn = NexusModule::NexusVoltRule{};
    router = nullptr;
    powerStatus = boardStatus;
}

void test_a_nexus_channel_keeps_every_port_under_core_portnums_only()
{
    constexpr auto coreOnly = meshtastic_Config_DeviceConfig_RebroadcastMode_CORE_PORTNUMS_ONLY;
    TEST_ASSERT_TRUE(meshtastic::corePortsOnlyApplies(coreOnly, false));
    TEST_ASSERT_FALSE(meshtastic::corePortsOnlyApplies(coreOnly, true));
    TEST_ASSERT_FALSE(meshtastic::corePortsOnlyApplies(meshtastic_Config_DeviceConfig_RebroadcastMode_ALL, false));
}

// Stands for an LR2021 (or, with supported = false, any other radio).
class ConvolutionalRadio : public RadioInterface
{
  public:
    ErrorCode send(meshtastic_MeshPacket *packet) override
    {
        packetPool.release(packet);
        return ERRNO_OK;
    }
    uint32_t getPacketTime(uint32_t, bool) override { return 0; }

    int16_t setConvolutionalCodingRate(uint8_t raw) override
    {
        if (!supported)
            return RadioInterface::setConvolutionalCodingRate(raw);
        rate = raw;
        return 0;
    }
    uint8_t getConvolutionalCodingRate() const override { return rate; }

    bool supported = true;
    uint8_t rate = 0;
};

void test_convolutional_is_off_until_asked_and_warns_who_stops_hearing()
{
    ConvolutionalRadio *radio = new ConvolutionalRadio();
    sendingRouter->addInterface(std::unique_ptr<RadioInterface>(radio));
    router = sendingRouter;

    assertReplyHas("CONVOLUTIONAL: OFF", module->dispatch("CONVOLUTIONAL"));
    TEST_ASSERT_EQUAL_UINT8(0, radio->rate);

    const char *warning = module->dispatch("CONVOLUTIONAL ON");
    TEST_ASSERT_EQUAL_UINT8(8, radio->rate);
    assertReplyHas("Only LR2021 nodes can hear you", warning);
    assertReplyHas("MeshCore", warning);

    module->dispatch("CONV OFF");
    TEST_ASSERT_EQUAL_UINT8(0, radio->rate);

    radio->supported = false;
    assertReplyHas("LR2021 only", module->dispatch("CONVOLUTIONAL ON"));

    router = nullptr;
}

int channelsInUse()
{
    int used = 0;
    for (int i = 0; i < MAX_NUM_CHANNELS; i++)
        used += channels.getByIndex(i).role != meshtastic_Channel_Role_DISABLED;
    return used;
}

// A channel created with a cut name or without the key asked for looks right and talks to nobody, or to everybody.
void test_addch_creates_nothing_from_a_bad_name_or_key()
{
    const int before = channelsInUse();
    assertReplyHas("name too long", module->run("ADDCH twelve_bytes AQ=="));
    assertReplyHas("Invalid PSK", module->run("ADDCH Mountain QUJD"));                     // three bytes
    assertReplyHas("Invalid PSK", module->run("ADDCH Mountain 1PG7*iKywqP7u0sF5Iv2Rw==")); // a mistyped character
    TEST_ASSERT_EQUAL_INT(before, channelsInUse());

    assertReplyHas("Added", module->run("ADDCH elevenbytes 000102030405060708090a0b0c0d0e0f"));
    TEST_ASSERT_EQUAL_INT(before + 1, channelsInUse());
}

void test_lora_refuses_what_the_chip_cannot_do()
{
    const LoRaRadioType previous = radioType;
    radioType = SX1262_RADIO;
    assertReplyHas("Cannot set 2.4GHz", module->run("LORA 7 800 5 2420"));
    radioType = LR1110_RADIO;
    assertReplyHas("31.25 kHz is not supported", module->run("LORA 7 31 5 869.5"));
    radioType = SX1280_RADIO;
    assertReplyHas("Cannot set Sub-GHz", module->run("LORA 7 125 5 869.5"));
    radioType = previous;
}

// With REQ_SIG on, an operator whose commands are not signed by a trusted key can no longer turn it off.
void test_req_sig_is_refused_to_a_remote_operator_who_does_not_sign()
{
    module->run("SECURITY RS OFF");
    meshtastic_MeshPacket remote = NexusModuleTestShim::ownPhonePacket();
    remote.from = 0x11223344;
    remote.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    assertReplyHas("lock you out", module->runFromMesh("SECURITY RS ON", remote));
    TEST_ASSERT_FALSE(module->securityRequiresSignature());

    module->run("SECURITY RS ON");
    TEST_ASSERT_TRUE(module->securityRequiresSignature());
    module->run("SECURITY RS OFF");
}

// Regression guard: NAME picked a new node number and stored nothing.
void test_name_keeps_the_node_number_and_whole_characters()
{
    const NodeNum before = myNodeInfo.my_node_num;
    assertReplyHas("Name set to 'Cumbre'", module->run("NAME Cumbre"));
    TEST_ASSERT_EQUAL_STRING("Cumbre", owner.long_name);
    module->run("OWNER ñññ Cumbre"); // three two-byte letters do not fit in four bytes
    TEST_ASSERT_EQUAL_STRING("ññ", owner.short_name);
    TEST_ASSERT_EQUAL_HEX32(before, myNodeInfo.my_node_num);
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
    sendingRouter = new Router();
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
    RUN_TEST(test_a_send_command_leaves_the_packet_for_run_once);
    RUN_TEST(test_a_send_that_does_not_fit_in_the_queue_is_not_confirmed);
    RUN_TEST(test_a_config_backup_waits_for_run_once);
    RUN_TEST(test_a_macro_runs_from_run_once_not_inside_the_command);
    RUN_TEST(test_firewall_with_a_section_answers_like_the_section);
    RUN_TEST(test_a_volt_rule_sends_before_the_node_can_go_to_sleep);
    RUN_TEST(test_a_nexus_channel_keeps_every_port_under_core_portnums_only);
    RUN_TEST(test_convolutional_is_off_until_asked_and_warns_who_stops_hearing);
    RUN_TEST(test_addch_creates_nothing_from_a_bad_name_or_key);
    RUN_TEST(test_lora_refuses_what_the_chip_cannot_do);
    RUN_TEST(test_req_sig_is_refused_to_a_remote_operator_who_does_not_sign);
    RUN_TEST(test_name_keeps_the_node_number_and_whole_characters);
    exit(UNITY_END());
}

void loop() {}
