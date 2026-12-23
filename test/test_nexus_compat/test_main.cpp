// Unit tests for the Jentastic roots and command names (src/modules/NexusCompat.h, cmdRoots() and applyCommandScope() in
// src/modules/NexusCommandParse.h) that let the Nexus Android app drive this firmware.
//
// What is under test:
//   - /nexus, /jt, /jent and /jentastic are roots like /mtc, with -local for the connected radio.
//   - Under those roots, the Jentastic names this firmware spells differently (SETCHNAME, SETHEX, SETROLE, SETTINGS...)
//     run as their counterpart here, with the arguments unchanged. Under /mtc they stay unknown.
//   - Every command of the app's catalog is one the dispatcher knows, except the Jentastic features this firmware does
//     not have (listed in NOT_IN_THIS_FIRMWARE).
//
// Why it matters: the app (derpyspike/nexus-android) only speaks Jentastic: a root or a name it sends that this firmware
// does not take leaves its button answering "Unknown command".
//
// Regressions guarded: a Jentastic root dropped from cmdRoots() again; a name mapped to a command that does not exist; a
// longer name swallowed by a shorter one (SETHEXOUT read as SETHEX); the app catalog growing a command this firmware lacks
// (the catalog below is copied from the app, so update it with the app and see what is missing).
#include "NodeDB.h"
#include "TestUtil.h"
#include "modules/NexusCommandParse.h"
#include "support/MockMeshService.h"
#include "support/NexusModuleTestShim.h"
#include <string.h>
#include <unity.h>

