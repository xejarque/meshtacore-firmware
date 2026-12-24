// Unit tests for PhonePacketQueue in src/mesh/PhonePacketQueue.{h,cpp}: the to-phone queue that keeps
// packets protobuf-encoded in a fixed byte budget instead of one packet-pool slot each.
//
// Why the behaviour is required:
//  - A packet must reach the phone exactly as it was queued. The queue stores an encoded copy, so
//    every field the phone sees (payload, signal, hops, the Nexus-only rx_frequency_error) has to
//    survive the encode/decode round trip, and FIFO order must hold.
//  - The budget is the whole point: short packets must pack tighter than one slot per packet, or
//    the change buys neither RAM nor queue depth.
//  - A full queue follows MeshService's overflow policy: EvictOldest drops as many of the oldest
//    frames as the arrival needs, DropNew keeps what is queued. A packet larger than the whole
//    budget is refused without disturbing the queue.
//  - rx_time lives in the frame header so MeshService::reconcilePendingRxTimes() can re-date a
//    waiting packet without decoding it; the header must win over the copy encoded in the body.
//
//  - Where packets live on the heap, the queue takes RAM only while it holds packets (Storage::OnDemand).
//  - A short heap must cost as few packets as possible: a queue that could not reserve its budget keeps
//    asking, growth settles for the exact size when the doubled one is refused, and an evicting push
//    makes room inside the RAM already held.
//
// Regressions guarded: a lossy round trip (a field missing from the copy the phone downloads), a
// queue that evicts on DropNew or evicts too few frames on EvictOldest and overruns its buffer,
// a re-dated rx_time that the phone never sees, and one failed allocation that stops deliveries
// (ACKs included) until reboot or loses a text that eviction had room for.

#include "TestUtil.h"
#include "mesh/PhonePacketQueue.h"
#include "mesh/mesh-pb-constants.h"
#include "platform/nrf52/BleWriteQueue.h"
#include <cstdlib>
#include <cstring>
#include <pb_encode.h>
#include <unity.h>

namespace
{

constexpr auto RESERVED = PhonePacketQueue::Storage::Reserved;
constexpr auto ON_DEMAND = PhonePacketQueue::Storage::OnDemand;

// A heap that refuses any block larger than this.
size_t largestBlock = SIZE_MAX;

void *shortHeapRealloc(void *block, size_t bytes)
{
    return bytes <= largestBlock ? realloc(block, bytes) : nullptr;
}

meshtastic_MeshPacket textPacket(uint32_t id, size_t payloadLen)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = 0x11223344;
    p.to = 0x55667788;
    p.id = id;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
    p.decoded.payload.size = payloadLen;
    memset(p.decoded.payload.bytes, 'a' + (id % 26), payloadLen);
    return p;
}

size_t frameSizeOf(const meshtastic_MeshPacket &p)
{
    size_t bodyLen = 0;
    TEST_ASSERT_TRUE(pb_get_encoded_size(&bodyLen, &meshtastic_MeshPacket_msg, &p));
    return PhonePacketQueue::frameSize(bodyLen);
}

uint32_t popId(PhonePacketQueue &queue)
{
    meshtastic_MeshPacket out;
    TEST_ASSERT_TRUE(queue.pop(out));
    return out.id;
}

} // namespace

static void test_roundTrip_keepsEveryFieldThePhoneSees(void)
{
    PhonePacketQueue queue(1024, RESERVED);
    meshtastic_MeshPacket in = textPacket(42, 17);
    in.channel = 3;
    in.has_rx_time = true;
    in.rx_time = 1700000000;
    in.rx_snr = -7.25f;
    in.has_rx_rssi = true;
    in.rx_rssi = -113;
    in.hop_limit = 2;
    in.hop_start = 3;
    in.want_ack = true;
    in.relay_node = 0xAB;
    in.rx_frequency_error = 123.5f;
    in.rx_coding_rate = 5;
    in.decoded.request_id = 99;
    in.decoded.has_bitfield = true;
    in.decoded.bitfield = 1;

    TEST_ASSERT_TRUE(queue.push(in, PhonePacketQueue::Overflow::DropNew));
    meshtastic_MeshPacket out;
    TEST_ASSERT_TRUE(queue.pop(out));

    // Compared by encoding, as the phone receives it: a raw memcmp would also compare struct padding.
    uint8_t inBytes[meshtastic_MeshPacket_size];
    uint8_t outBytes[meshtastic_MeshPacket_size];
    const size_t inLen = pb_encode_to_bytes(inBytes, sizeof(inBytes), &meshtastic_MeshPacket_msg, &in);
    const size_t outLen = pb_encode_to_bytes(outBytes, sizeof(outBytes), &meshtastic_MeshPacket_msg, &out);
    TEST_ASSERT_GREATER_THAN_UINT32(0, inLen);
    TEST_ASSERT_EQUAL_UINT32(inLen, outLen);
    TEST_ASSERT_EQUAL_MEMORY(inBytes, outBytes, inLen);
    TEST_ASSERT_EQUAL_FLOAT(in.rx_frequency_error, out.rx_frequency_error);
    TEST_ASSERT_TRUE(queue.isEmpty());
    TEST_ASSERT_EQUAL_UINT32(0, queue.bytesUsed());
}

