// Pure-function suite: it deliberately skips TestUtil.h, like test_utf8.
// Unit tests for writeFirmwareName(), expandFirmwareName() and expandedFirmwareNameLength() in src/FirmwareName.h, and for
// PagingWindow::append() (src/modules/NexusRuntime.h) fed through writeFirmwareName() the way NexusModule::appendPaging() does.
//
// Why it matters: Nexus reply literals spell the firmware's name as the one byte MTC_NAME, which saved about 6 KB of flash
// on nRF52, and the name is spelled out only where a reply leaves the node. Whatever the client reads must be the text it
// read before the change: the same words, the same cut at the reply limit and the same page boundaries.
//
// Regressions guarded:
// - Every marker becomes the whole name, at the start, in the middle, at the end and several times in one text.
// - Text without a marker passes through untouched, so replies built with the real name are sent as they are.
// - A reply cut at the limit keeps the text before the cut and never ends in half a UTF-8 character.
// - A size check sees the length the client will receive, not the shorter marked length.
// - Pages are cut on the spelled-out text: a paged report expanded on append matches the report appended already spelled out.
// - Text from other nodes is never spelled out as the name: the marker is a byte UTF-8 never uses, and raw payloads are
//   stripped of it (stripFirmwareNameMark()).
#include "Arduino.h"
#include "FirmwareName.h"
#include "modules/NexusRuntime.h"
#include <cstring>
#include <string>
#include <unity.h>

using meshtastic::nexus::PagingWindow;

static std::string expand(const char *text, size_t capacity = 256)
{
    char out[256];
    const size_t used = expandFirmwareName(out, capacity, text, strlen(text));
    return std::string(out, used);
}

static void test_marker_becomes_the_name_wherever_it_is()
{
    TEST_ASSERT_EQUAL_STRING("MESHTACORE: ok", expand(MTC_NAME ": ok").c_str());
    TEST_ASSERT_EQUAL_STRING("✅ MESHTACORE CHECKSIG", expand("✅ " MTC_NAME " CHECKSIG").c_str());
    TEST_ASSERT_EQUAL_STRING("by MESHTACORE", expand("by " MTC_NAME).c_str());
    TEST_ASSERT_EQUAL_STRING("MESHTACORE MESHTACORE", expand(MTC_NAME " " MTC_NAME).c_str());
}

static void test_text_without_marker_passes_through()
{
    TEST_ASSERT_EQUAL_STRING("MESHTACORE NETSCAN (2):", expand("MESHTACORE NETSCAN (2):").c_str());
    TEST_ASSERT_EQUAL_STRING("P2: ñandú", expand("P2: ñandú").c_str());
    TEST_ASSERT_EQUAL_size_t(0, expand("").size());
}

static void test_cut_keeps_the_text_before_the_limit()
{
    TEST_ASSERT_EQUAL_STRING("MESHTA", expand(MTC_NAME ": ok", 6).c_str());
    TEST_ASSERT_EQUAL_STRING("MESHTACORE: o", expand(MTC_NAME ": ok", 13).c_str());
}

static void test_cut_never_leaves_half_a_utf8_character()
{
    // "ñ" is 2 bytes and "🛰" 4: a limit inside either drops the whole character.
    TEST_ASSERT_EQUAL_STRING("MESHTACORE ", expand(MTC_NAME " ñ", 12).c_str());
    TEST_ASSERT_EQUAL_STRING("MESHTACORE ñ", expand(MTC_NAME " ñ", 13).c_str());
    TEST_ASSERT_EQUAL_STRING("MESHTACORE ", expand(MTC_NAME " 🛰x", 14).c_str());
    TEST_ASSERT_EQUAL_STRING("MESHTACORE 🛰", expand(MTC_NAME " 🛰x", 15).c_str());
}

static void test_expanded_length_is_what_the_client_receives()
{
    const char *marked = MTC_NAME " VOLT [1]: OFF " MTC_NAME;
    TEST_ASSERT_EQUAL_size_t(strlen("MESHTACORE VOLT [1]: OFF MESHTACORE"), expandedFirmwareNameLength(marked, strlen(marked)));
    TEST_ASSERT_EQUAL_size_t(5, expandedFirmwareNameLength("plain", 5));
}

// A node name is validated UTF-8 (PB_VALIDATE_UTF8, sanitizeUtf8() for MeshCore names), so a marker byte that UTF-8 never
// uses cannot arrive in one. With 0x01 a peer named "\x01: rebooting" was shown as "MESHTACORE: rebooting".
static void test_marker_never_occurs_in_utf8()
{
    TEST_ASSERT_TRUE((uint8_t)FIRMWARE_NAME_MARK >= 0xF8);
}

// Raw payload text (commands, forwarded DMs) is not validated, so it is stripped of the marker on the way in.
static void test_stripped_text_is_never_spelled_out_as_the_name()
{
    char text[] = "a" MTC_NAME ": rebooting" MTC_NAME;
    stripFirmwareNameMark(text, strlen(text));

    TEST_ASSERT_EQUAL_STRING("a?: rebooting?", text);
    TEST_ASSERT_EQUAL_STRING("a?: rebooting?", expand(text).c_str());
}

// Renders one window of a report the way appendPaging() does, and returns what the window holds.
static std::string pageOf(const char *const *lines, size_t lineCount, size_t skip, size_t capacity, bool expandOnAppend)
{
    char buffer[256];
    PagingWindow window;
    window.reset(skip);
    for (size_t i = 0; i < lineCount; i++) {
        if (expandOnAppend)
            writeFirmwareName(lines[i], strlen(lines[i]),
                              [&](const char *segment, size_t length) { window.append(buffer, capacity, segment, length); });
        else
            window.append(buffer, capacity, lines[i]);
    }
    window.finish(buffer);
    return std::string(buffer, window.size());
}

static void test_pages_are_cut_on_the_spelled_out_text()
{
    const char *marked[] = {MTC_NAME " SENSORS:\n", "I2C: 2\n", MTC_NAME " BME280 ok\n", "ñandú 21.5C\n"};
    const char *spelled[] = {"MESHTACORE SENSORS:\n", "I2C: 2\n", "MESHTACORE BME280 ok\n", "ñandú 21.5C\n"};
    for (size_t skip = 0; skip < 60; skip += 7)
        for (size_t capacity = 5; capacity < 40; capacity += 3)
            TEST_ASSERT_EQUAL_STRING(pageOf(spelled, 4, skip, capacity, false).c_str(),
                                     pageOf(marked, 4, skip, capacity, true).c_str());
}

void setUp(void) {}
void tearDown(void) {}

void setup()
{
    UNITY_BEGIN();
    RUN_TEST(test_marker_becomes_the_name_wherever_it_is);
    RUN_TEST(test_text_without_marker_passes_through);
    RUN_TEST(test_cut_keeps_the_text_before_the_limit);
    RUN_TEST(test_cut_never_leaves_half_a_utf8_character);
    RUN_TEST(test_expanded_length_is_what_the_client_receives);
    RUN_TEST(test_pages_are_cut_on_the_spelled_out_text);
    RUN_TEST(test_marker_never_occurs_in_utf8);
    RUN_TEST(test_stripped_text_is_never_spelled_out_as_the_name);
    exit(UNITY_END());
}

void loop() {}