namespace
{

// NexusCommandCatalog.kt of derpyspike/nexus-android, branch nexus, commit 8f939a84a0 (2026-12-05): every name and alias,
// with a harmless argument where the command takes one (without it, a command that needs one is not matched at all).
const char *const APP_CATALOG[] = {
    "HELP",
    "INFO",
    "STATS",
    "SETTINGS",
    "RSSI",
    "RT",
    "SYS",
    "HW",
    "TELEMETRY",
    "POS",
    "COMPILATION",
    "VERSION",
    "V",
    "VAULT",
    "VS",
    "HEAP",
    "RAM",
    "MEM",
    "NODES",
    "FNODE",
    "GROUP x",
    "TIME",
    "UTIL",
    "PHONE",
    "PMGT",
    "SMI",
    "GPIO",
    "WIFIOTA",
    "MCUINFO",
    "SENSORS",
    "LORA-STATUS",
    "LRS",
    "JC",
    "FEATURES",
    "FIREWALL",
    "FW",
    "FIREWALLSTATS",
    "FWS",
    "DROPS",
    "DROP NI",
    "UNDROP NI",
    "OUTDROP NI",
    "UNOUTDROP NI",
    "HEXDROPS",
    "HEXOUTDROPS",
    "SETHEX",
    "SETHEXOUT",
    "INVALIDS",
    "INV",
    "INVALID",
    "UNINVALID NULL",
    "UNINV NULL",
    "PRALLOW",
    "PRBLOCK",
    "SS",
    "RL",
    "RATELIMIT",
    "FSIG",
    "RSSILOG",
    "NETSCAN",
    "CLIENTSCAN",
    "FREQSCAN 869.5 125",
    "NOISE",
    "PPING",
    "CHASH",
    "DBINFO",
    "MODULES",
    "INFRA",
    "RELAYS",
    "RY",
    "SRELAY *AB",
    "SEARCHKEY AAAA",
    "HOPSTATS",
    "HS",
    "HOPMATRIX",
    "HM",
    "TRANSSTATS",
    "PACKETSTATS",
    "PS",
    "SORTEDPACKETSTATS",
    "CHANNELSTATS",
    "CHS",
    "SORTEDCHANNELSTATS",
    "SCHS",
    "LORACHIPSTATS",
    "LCS",
    "TEXTC 0 hi",
    "DM !12345678 hi",
    "REDIRECT CH 0 INFO",
    "R CH 0 INFO",
    "SENDPOS",
    "SENDNODE",
    "SAVE",
    "LOAD",
    "MACRO",
    "MC",
    "MR",
    "CRON",
    "ALIAS",
    "SKEY 1",
    "DM-FORWARD",
    "BD",
    "SETCHNAME",
    "SETCHPSK",
    "ADDCH test",
    "DELCH 7",
    "SETROLE",
    "SPLIT",
    "APC",
    "SETPOWER",
    "OKTOMQTT",
    "BELL",
    "PLAY",
    "FULLCONFIGDUMP",
    "FCD",
    "FAV !12345678",
    "UNFAV !12345678",
    "IGNORE !12345678",
    "UNIGNORE !12345678",
    "NIGN",
    "LS",
    "RM /none",
    "CAT /none",
    "FS",
    "REBROADCAST",
    "BASETEXTS",
};

// Jentastic features this firmware does not have: JenCore (JC), multi-SF split and adaptive power control (SPLIT, APC).
const char *const NOT_IN_THIS_FIRMWARE[] = {"JC", "SPLIT", "APC"};

bool notInThisFirmware(const char *line)
{
    for (const char *missing : NOT_IN_THIS_FIRMWARE)
        if (isCommandWord(line, missing))
            return true;
    return false;
}

// One module for the whole suite: a NexusModule keeps a few bytes for good, and LeakSanitizer reports a destroyed one.
meshtastic::NexusModuleTestShim *module;

bool isUnknown(const char *reply)
{
    return strstr(reply, "Unknown command") != nullptr;
}

/// What the dispatcher answers to `body` sent under /nexus
const char *runUnderNexus(const char *body)
{
    static char buf[160];
    const char *cmd = applyCommandScope(SCOPE_NEXUS, body, buf, sizeof(buf));
    TEST_ASSERT_NOT_NULL_MESSAGE(cmd, body);
    return module->run(cmd);
}

void test_the_jentastic_roots_are_command_roots()
{
    size_t count = 0;
    const CmdRoot *roots = cmdRoots(&count);
    const char *expected[] = {"/nexus", "/jt", "/jent", "/jentastic"};
    for (const char *root : expected) {
        bool found = false;
        for (size_t i = 0; i < count; i++)
            found |= strcmp(roots[i].root, root) == 0 && roots[i].scope == SCOPE_NEXUS;
        TEST_ASSERT_TRUE_MESSAGE(found, root);
    }
}

void test_nexus_local_is_the_local_root_for_the_connected_radio()
{
    const char *tail = nullptr;
    CmdScope scope = SCOPE_MT;
    TEST_ASSERT_TRUE(matchLocalShortcut("/nexus-local INFO", &tail, &scope));
    TEST_ASSERT_EQUAL_STRING("INFO", tail);
    TEST_ASSERT_EQUAL_INT(SCOPE_NEXUS, scope);
    TEST_ASSERT_TRUE(matchLocalShortcut("/JT-LOCAL INFO", &tail, &scope));
    TEST_ASSERT_FALSE(matchLocalShortcut("/nexus-localx INFO", &tail, &scope));
    TEST_ASSERT_FALSE(matchLocalShortcut("/nexus INFO", &tail, &scope)); // a broadcast root, not a local one
}

void test_a_jentastic_name_runs_as_ours_with_its_arguments()
{
    char buf[64];
    TEST_ASSERT_EQUAL_STRING("CHNAME 2 Nexus", applyCommandScope(SCOPE_NEXUS, "SETCHNAME 2 Nexus", buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("HEXOUT 1F", applyCommandScope(SCOPE_NEXUS, "sethexout 1F", buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("HEX 1F", applyCommandScope(SCOPE_NEXUS, "SETHEX 1F", buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("ST", applyCommandScope(SCOPE_NEXUS, "SETTINGS", buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("TXPOWER 20", applyCommandScope(SCOPE_NEXUS, "SETPOWER 20", buf, sizeof(buf)));
}

void test_other_words_pass_unchanged()
{
    char buf[64];
    const char *body = "SETTINGSX";
    TEST_ASSERT_EQUAL_PTR(body, applyCommandScope(SCOPE_NEXUS, body, buf, sizeof(buf)));
    body = "INFO";
    TEST_ASSERT_EQUAL_PTR(body, applyCommandScope(SCOPE_NEXUS, body, buf, sizeof(buf)));
    body = "SETCHNAME 2 Nexus";
    TEST_ASSERT_EQUAL_PTR(body, applyCommandScope(SCOPE_BOTH, body, buf, sizeof(buf))); // /mtc keeps our names only
}

void test_a_translation_that_does_not_fit_is_refused()
{
    char buf[12];
    TEST_ASSERT_NULL(applyCommandScope(SCOPE_NEXUS, "SETCHNAME 2 a-long-name", buf, sizeof(buf)));
}

void test_every_mapped_name_is_a_command_here()
{
    size_t count = 0;
    const JentasticName *names = jentasticNames(&count);
    for (size_t i = 0; i < count; i++)
        TEST_ASSERT_FALSE_MESSAGE(isUnknown(module->run(names[i].ours)), names[i].ours);
}

void test_the_app_catalog_runs_here()
{
    static char wrong[512]; // every name the dispatcher gets wrong, so one run shows them all
    wrong[0] = '\0';
    for (const char *name : APP_CATALOG) {
        const bool unknown = isUnknown(runUnderNexus(name));
        // A name in NOT_IN_THIS_FIRMWARE that now runs was implemented: drop it from the list.
        if (unknown != notInThisFirmware(name)) {
            strncat(wrong, name, sizeof(wrong) - strlen(wrong) - 1);
            strncat(wrong, " ", sizeof(wrong) - strlen(wrong) - 1);
        }
    }
    TEST_ASSERT_EQUAL_STRING("", wrong);
}

} // namespace

static void test_a_jentastic_name_runs_inside_redirect(void)
{
    TEST_ASSERT_FALSE(isUnknown(module->run("REDIRECT CH 0 SETTINGS")));
}

void setup()
{
    initializeTestEnvironment();
    nodeDB = new NodeDB();           // the dispatcher reads this node's own entry (POS, NODES...)
    service = new MockMeshService(); // RAM reads the phone queue
    module = new meshtastic::NexusModuleTestShim();
    UNITY_BEGIN();
    RUN_TEST(test_the_jentastic_roots_are_command_roots);
    RUN_TEST(test_nexus_local_is_the_local_root_for_the_connected_radio);
    RUN_TEST(test_a_jentastic_name_runs_as_ours_with_its_arguments);
    RUN_TEST(test_other_words_pass_unchanged);
    RUN_TEST(test_a_translation_that_does_not_fit_is_refused);
    RUN_TEST(test_every_mapped_name_is_a_command_here);
    RUN_TEST(test_the_app_catalog_runs_here);
    RUN_TEST(test_a_jentastic_name_runs_inside_redirect);
    exit(UNITY_END());
}

void loop() {}