static void test_pop_returnsPacketsInArrivalOrder(void)
{
    PhonePacketQueue queue(1024, RESERVED);
    for (uint32_t id = 1; id <= 5; id++)
        TEST_ASSERT_TRUE(queue.push(textPacket(id, 10), PhonePacketQueue::Overflow::DropNew));

    for (uint32_t id = 1; id <= 5; id++)
        TEST_ASSERT_EQUAL_UINT32(id, popId(queue));
    meshtastic_MeshPacket out;
    TEST_ASSERT_FALSE(queue.pop(out));
}

// The reason for the change: the budget of one old pool slot must hold several short texts.
static void test_shortPackets_packSeveralPerPoolSlot(void)
{
    PhonePacketQueue queue(sizeof(meshtastic_MeshPacket), RESERVED);
    while (queue.push(textPacket(queue.count() + 1, 40), PhonePacketQueue::Overflow::DropNew)) {
    }

    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(4, queue.count());
}

static void test_dropNew_keepsQueuedPacketsWhenFull(void)
{
    const meshtastic_MeshPacket sample = textPacket(1, 100);
    PhonePacketQueue queue(3 * frameSizeOf(sample), RESERVED);
    for (uint32_t id = 1; id <= 3; id++)
        TEST_ASSERT_TRUE(queue.push(textPacket(id, 100), PhonePacketQueue::Overflow::DropNew));

    TEST_ASSERT_FALSE(queue.push(textPacket(4, 100), PhonePacketQueue::Overflow::DropNew));

    TEST_ASSERT_EQUAL_UINT32(3, queue.count());
    TEST_ASSERT_EQUAL_UINT32(1, popId(queue));
}

// A large arrival needs room freed by more than one short frame: eviction must keep going until it fits.
static void test_evictOldest_dropsAsManyFramesAsTheArrivalNeeds(void)
{
    const meshtastic_MeshPacket small = textPacket(1, 10);
    const meshtastic_MeshPacket big = textPacket(9, 200);
    PhonePacketQueue queue(frameSizeOf(big) + frameSizeOf(small), RESERVED);
    uint32_t id = 1;
    while (queue.push(textPacket(id, 10), PhonePacketQueue::Overflow::DropNew))
        id++;
    const size_t smallFrames = queue.count();
    TEST_ASSERT_GREATER_THAN_UINT32(2, smallFrames);

    TEST_ASSERT_TRUE(queue.push(big, PhonePacketQueue::Overflow::EvictOldest));

    TEST_ASSERT_LESS_OR_EQUAL_UINT32(queue.budget(), queue.bytesUsed());
    TEST_ASSERT_EQUAL_UINT32(2, queue.count());
    TEST_ASSERT_EQUAL_UINT32(smallFrames, popId(queue)); // the newest short frame survives
    TEST_ASSERT_EQUAL_UINT32(9, popId(queue));
}

static void test_packetLargerThanBudget_isRefusedWithoutEvicting(void)
{
    const meshtastic_MeshPacket big = textPacket(9, 200);
    PhonePacketQueue queue(frameSizeOf(big) - 1, RESERVED);
    TEST_ASSERT_TRUE(queue.push(textPacket(1, 10), PhonePacketQueue::Overflow::DropNew));

    TEST_ASSERT_FALSE(queue.push(big, PhonePacketQueue::Overflow::EvictOldest));

    TEST_ASSERT_EQUAL_UINT32(1, queue.count());
    TEST_ASSERT_EQUAL_UINT32(1, popId(queue));
}

