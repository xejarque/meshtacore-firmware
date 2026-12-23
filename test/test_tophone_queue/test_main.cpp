// Unit tests for the to-phone queue as MeshService drives it: MeshService::phoneOverflowPolicy(),
// sendToPhone() and getForPhone() in src/mesh/MeshService.cpp. The byte-level mechanics of the queue
// (packing, eviction, round trip) are pinned in test_phone_packet_queue.
//
// Why the behaviour is required:
//  - An ACK/NAK (ROUTING_APP) is the phone's only delivery confirmation, and a text is what the user
//    reads, so both must displace the oldest packet rather than be dropped when sustained downlink
//    keeps the queue full (#11480). Anything else arriving at a full queue is dropped.
//  - decoded.portnum aliases encrypted.size in the payload union, so a still-encrypted packet must
//    never be classified from it.
//  - The queue keeps packets encoded in the RAM of the pool slots it no longer reserves, so it must
//    hold more short packets than the slot count it replaced, and hand each back in order.
//
// Regressions guarded: ACKs dropped on a busy downlink, an encrypted packet evicting the queue, a
// sendToPhone() that stops passing the policy to the queue (checked end to end on a full queue), and
// a queue that is back to one packet per pool slot (no depth gained for the RAM spent).

#include "MeshTypes.h"
#include "TestUtil.h"
#include <unity.h>

#if ARCH_PORTDUINO // portduino_config.maxtophone is what sizes the queue under test

#include "configuration.h"
#include "mesh/MeshService.h"
#include "mesh/NodeDB.h"
#include "platform/portduino/PortduinoGlue.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

// Queue size for the suite, in old pool slots. MAX_RX_TOPHONE resolves to portduino_config.maxtophone,
// read when MeshService sizes its byte budget.
static const int TEST_QUEUE_LEN = 4;

static MeshService *testService = nullptr;
static MeshService *savedService = nullptr;
static int savedMaxToPhone = 0;
static meshtastic_Config_DeviceConfig_RebroadcastMode savedRebroadcastMode;

static meshtastic_MeshPacket decodedPacket(uint32_t id, meshtastic_PortNum portnum)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.from = 0x11223344;
    p.to = NODENUM_BROADCAST;
    p.id = id;
    p.which_payload_variant = meshtastic_MeshPacket_decoded_tag;
    p.decoded.portnum = portnum;
    return p;
}

static void sendToPhone(uint32_t id, meshtastic_PortNum portnum)
{
    meshtastic_MeshPacket *p = packetPool.allocCopy(decodedPacket(id, portnum));
    TEST_ASSERT_NOT_NULL(p);
    service->sendToPhone(p);
}

/// Drain the queue, returning the delivered packet ids in order.
static std::vector<uint32_t> drainIds()
{
    std::vector<uint32_t> ids;
    while (meshtastic_MeshPacket *p = service->getForPhone()) {
        ids.push_back(p->id);
        service->releaseToPool(p);
    }
    return ids;
}

static bool evictsOldest(const meshtastic_MeshPacket &p)
{
    return MeshService::phoneOverflowPolicy(p) == PhonePacketQueue::Overflow::EvictOldest;
}

static void test_routingResponse_evictsOldestWhenFull(void)
{
    TEST_ASSERT_TRUE(evictsOldest(decodedPacket(1, meshtastic_PortNum_ROUTING_APP)));
}

static void test_text_evictsOldestWhenFull(void)
{
    TEST_ASSERT_TRUE(evictsOldest(decodedPacket(1, meshtastic_PortNum_TEXT_MESSAGE_APP)));
}

static void test_lowPriorityPacket_isDroppedWhenFull(void)
{
    TEST_ASSERT_FALSE(evictsOldest(decodedPacket(1, meshtastic_PortNum_TELEMETRY_APP)));
}

static void test_encryptedPacket_isNotClassifiedByPortnum(void)
{
    meshtastic_MeshPacket p = meshtastic_MeshPacket_init_zero;
    p.which_payload_variant = meshtastic_MeshPacket_encrypted_tag;
    p.encrypted.size = meshtastic_PortNum_ROUTING_APP;

    TEST_ASSERT_FALSE(evictsOldest(p));
}

static void sendBigToPhone(uint32_t id, meshtastic_PortNum portnum)
{
    meshtastic_MeshPacket src = decodedPacket(id, portnum);
    src.decoded.payload.size = 200;
    memset(src.decoded.payload.bytes, 'x', src.decoded.payload.size);
    meshtastic_MeshPacket *p = packetPool.allocCopy(src);
    TEST_ASSERT_NOT_NULL(p);
    service->sendToPhone(p);
}

