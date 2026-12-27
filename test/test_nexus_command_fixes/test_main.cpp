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
//   - Commands that left a node unreachable or changed: ADDCH, LORA, SECURITY REQ_SIG from the mesh, NAME, OWNER, and
//     DELNODE / IGNORE aimed at this node itself.
//   - Hop masks: a limit above the start is refused, because other nodes drop such a packet.
//   - sendToNexusChannel(): an alert never goes out on the primary channel, usually a public one.
//   - VOLT rules: a HIB command is sent before the sleep, and REBOOT, which would loop, is refused and never run.
//   - stageLoRaConfig(): two radio commands within the 5 s wait both apply.
//   - runOnce(): a scan started late in a pass is not taken for one that began 49 days ago.
//   - shouldDropPacket(): DROP TR lets the answer to our own TRACE through, and only that.
//   - ALLOW_DM: the sender's key counts only when a PKI decrypt proved it.
//   - FREQSCAN measures the bandwidth asked for or refuses it, and FW ends every line of its report.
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
#include "UptimeClock.h"
#include "detect/LoRaRadioType.h"
#include "support/MockMeshService.h"
#include "support/NexusModuleTestShim.h"
#include <initializer_list>
#include <string.h>
#include <unity.h>

namespace
{

using meshtastic::NexusModule;
using meshtastic::NexusModuleTestShim;

// One module for the whole suite: a NexusModule keeps a few bytes for good, and LeakSanitizer reports a destroyed one.
NexusModuleTestShim *module;
// Counts what goes out. Each send takes 10 ms of the test clock when a case has frozen it.
class CountingRouter : public Router
{
  public:
    ErrorCode send(meshtastic_MeshPacket *packet) override
    {
        sent++;
        lastChannel = packet->channel;
        packetPool.release(packet);
        if (sendTakesTime)
            Time::advanceTestMillis(10);
        return ERRNO_OK;
    }