// reconcilePendingRxTimes() re-dates a waiting packet through the header; the phone must get that date.
static void test_headerRxTime_overridesTheEncodedOne(void)
{
    PhonePacketQueue queue(1024, RESERVED);
    meshtastic_MeshPacket in = textPacket(7, 10);
    in.has_rx_time = false;
    in.rx_time = 30; // uptime seconds placeholder
    TEST_ASSERT_TRUE(queue.push(in, PhonePacketQueue::Overflow::DropNew));

    queue.forEachHeader([](PhonePacketQueue::FrameHeader &frame) {
        TEST_ASSERT_EQUAL_UINT32(7, frame.id);
        TEST_ASSERT_EQUAL_UINT32(0x55667788, frame.to);
        frame.rxTime = 1700000000;
        frame.hasRxTime = true;
    });

    meshtastic_MeshPacket out;
    TEST_ASSERT_TRUE(queue.pop(out));
    TEST_ASSERT_TRUE(out.has_rx_time);
    TEST_ASSERT_EQUAL_UINT32(1700000000, out.rx_time);
}

// Where packets live on the heap (STM32WL, PSRAM boards, Portduino), the queue must cost nothing while empty, as the
// packets it replaced did, and still hold the same packets in the same order as a reserved queue.
static void test_onDemandQueue_takesRamOnlyWhileHoldingPackets(void)
{
    PhonePacketQueue queue(1024, PhonePacketQueue::Storage::OnDemand);
    for (uint32_t id = 1; id <= 6; id++)
        TEST_ASSERT_TRUE(queue.push(textPacket(id, 60), PhonePacketQueue::Overflow::DropNew));

    for (uint32_t id = 1; id <= 6; id++)
        TEST_ASSERT_EQUAL_UINT32(id, popId(queue));
    TEST_ASSERT_EQUAL_UINT32(0, queue.bytesUsed());
    TEST_ASSERT_TRUE(queue.push(textPacket(7, 10), PhonePacketQueue::Overflow::DropNew)); // grows again after the release
    TEST_ASSERT_EQUAL_UINT32(7, popId(queue));
}

static void test_reservedQueueThatCouldNotReserve_takesRamLater(void)
{
    largestBlock = 0;
    PhonePacketQueue queue(1024, RESERVED, shortHeapRealloc);
    TEST_ASSERT_FALSE(queue.push(textPacket(1, 10), PhonePacketQueue::Overflow::DropNew));

    largestBlock = SIZE_MAX;
    TEST_ASSERT_TRUE(queue.push(textPacket(2, 10), PhonePacketQueue::Overflow::DropNew));

    TEST_ASSERT_EQUAL_UINT32(1024, queue.budget());
    TEST_ASSERT_EQUAL_UINT32(2, popId(queue));
}

static void test_growth_settlesForTheExactSizeWhenDoublingIsRefused(void)
{
    const size_t frame = frameSizeOf(textPacket(1, 100));
    PhonePacketQueue queue(8 * frame, ON_DEMAND, shortHeapRealloc);
    for (uint32_t id = 1; id <= 2; id++)
        TEST_ASSERT_TRUE(queue.push(textPacket(id, 100), PhonePacketQueue::Overflow::DropNew));

    largestBlock = 3 * frame; // doubling would ask for 4 frames
    TEST_ASSERT_TRUE(queue.push(textPacket(3, 100), PhonePacketQueue::Overflow::DropNew));

    TEST_ASSERT_EQUAL_UINT32(3, queue.count());
}

static void test_evictOldest_makesRoomInHeldRamWhenItCannotGrow(void)
{
    const size_t frame = frameSizeOf(textPacket(1, 100));
    PhonePacketQueue queue(8 * frame, ON_DEMAND, shortHeapRealloc);
    for (uint32_t id = 1; id <= 2; id++)
        TEST_ASSERT_TRUE(queue.push(textPacket(id, 100), PhonePacketQueue::Overflow::DropNew));
    largestBlock = 0;

    TEST_ASSERT_TRUE(queue.push(textPacket(3, 100), PhonePacketQueue::Overflow::EvictOldest));

    TEST_ASSERT_EQUAL_UINT32(2, queue.count());
    TEST_ASSERT_EQUAL_UINT32(2, popId(queue));
    TEST_ASSERT_EQUAL_UINT32(3, popId(queue));
}

