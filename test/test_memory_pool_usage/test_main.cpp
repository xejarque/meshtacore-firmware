// Unit tests for Allocator::usage() and capacity() in src/mesh/MemoryPool.h, through MemoryPool and MemoryDynamic.
//
// Why the behaviour is required: /mtcl RAM prints these counters for the packet pool, and they are the measurement the
// pool (MAX_TX_QUEUE) is to be sized from on a node. live must follow every alloc and release, peak must keep the most
// ever handed out at once, refused must count every allocation a full pool turned away, and capacity() must give the
// static pool's slot count and 0 for a heap-backed one.
//
// Regressions guarded: a counter that misses one of the alloc/release paths (allocZeroed, allocCopy, release), a peak
// that drops when objects are released, and a full pool whose refusals go uncounted.

#include "MemoryPool.h"
#include "TestUtil.h"
#include <cstdlib>
#include <unity.h>

namespace
{
struct Item {
    int value;
};
} // namespace

static void test_staticPool_tracksLivePeakAndRefusals(void)
{
    MemoryPool<Item, 2> pool;
    TEST_ASSERT_EQUAL_UINT32(2, pool.capacity());

    Item *a = pool.allocZeroed();
    Item *b = pool.allocCopy(Item{7});
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);
    TEST_ASSERT_NULL(pool.allocZeroed()); // full
    pool.release(a);

    const auto usage = pool.usage();
    TEST_ASSERT_EQUAL_UINT32(1, usage.live);
    TEST_ASSERT_EQUAL_UINT32(2, usage.peak);
    TEST_ASSERT_EQUAL_UINT32(1, usage.refused);
    pool.release(b);
}

static void test_dynamicPool_hasNoFixedCapacity(void)
{
    MemoryDynamic<Item> pool;
    Item *a = pool.allocZeroed();
    TEST_ASSERT_NOT_NULL(a);

    TEST_ASSERT_EQUAL_UINT32(0, pool.capacity());
    TEST_ASSERT_EQUAL_UINT32(1, pool.usage().live);
    pool.release(a);
    TEST_ASSERT_EQUAL_UINT32(0, pool.usage().live);
    TEST_ASSERT_EQUAL_UINT32(1, pool.usage().peak);
}

void setUp(void) {}
void tearDown(void) {}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_staticPool_tracksLivePeakAndRefusals);
    RUN_TEST(test_dynamicPool_hasNoFixedCapacity);
    exit(UNITY_END());
}

void loop() {}
