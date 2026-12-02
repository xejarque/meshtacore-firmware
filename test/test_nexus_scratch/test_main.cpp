// Pure-function suite: it deliberately skips TestUtil.h, like test_utf8.
// Unit tests for ScratchArena, its Frame and FixedScratchArena in src/modules/NexusScratch.h - the one block that holds the temporary text
// buffers of a Nexus command instead of a static array per buffer.
//
// Why it matters: about 70 static buffers (7 KB of RAM on nRF52) were alive all the time although a command uses only a few
// of them at once. They now share one block, so the arena must behave like the statics did for the code that writes into
// them: every buffer starts zeroed, two buffers alive at the same time never overlap, and a nested command (macro, redirect)
// cannot overwrite the buffers of the command that started it.
//
// Regressions guarded:
// - A buffer is zeroed when taken, even when the previous command left text in the same bytes.
// - sizeof() on a taken buffer gives the array's size, so snprintf(buf, sizeof(buf), ...) keeps its bound.
// - Buffers of one frame and of a nested frame never overlap, and the outer buffers keep their text after the inner frame.
// - Closing a frame gives its bytes back, so a sequence of commands does not use up the block.
// - A buffer that does not fit comes from the heap, keeps its full size and leaves the block untouched.
// - Every buffer is aligned for its type.
// - room() tracks what the block can still hand out, which is what gates a new command.
#include "Arduino.h"
#include "modules/NexusScratch.h"
#include <cstdint>
#include <cstring>
#include <unity.h>

using Arena = meshtastic::nexus::FixedScratchArena<128>;
using Frame = meshtastic::nexus::ScratchArena::Frame;

static bool overlaps(const void *a, size_t aSize, const void *b, size_t bSize)
{
    const auto *x = static_cast<const uint8_t *>(a);
    const auto *y = static_cast<const uint8_t *>(b);
    return x < y + bSize && y < x + aSize;
}

static void test_a_taken_buffer_is_zeroed_and_keeps_its_size()
{
    Arena arena;
    {
        Frame frame(arena);
        auto &line = frame.take<char[40]>();
        memset(line, 'x', sizeof(line));
    }
    Frame frame(arena);
    auto &line = frame.take<char[40]>();
    TEST_ASSERT_EQUAL_size_t(40, sizeof(line));
    for (char c : line)
        TEST_ASSERT_EQUAL_INT(0, c);
}

static void test_buffers_alive_together_never_overlap()
{
    Arena arena;
    Frame outer(arena);
    auto &header = outer.take<char[24]>();
    auto &entry = outer.take<char[16]>();
    snprintf(header, sizeof(header), "header");
    {
        Frame inner(arena);
        auto &nested = inner.take<char[32]>();
        TEST_ASSERT_FALSE(overlaps(header, sizeof(header), entry, sizeof(entry)));
        TEST_ASSERT_FALSE(overlaps(header, sizeof(header), nested, sizeof(nested)));
        TEST_ASSERT_FALSE(overlaps(entry, sizeof(entry), nested, sizeof(nested)));
        memset(nested, 'n', sizeof(nested));
    }
    TEST_ASSERT_EQUAL_STRING("header", header);
}

static void test_closing_a_frame_gives_its_bytes_back()
{
    Arena arena;
    for (int command = 0; command < 50; command++) {
        Frame frame(arena);
        frame.take<char[100]>();
    }
    TEST_ASSERT_EQUAL_size_t(100, arena.peak());
    TEST_ASSERT_EQUAL_UINT32(0, arena.spills());
}

// NexusModule::scratchCanServeCommand() refuses a command from room(): it must shrink while a frame holds bytes and come
// back when the frame closes, or a nested command would be let in with no block left and spill.
static void test_room_is_what_the_block_can_still_hand_out()
{
    Arena arena;
    TEST_ASSERT_EQUAL_size_t(128, arena.room());
    {
        Frame frame(arena);
        frame.take<char[100]>();
        TEST_ASSERT_EQUAL_size_t(28, arena.room());
    }
    TEST_ASSERT_EQUAL_size_t(128, arena.room());
}

static void test_a_buffer_that_does_not_fit_comes_from_the_heap()
{
    Arena arena;
    Frame outer(arena);
    auto &first = outer.take<char[100]>();
    {
        Frame inner(arena);
        auto &big = inner.take<char[300]>();
        TEST_ASSERT_EQUAL_size_t(300, sizeof(big));
        TEST_ASSERT_FALSE(overlaps(first, sizeof(first), big, sizeof(big)));
        memset(big, 'b', sizeof(big)); // the whole buffer is writable (ASan flags it otherwise)
        TEST_ASSERT_EQUAL_UINT32(1, arena.spills());
    }
    Frame next(arena);
    auto &small = next.take<char[16]>();
    TEST_ASSERT_FALSE(overlaps(first, sizeof(first), small, sizeof(small)));
    TEST_ASSERT_EQUAL_UINT32(1, arena.spills());
}

static void test_every_buffer_is_aligned_for_its_type()
{
    Arena arena;
    Frame frame(arena);
    frame.take<char[3]>();
    auto &words = frame.take<uint32_t[4]>();
    TEST_ASSERT_EQUAL_UINT32(0, reinterpret_cast<uintptr_t>(words) % alignof(uint32_t));
    auto &wide = frame.take<uint64_t[2]>();
    TEST_ASSERT_EQUAL_UINT32(0, reinterpret_cast<uintptr_t>(wide) % alignof(uint64_t));
}

void setUp(void) {}
void tearDown(void) {}

void setup()
{
    UNITY_BEGIN();
    RUN_TEST(test_a_taken_buffer_is_zeroed_and_keeps_its_size);
    RUN_TEST(test_buffers_alive_together_never_overlap);
    RUN_TEST(test_closing_a_frame_gives_its_bytes_back);
    RUN_TEST(test_room_is_what_the_block_can_still_hand_out);
    RUN_TEST(test_a_buffer_that_does_not_fit_comes_from_the_heap);
    RUN_TEST(test_every_buffer_is_aligned_for_its_type);
    exit(UNITY_END());
}

void loop() {}