static void test_queueThatCannotGrow_keepsItsPacketsWhenRoomCannotBeMade(void)
{
    PhonePacketQueue queue(1024, ON_DEMAND, shortHeapRealloc);
    TEST_ASSERT_TRUE(queue.push(textPacket(1, 10), PhonePacketQueue::Overflow::DropNew));
    largestBlock = 0;

    TEST_ASSERT_FALSE(queue.push(textPacket(2, 10), PhonePacketQueue::Overflow::DropNew));
    TEST_ASSERT_FALSE(queue.push(textPacket(3, 200), PhonePacketQueue::Overflow::EvictOldest)); // never fits what is held

    TEST_ASSERT_EQUAL_UINT32(1, queue.count());
    TEST_ASSERT_EQUAL_UINT32(1, popId(queue));
}

// The other direction on nRF52: writes from the phone wait for the main loop in BleWriteQueue. A burst must come out whole and
// in order, a write that does not fit is refused, and only the very last write counts as a duplicate.
void test_ble_writes_come_out_in_order_and_a_full_queue_refuses(void)
{
    BleWriteQueue<3, 8> queue;
    const uint8_t a[] = {1, 1}, b[] = {2, 2, 2}, c[] = {3}, d[] = {4}, tooLong[9] = {};
    uint16_t len = 0;
    TEST_ASSERT_NULL(queue.front(len));
    TEST_ASSERT_FALSE(queue.push(tooLong, sizeof(tooLong)));
    TEST_ASSERT_TRUE(queue.push(a, sizeof(a)));
    TEST_ASSERT_TRUE(queue.repeatsLast(a, sizeof(a)));
    TEST_ASSERT_FALSE(queue.repeatsLast(a, 1));
    TEST_ASSERT_TRUE(queue.push(b, sizeof(b)));
    TEST_ASSERT_FALSE(queue.repeatsLast(a, sizeof(a)));
    TEST_ASSERT_TRUE(queue.push(c, sizeof(c)));
    TEST_ASSERT_FALSE(queue.push(d, sizeof(d)));

    TEST_ASSERT_EQUAL_HEX8_ARRAY(a, queue.front(len), sizeof(a));
    queue.pop();
    TEST_ASSERT_TRUE(queue.push(d, sizeof(d)));
    TEST_ASSERT_EQUAL_HEX8_ARRAY(b, queue.front(len), sizeof(b));
    TEST_ASSERT_EQUAL_UINT16(sizeof(b), len);
    queue.pop();
    TEST_ASSERT_EQUAL_HEX8(3, queue.front(len)[0]);
    queue.pop();
    TEST_ASSERT_EQUAL_HEX8(4, queue.front(len)[0]);
    queue.pop();
    TEST_ASSERT_TRUE(queue.empty());
    TEST_ASSERT_TRUE(queue.repeatsLast(d, sizeof(d)));
    queue.forgetLast(); // a new connection may start with the same bytes
    TEST_ASSERT_FALSE(queue.repeatsLast(d, sizeof(d)));
}

void setUp(void)
{
    largestBlock = SIZE_MAX;
}

void tearDown(void) {}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
    RUN_TEST(test_roundTrip_keepsEveryFieldThePhoneSees);
    RUN_TEST(test_pop_returnsPacketsInArrivalOrder);
    RUN_TEST(test_shortPackets_packSeveralPerPoolSlot);
    RUN_TEST(test_dropNew_keepsQueuedPacketsWhenFull);
    RUN_TEST(test_evictOldest_dropsAsManyFramesAsTheArrivalNeeds);
    RUN_TEST(test_packetLargerThanBudget_isRefusedWithoutEvicting);
    RUN_TEST(test_headerRxTime_overridesTheEncodedOne);
    RUN_TEST(test_onDemandQueue_takesRamOnlyWhileHoldingPackets);
    RUN_TEST(test_reservedQueueThatCouldNotReserve_takesRamLater);
    RUN_TEST(test_growth_settlesForTheExactSizeWhenDoublingIsRefused);
    RUN_TEST(test_evictOldest_makesRoomInHeldRamWhenItCannotGrow);
    RUN_TEST(test_queueThatCannotGrow_keepsItsPacketsWhenRoomCannotBeMade);
    RUN_TEST(test_ble_writes_come_out_in_order_and_a_full_queue_refuses);
    exit(UNITY_END());
}

void loop() {}