/// Fill the queue through sendToPhone() with 200-byte telemetry until one more would not fit; returns the last id sent.
static uint32_t fillWithBigTelemetry()
{
    const PhonePacketQueue &queue = service->phoneQueue();
    uint32_t id = 0;
    size_t before;
    do {
        before = queue.count();
        sendBigToPhone(++id, meshtastic_PortNum_TELEMETRY_APP);
    } while (queue.count() > before);
    return id - 1; // the last one was dropped by the full queue
}

static void assertDelivered(const std::vector<uint32_t> &expected, const char *what)
{
    const std::vector<uint32_t> ids = drainIds();
    TEST_ASSERT_EQUAL_UINT32_MESSAGE(expected.size(), ids.size(), what);
    for (size_t i = 0; i < expected.size(); i++)
        TEST_ASSERT_EQUAL_UINT32_MESSAGE(expected[i], ids[i], what);
}

// End to end: sendToPhone() must hand the policy to the queue, so a routing response displaces the oldest.
static void test_sendToPhone_routingResponseEvictsOldestOnAFullQueue(void)
{
    const uint32_t last = fillWithBigTelemetry();
    TEST_ASSERT_GREATER_THAN_UINT32(1, last);
    sendBigToPhone(100, meshtastic_PortNum_ROUTING_APP);

    std::vector<uint32_t> expected;
    for (uint32_t id = 2; id <= last; id++)
        expected.push_back(id);
    expected.push_back(100);
    assertDelivered(expected, "the oldest telemetry should have made room for the routing response");
}

static void test_sendToPhone_telemetryIsDroppedOnAFullQueue(void)
{
    const uint32_t last = fillWithBigTelemetry();

    std::vector<uint32_t> expected;
    for (uint32_t id = 1; id <= last; id++)
        expected.push_back(id);
    assertDelivered(expected, "a telemetry arrival must not evict what is queued");
}

// Twice the old slot count of short packets: a queue sized in slots would have dropped half of them.
static void test_queue_holdsMoreShortPacketsThanTheSlotsItReplaced(void)
{
    const uint32_t sent = 2 * TEST_QUEUE_LEN;
    for (uint32_t id = 1; id <= sent; id++)
        sendToPhone(id, meshtastic_PortNum_TELEMETRY_APP);

    const std::vector<uint32_t> ids = drainIds();
    TEST_ASSERT_EQUAL_UINT32(sent, ids.size());
    for (uint32_t i = 0; i < sent; i++)
        TEST_ASSERT_EQUAL_UINT32(i + 1, ids[i]);
}

// A report leaves the last quarter of the queue to packets worth more, however small each one is.
static void test_queue_reportsNearlyFullAtThreeQuartersOfItsBytes(void)
{
    const PhonePacketQueue &queue = service->phoneQueue();
    TEST_ASSERT_FALSE(service->isToPhoneQueueNearlyFull());

    uint32_t id = 0;
    while (queue.bytesUsed() < queue.budget() / 4 * 3) {
        TEST_ASSERT_FALSE(service->isToPhoneQueueNearlyFull());
        sendToPhone(++id, meshtastic_PortNum_TELEMETRY_APP);
    }

    TEST_ASSERT_TRUE(service->isToPhoneQueueNearlyFull());
}

void setUp(void)
{
    savedMaxToPhone = portduino_config.maxtophone;
    savedRebroadcastMode = config.device.rebroadcast_mode;
    portduino_config.maxtophone = TEST_QUEUE_LEN;
    config.device.rebroadcast_mode = meshtastic_Config_DeviceConfig_RebroadcastMode_ALL;

    testService = new MeshService();
    savedService = service;
    service = testService;
}

void tearDown(void)
{
    drainIds(); // a failed assertion longjmps past any in-test drain
    service = savedService;
    delete testService;
    testService = nullptr;
    portduino_config.maxtophone = savedMaxToPhone;
    config.device.rebroadcast_mode = savedRebroadcastMode;
}

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();

    printf("\n=== toPhoneQueue overflow policy ===\n");

    RUN_TEST(test_routingResponse_evictsOldestWhenFull);
    RUN_TEST(test_text_evictsOldestWhenFull);
    RUN_TEST(test_lowPriorityPacket_isDroppedWhenFull);
    RUN_TEST(test_encryptedPacket_isNotClassifiedByPortnum);
    RUN_TEST(test_queue_reportsNearlyFullAtThreeQuartersOfItsBytes);
    RUN_TEST(test_queue_holdsMoreShortPacketsThanTheSlotsItReplaced);
    RUN_TEST(test_sendToPhone_routingResponseEvictsOldestOnAFullQueue);
    RUN_TEST(test_sendToPhone_telemetryIsDroppedOnAFullQueue);

    exit(UNITY_END());
}

void loop() {}

#else // !ARCH_PORTDUINO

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
