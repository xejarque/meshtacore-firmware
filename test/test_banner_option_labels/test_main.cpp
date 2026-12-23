// Tests for NotificationRenderer::optionText() and the optionLabelGenerator of a selection banner
// (src/graphics/draw/NotificationRenderer.cpp, BannerOverlayOptions in src/graphics/Screen.h).
//
// A banner normally reads its option labels from the caller's optionsArrayPtr table. A long generated list, such as the
// LoRa frequency slot picker with up to 202 options, instead hands over a generator that writes each label when it is
// drawn, so it keeps no table in RAM (the slot picker's table was 4 KB of static RAM on every screen build). Both paths
// must give the label the user selects by index, and resetBanner() must forget the generator.
//
// Regressions guarded:
// - A banner with a table shows the table's own strings, untouched by the generator path.
// - A banner with a generator shows the generator's text for each index, written into the caller's buffer.
// - After resetBanner(), a later table-based banner never draws a stale generator's labels.
#include "MeshTypes.h" // Include BEFORE TestUtil.h (provides NodeNum, etc.)
#include "TestUtil.h"  // initializeTestEnvironment()
#include <unity.h>

#if HAS_SCREEN // Same guard as the module under test

#include "NodeDB.h"
#include "graphics/draw/NotificationRenderer.h"
#include <cstdio>
#include <cstring>

using graphics::NotificationRenderer;

static const char *TABLE[] = {"Back", "Metric", "Imperial"};

static void writeSlotLabel(int index, char *out, size_t outLen)
{
    snprintf(out, outLen, "Slot %d", index);
}

void setUp(void)
{
    NotificationRenderer::resetBanner();
}

void tearDown(void) {}

static void test_optionText_readsTheTable_whenNoGenerator()
{
    NotificationRenderer::optionsArrayPtr = TABLE;
    char buf[NotificationRenderer::OPTION_LABEL_LEN] = "untouched";

    TEST_ASSERT_EQUAL_PTR(TABLE[2], NotificationRenderer::optionText(2, buf, sizeof(buf)));
    TEST_ASSERT_EQUAL_STRING("untouched", buf);
}

static void test_optionText_writesTheGeneratedLabel_intoTheBuffer()
{
    NotificationRenderer::optionLabelGenerator = writeSlotLabel;
    char buf[NotificationRenderer::OPTION_LABEL_LEN];

    const char *text = NotificationRenderer::optionText(137, buf, sizeof(buf));

    TEST_ASSERT_EQUAL_PTR(buf, text);
    TEST_ASSERT_EQUAL_STRING("Slot 137", text);
}

static void test_resetBanner_forgetsTheGenerator()
{
    NotificationRenderer::optionLabelGenerator = writeSlotLabel;
    NotificationRenderer::resetBanner();
    NotificationRenderer::optionsArrayPtr = TABLE;
    char buf[NotificationRenderer::OPTION_LABEL_LEN];

    TEST_ASSERT_NULL(NotificationRenderer::optionLabelGenerator);
    TEST_ASSERT_EQUAL_STRING("Metric", NotificationRenderer::optionText(1, buf, sizeof(buf)));
}

void setup()
{
    initializeTestEnvironment();
    nodeDB = new NodeDB(); // resetBanner() resumes the node DB's sorting
    UNITY_BEGIN();
    RUN_TEST(test_optionText_readsTheTable_whenNoGenerator);
    RUN_TEST(test_optionText_writesTheGeneratedLabel_intoTheBuffer);
    RUN_TEST(test_resetBanner_forgetsTheGenerator);
    exit(UNITY_END());
}

void loop() {}

#else // !HAS_SCREEN

void setUp(void) {}
void tearDown(void) {}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    exit(UNITY_END());
}

void loop() {}

#endif