    int sent = 0;
    uint32_t lastChannel = 0;
    bool sendTakesTime = false;
};

// Only the send cases install them: the others rely on there being no router.
CountingRouter *sendingRouter;
MockMeshService *phoneService;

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

void connectMesh()
{
    sendingRouter->addInterface(std::unique_ptr<RadioInterface>(new ConvolutionalRadio()));
    sendingRouter->sent = 0;
    router = sendingRouter;
    service = phoneService;
}

void disconnectMesh()
{
    router = nullptr;
    service = nullptr;
}

// hop_limit above hop_start is what a forged packet looks like: other nodes drop it, and the operator is never heard.
void test_a_hop_mask_with_its_limit_above_the_start_is_refused()
{
    assertReplyHas("limit <= start", module->run("HOPMASK 3 5"));
    TEST_ASSERT_FALSE(module->hop_mask_active);
    assertReplyHas("limit <= start", module->run("CHM 0 3 5"));
    TEST_ASSERT_EQUAL_UINT8(0, module->nexus_per_ch_hopmask[0].active);
    assertReplyHas("limit <= start", module->run("PHM NI 3 5"));
    for (const auto &mask : module->nexus_per_port_hopmask)
        TEST_ASSERT_EQUAL_UINT8(0, mask.active);

    assertReplyHas("Start:5, Limit:3", module->run("HOPMASK 5 3"));
    assertReplyHas("Start:4, Limit:4", module->run("HOPMASK 4 4"));
    module->run("HOPMASK OFF");
}

void test_an_alert_without_a_nexus_channel_stays_off_the_air()
{
    connectMesh();
    TEST_ASSERT_FALSE(module->sendToNexusChannel("alert", 5));
    TEST_ASSERT_EQUAL_INT(0, sendingRouter->sent);

    meshtastic_Channel &channel = channels.getByIndex(2);
    const meshtastic_Channel before = channel;
    channel.role = meshtastic_Channel_Role_SECONDARY;
    channel.has_settings = true;
    strcpy(channel.settings.name, "Nexus");
    TEST_ASSERT_TRUE(module->sendToNexusChannel("alert", 5));
    TEST_ASSERT_EQUAL_INT(1, sendingRouter->sent);
    TEST_ASSERT_EQUAL_UINT32(2, sendingRouter->lastChannel);
    channel = before;
    disconnectMesh();
}

// The old code went to deep sleep in the same pass, with the command's packet still in the radio queue.
void test_a_hib_rule_waits_for_its_command_to_be_sent()
{
    static meshtastic::PowerStatus low(meshtastic::OptTrue, meshtastic::OptFalse, meshtastic::OptFalse, 3400, 10);
    meshtastic::PowerStatus *const boardStatus = powerStatus;
    powerStatus = &low;
    router = sendingRouter;
    Time::setTestMillis(600000);
    NexusModule::NexusVoltRule &hib = module->volt_rules[2];
    hib.mv = 3500;
    hib.direction = NexusModule::NEXUS_VOLT_DIR_LOW;
    hib.action = NexusModule::NEXUS_VOLT_ACT_HIBERNATE;
    strncpy(hib.command, "TEXT going to sleep", sizeof(hib.command) - 1);

    for (int reading = 0; reading < 5; reading++)
        module->evaluateVoltRules();

    assertReplyHas("Text sent", module->lastReply());
    TEST_ASSERT_TRUE(module->hibernating());
    TEST_ASSERT_TRUE(module->hibernateSleepPending);
    module->serviceHibernateSleep();
    TEST_ASSERT_TRUE(module->hibernateSleepPending);

    module->run("VOLT WAKE"); // cancels it: past the wait the node stays awake
    Time::advanceTestMillis(5001);
    module->serviceHibernateSleep();
    TEST_ASSERT_FALSE(module->hibernateSleepPending);

    module->run("VOLT 3 OFF");
    Time::useRealClock();
    router = nullptr;
    powerStatus = boardStatus;
}

void test_a_volt_rule_never_reboots_the_node()
{
    assertReplyHas("refused, REBOOT", module->run("VOLT 4 3.5 LOW CMD REBOOT"));
    TEST_ASSERT_EQUAL_UINT16(0, module->volt_rules[3].mv);

    // One saved in the vault by an earlier version
    static meshtastic::PowerStatus low(meshtastic::OptTrue, meshtastic::OptFalse, meshtastic::OptFalse, 3400, 10);
    meshtastic::PowerStatus *const boardStatus = powerStatus;
    powerStatus = &low;
    NexusModule::NexusVoltRule &old = module->volt_rules[3];
    old.mv = 3500;
    old.direction = NexusModule::NEXUS_VOLT_DIR_LOW;
    old.action = NexusModule::NEXUS_VOLT_ACT_CMD;
    strncpy(old.command, "REBOOT", sizeof(old.command) - 1);
    assertReplyHas("BASEFILL", module->run("FEATURES"));
    for (int reading = 0; reading < 5; reading++)
        module->evaluateVoltRules();
    assertReplyHas("BASEFILL", module->lastReply()); // REBOOT would have left its own reply

    module->run("VOLT 4 OFF");
    powerStatus = boardStatus;
}

void test_a_radio_command_keeps_the_lora_change_still_waiting()
{
    const LoRaRadioType previous = radioType;
    radioType = SX1262_RADIO;
    module->dropStagedLoRa();
    assertReplyHas("LoRa accepted", module->run("LORA 9 125 6 869.5"));
    assertReplyHas("Preamble Length set", module->run("PREAMBLE 16"));

    const meshtastic_Config_LoRaConfig *staged = module->stagedLoRa();
    TEST_ASSERT_NOT_NULL(staged);
    TEST_ASSERT_FALSE(staged->use_preset);
    TEST_ASSERT_EQUAL_UINT32(9, staged->spread_factor);
    TEST_ASSERT_EQUAL_UINT32(125, staged->bandwidth);
    TEST_ASSERT_EQUAL_FLOAT(869.5f, staged->override_frequency);

    module->dropStagedLoRa();
    module->preamble_override = 0;
    radioType = previous;
}

// The waiting change is a full copy of the LoRa config: a setting applied at once must reach it too.
void test_a_setting_changed_at_once_survives_the_lora_change_still_waiting()
{
    const LoRaRadioType previous = radioType;
    const meshtastic_Config_LoRaConfig before = config.lora;
    radioType = SX1262_RADIO;
    module->dropStagedLoRa();
    assertReplyHas("LoRa accepted", module->run("LORA 9 125 6 869.5"));
    module->run("TXPOWER 10");
    module->run("TX OFF");
    module->run("OKTOMQTT ON");
    module->run("IGNOREMQTT ON");

    const meshtastic_Config_LoRaConfig *staged = module->stagedLoRa();
    TEST_ASSERT_NOT_NULL(staged);
    TEST_ASSERT_EQUAL_INT(10, staged->tx_power);
    TEST_ASSERT_FALSE(staged->tx_enabled);
    TEST_ASSERT_TRUE(staged->config_ok_to_mqtt);
    TEST_ASSERT_TRUE(staged->ignore_mqtt);
    TEST_ASSERT_EQUAL_UINT32(9, staged->spread_factor);

    module->dropStagedLoRa();
    config.lora = before;
    radioType = previous;
}

// A rule's REBOOT repeats after every boot, so it is refused however the command reaches it.
void test_a_volt_rule_cannot_reboot_through_redirect_or_a_macro()
{
    module->runVoltCommand("R CH 0 REBOOT");
    assertReplyHas("REBOOT ignored", module->lastReply());

    module->run("MACRO SET boom REBOOT");
    module->runVoltCommand("MR boom");
    assertReplyHas("REBOOT ignored", module->lastReply());

    // The same macro run by hand still reboots.
    module->run("MR boom");
    TEST_ASSERT_NULL(strstr(module->lastReply(), "REBOOT ignored"));
    rebootAtMsec = 0;
    module->run("MACRO DEL boom");
}

// A sequence macro runs its steps from later runOnce() passes, after the rule that started it has returned.
void test_a_volt_rule_cannot_reboot_through_a_macro_sequence()
{
    Time::setTestMillis(900000);
    module->run("MACRO SET boom2 FEATURES;REBOOT");
    module->runVoltCommand("MR boom2");
    module->runOncePass();
    Time::setTestMillis(911000);
    module->runOncePass();
    assertReplyHas("REBOOT ignored", module->lastReply());

    rebootAtMsec = 0;
    module->run("MACRO DEL boom2");
    Time::useRealClock();
}

// runOnce() reads the clock first and runs the queued commands later, so the scan starts after that reading.
void test_a_scan_started_during_a_pass_lasts_its_minute()
{
    connectMesh();
    sendingRouter->sendTakesTime = true;
    Time::setTestMillis(600000);
    module->dispatch("TEXT hello");
    module->dispatch("FW NETSCAN");
    module->runOncePass();
    TEST_ASSERT_TRUE(module->scanActive());

    Time::advanceTestMillis(60001);
    module->runOncePass();
    TEST_ASSERT_FALSE(module->scanActive());

    Time::useRealClock();
    sendingRouter->sendTakesTime = false;
    disconnectMesh();
}

void test_drop_tr_lets_only_the_answer_to_our_own_trace_through()
{
    meshtastic_MeshPacket answer = meshtastic_MeshPacket_init_zero;
    answer.from = 0x11223344;
    answer.to = myNodeInfo.my_node_num;
    answer.id = 0x501;
    answer.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    answer.decoded.portnum = meshtastic_PortNum_TRACEROUTE_APP;
    answer.decoded.request_id = 0x77;
    meshtastic_MeshPacket request = answer;
    request.decoded.request_id = 0;
    meshtastic_MeshPacket forAnother = answer;
    forAnother.to = 0x55667788;

    module->drop_traceroute = true;
    TEST_ASSERT_TRUE(module->shouldDropPacket(answer)); // no TRACE of ours is running
    module->trace_active = true;
    TEST_ASSERT_FALSE(module->shouldDropPacket(answer));
    TEST_ASSERT_TRUE(module->shouldDropPacket(request));
    TEST_ASSERT_TRUE(module->shouldDropPacket(forAnother));
    module->drop_traceroute = false;

    // The same with the traceroute rate limit used up
    module->drop_rl_trace = true;
    module->rl_trace_limit = 1;
    module->rl_tokens[1] = 0;
    module->rl_last_refill = Time::getMillis();
    TEST_ASSERT_TRUE(module->shouldDropPacket(request));
    TEST_ASSERT_FALSE(module->shouldDropPacket(answer));
    module->drop_rl_trace = false;
    module->rl_trace_limit = 0;
    module->trace_active = false;
}

// A packet from UDP or MQTT keeps whatever public_key its sender wrote.
void test_a_dm_command_needs_a_key_proven_by_pki()
{
    meshtastic_MeshPacket dm = meshtastic_MeshPacket_init_zero;
    dm.from = 0x11223344;
    dm.to = myNodeInfo.my_node_num;
    dm.id = 0x601;
    dm.transport_mechanism = meshtastic_MeshPacket_TransportMechanism_TRANSPORT_LORA;
    dm.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    dm.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    dm.decoded.payload.size =
        snprintf((char *)dm.decoded.payload.bytes, sizeof(dm.decoded.payload.bytes), "/mtc FEATURES BASEFILL OFF");
    dm.public_key.size = 32;
    memset(dm.public_key.bytes, 0x5A, 32);
    module->setSecondaryKey(4, 0x5A);
    module->run("SECURITY AD ON");

    module->receive(dm);
    assertReplyHas("BASEFILL:ON", module->dispatch("FEATURES"));

    dm.id = 0x602;
    dm.pki_encrypted = true;
    module->receive(dm);
    assertReplyHas("BASEFILL:off", module->dispatch("FEATURES"));

    module->run("FEATURES OFF");
    module->run("SECURITY AD OFF");
    module->setSecondaryKey(4, 0);
}

void test_delnode_and_ignore_refuse_this_node()
{
    char command[32];
    const NodeNum own = nodeDB->getNodeNum();
    for (const char *verb : {"DELNODE", "IGNORE", "FIGNORE"}) {
        snprintf(command, sizeof(command), "%s !%08x", verb, (unsigned)own);
        assertReplyHas("is this node", module->run(command));
    }
    TEST_ASSERT_NOT_NULL(nodeDB->getMeshNode(own));
}

void test_freqscan_measures_the_bandwidth_asked_for_or_refuses()
{
    const LoRaRadioType previous = radioType;
    const meshtastic_Config_LoRaConfig before = config.lora;
    radioType = SX1262_RADIO;
    config.lora.use_preset = true;
    config.lora.region = meshtastic_Config_LoRaConfig_RegionCode_EU_868; // 250 kHz wide

    assertReplyHas("Invalid Params", module->run("FREQSCAN 1500 125"));
    assertReplyHas("Cannot set 2.4GHz", module->run("FREQSCAN 2420 800"));
    assertReplyHas("wider than this node's region", module->run("FREQSCAN 869.5 500"));
    TEST_ASSERT_NULL(module->loraConfigDuringScan());

    assertReplyHas("FreqScan START", module->run("FREQSCAN 869.5 125"));
    TEST_ASSERT_FALSE(config.lora.use_preset);
    TEST_ASSERT_EQUAL_UINT32(125, config.lora.bandwidth);
    TEST_ASSERT_NOT_NULL(module->loraConfigDuringScan());
    TEST_ASSERT_TRUE(module->loraConfigDuringScan()->use_preset); // what a save during the scan stores

    module->endFreqScan();
    config.lora = before;
    radioType = previous;
}

// Five ten-digit entries and a short one left no room for the line's own newline.
void test_a_full_channel_list_keeps_its_line_break_in_the_fw_report()
{
    const uint32_t hashes[] = {0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 0xFFFFFFFF, 255, 0xFFFFFFFF};
    memcpy(module->nexus_ch_whitelist, hashes, sizeof(hashes));
    module->run("FW");
    assertReplyHas("\n== PRBLOCK ==", module->pagedText());
    memset(module->nexus_ch_whitelist, 0, sizeof(hashes));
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
    sendingRouter = new CountingRouter();
    phoneService = new MockMeshService();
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
    RUN_TEST(test_a_setting_changed_at_once_survives_the_lora_change_still_waiting);
    RUN_TEST(test_a_volt_rule_cannot_reboot_through_redirect_or_a_macro);
    RUN_TEST(test_a_volt_rule_cannot_reboot_through_a_macro_sequence);
    RUN_TEST(test_firewall_with_a_section_answers_like_the_section);
    RUN_TEST(test_a_volt_rule_sends_before_the_node_can_go_to_sleep);
    RUN_TEST(test_a_nexus_channel_keeps_every_port_under_core_portnums_only);
    RUN_TEST(test_convolutional_is_off_until_asked_and_warns_who_stops_hearing);
    RUN_TEST(test_addch_creates_nothing_from_a_bad_name_or_key);
    RUN_TEST(test_lora_refuses_what_the_chip_cannot_do);
    RUN_TEST(test_req_sig_is_refused_to_a_remote_operator_who_does_not_sign);
    RUN_TEST(test_name_keeps_the_node_number_and_whole_characters);
    RUN_TEST(test_a_hop_mask_with_its_limit_above_the_start_is_refused);
    RUN_TEST(test_an_alert_without_a_nexus_channel_stays_off_the_air);
    RUN_TEST(test_a_hib_rule_waits_for_its_command_to_be_sent);
    RUN_TEST(test_a_volt_rule_never_reboots_the_node);
    RUN_TEST(test_a_radio_command_keeps_the_lora_change_still_waiting);
    RUN_TEST(test_a_scan_started_during_a_pass_lasts_its_minute);
    RUN_TEST(test_drop_tr_lets_only_the_answer_to_our_own_trace_through);
    RUN_TEST(test_a_dm_command_needs_a_key_proven_by_pki);
    RUN_TEST(test_delnode_and_ignore_refuse_this_node);
    RUN_TEST(test_freqscan_measures_the_bandwidth_asked_for_or_refuses);
    RUN_TEST(test_a_full_channel_list_keeps_its_line_break_in_the_fw_report);
    exit(UNITY_END());
}

void loop() {}
