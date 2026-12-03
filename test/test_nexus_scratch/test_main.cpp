// Pure-function suite: it deliberately skips TestUtil.h, like test_utf8.
// Unit tests for ScratchArena, its Frame and FixedScratchArena in src/modules/NexusScratch.h - the one block that holds the
// temporary text buffers of a Nexus command instead of a static array per buffer.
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
// - room() tracks the remaining block space, including after a nested allocation fails.
#include "Arduino.h"
#include "modules/NexusScratch.h"
#include <cstdint>
#include <cstring>
#include <unity.h>

using Arena = meshtastic::nexus::FixedScratchArena<128>;
using Frame = meshtastic::nexus::ScratchArena::Frame;

template <typename T> static T &takeForTest(Frame &frame)
{
    auto *value = frame.tryTake<T>();
    TEST_ASSERT_NOT_NULL(value);
    return *value;
}

static void *noHeap(size_t)
{
    return nullptr;
}

static void test_failed_spill_preserves_live_buffers_and_releases_inner_block_space()
{
    Arena arena(noHeap);
    Frame outer(arena);
    auto &header = takeForTest<char[120]>(outer);
    header[0] = 'x';
    {
        Frame inner(arena);
        takeForTest<char[8]>(inner)[0] = 'y';
        TEST_ASSERT_NULL(inner.tryTake<char[24]>());
        TEST_ASSERT_EQUAL_size_t(0, arena.room());
        TEST_ASSERT_EQUAL_UINT32(0, arena.spills());
        TEST_ASSERT_EQUAL_INT('x', header[0]);
    }
    TEST_ASSERT_EQUAL_size_t(8, arena.room());
    auto &tail = takeForTest<char[8]>(outer);
    TEST_ASSERT_EQUAL_INT(0, tail[0]);
}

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
        auto &line = takeForTest<char[40]>(frame);
        memset(line, 'x', sizeof(line));
    }
    Frame frame(arena);
    auto &line = takeForTest<char[40]>(frame);
    TEST_ASSERT_EQUAL_size_t(40, sizeof(line));
    for (char c : line)
        TEST_ASSERT_EQUAL_INT(0, c);
}

static void test_buffers_alive_together_never_overlap()
{
    Arena arena;
    Frame outer(arena);
    auto &header = takeForTest<char[24]>(outer);
    auto &entry = takeForTest<char[16]>(outer);
    snprintf(header, sizeof(header), "header");
    {
        Frame inner(arena);
        auto &nested = takeForTest<char[32]>(inner);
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
        takeForTest<char[100]>(frame);
    }
    TEST_ASSERT_EQUAL_size_t(100, arena.peak());
    TEST_ASSERT_EQUAL_UINT32(0, arena.spills());
}

// The remaining room must shrink while a frame holds bytes and come
// back when the frame closes, or a nested command would be let in with no block left and spill.
static void test_room_is_what_the_block_can_still_hand_out()
{
    Arena arena;
    TEST_ASSERT_EQUAL_size_t(128, arena.room());
    {
        Frame frame(arena);
        takeForTest<char[100]>(frame);
        TEST_ASSERT_EQUAL_size_t(28, arena.room());
    }
    TEST_ASSERT_EQUAL_size_t(128, arena.room());
}

static void test_a_buffer_that_does_not_fit_comes_from_the_heap()
{
    Arena arena;
    Frame outer(arena);
    auto &first = takeForTest<char[100]>(outer);
    {
        Frame inner(arena);
        auto &big = takeForTest<char[300]>(inner);
        TEST_ASSERT_EQUAL_size_t(300, sizeof(big));
        TEST_ASSERT_FALSE(overlaps(first, sizeof(first), big, sizeof(big)));
        memset(big, 'b', sizeof(big)); // the whole buffer is writable (ASan flags it otherwise)
        TEST_ASSERT_EQUAL_UINT32(1, arena.spills());
    }
    Frame next(arena);
    auto &small = takeForTest<char[16]>(next);
    TEST_ASSERT_FALSE(overlaps(first, sizeof(first), small, sizeof(small)));
    TEST_ASSERT_EQUAL_UINT32(1, arena.spills());
}

static void test_every_buffer_is_aligned_for_its_type()
{
    Arena arena;
    Frame frame(arena);
    takeForTest<char[3]>(frame);
    auto &words = takeForTest<uint32_t[4]>(frame);
    TEST_ASSERT_EQUAL_UINT32(0, reinterpret_cast<uintptr_t>(words) % alignof(uint32_t));
    auto &wide = takeForTest<uint64_t[2]>(frame);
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
    RUN_TEST(test_failed_spill_preserves_live_buffers_and_releases_inner_block_space);
    exit(UNITY_END());
}

void loop() {}
