#include "PhonePacketQueue.h"

#include "DebugConfiguration.h"
#include "mesh-pb-constants.h"

#include <cstring>
#include <pb_encode.h>

PhonePacketQueue::PhonePacketQueue(size_t budgetBytes, Storage storage, Reallocate reallocateBuffer)
    : storageMode(storage), limit(budgetBytes), reallocate(reallocateBuffer)
{
    if (storageMode == Storage::Reserved && !ensureAllocated(limit))
        LOG_ERROR("ToPhone queue: could not reserve its budget, taking RAM as packets arrive");
}

PhonePacketQueue::~PhonePacketQueue()
{
    free(buffer);
}

bool PhonePacketQueue::push(const meshtastic_MeshPacket &p, Overflow overflow)
{
    // The sizing pass runs the same encoder as the write below, so once it succeeds the write cannot fail: nothing is
    // evicted for a packet that will not be queued.
    size_t bodyLen = 0;
    if (!pb_get_encoded_size(&bodyLen, &meshtastic_MeshPacket_msg, &p)) {
        LOG_ERROR("ToPhone queue: packet 0x%08x does not encode", p.id);
        return false;
    }

    concurrency::LockGuard guard(&lock);
    const size_t needed = frameSize(bodyLen);
    if (needed > limit) {
        LOG_WARN("ToPhone queue: %u B packet is larger than the %u B queue", (unsigned)needed, (unsigned)limit);
        return false;
    }
    const size_t wanted = used + needed < limit ? used + needed : limit;
    const size_t capacity = ensureAllocated(wanted) ? limit : allocated; // short on RAM: make room in what is held
    if (!makeRoom(needed, overflow, capacity))
        return false;

    const FrameHeader header = {p.id, p.to, p.rx_time, static_cast<uint16_t>(bodyLen), p.has_rx_time};
    if (pb_encode_to_bytes(buffer + used + sizeof(FrameHeader), bodyLen, &meshtastic_MeshPacket_msg, &p) != bodyLen) {
        releaseIfDrained();
        return false;
    }
    writeHeader(used, header);
    used = used + needed; // plain load and store: an atomic add needs libatomic on Cortex-M0+
    frames = frames + 1;
    return true;
}

bool PhonePacketQueue::pop(meshtastic_MeshPacket &out)
{
    concurrency::LockGuard guard(&lock);
    while (frames > 0) {
        const FrameHeader header = readHeader(0);
        out = meshtastic_MeshPacket_init_zero;
        const bool decoded = pb_decode_from_bytes(buffer + sizeof(FrameHeader), header.bodyLen, &meshtastic_MeshPacket_msg, &out);
        dropOldest();
        if (decoded) {
            out.rx_time = header.rxTime;
            out.has_rx_time = header.hasRxTime;
            releaseIfDrained();
            return true;
        }
        LOG_ERROR("ToPhone queue: drop packet 0x%08x that no longer decodes", header.id);
    }
    releaseIfDrained();
    return false;
}

PhonePacketQueue::FrameHeader PhonePacketQueue::readHeader(size_t offset) const
{
    FrameHeader header;
    memcpy(&header, buffer + offset, sizeof(header));
    return header;
}

void PhonePacketQueue::writeHeader(size_t offset, const FrameHeader &header)
{
    memcpy(buffer + offset, &header, sizeof(header));
}

size_t PhonePacketQueue::nextFrame(size_t offset) const
{
    return offset + frameSize(readHeader(offset).bodyLen);
}

bool PhonePacketQueue::makeRoom(size_t needed, Overflow overflow, size_t capacity)
{
    if (used + needed <= capacity)
        return true;
    if (overflow == Overflow::DropNew || needed > capacity) {
        LOG_WARN("ToPhone queue full, drop packet");
        return false;
    }
    LOG_WARN("ToPhone queue full, discard oldest");
    while (used + needed > capacity)
        dropOldest();
    return true;
}

bool PhonePacketQueue::ensureAllocated(size_t bytes)
{
    if (bytes <= allocated)
        return true;
    const size_t doubled = 2 * allocated < limit ? 2 * allocated : limit;
    // Grow geometrically, so filling the queue costs few reallocations; settle for the exact size on a short heap.
    if ((doubled > bytes && resizeBuffer(doubled)) || resizeBuffer(bytes))
        return true;
    LOG_WARN("ToPhone queue: no RAM to grow to %u B", (unsigned)bytes);
    return false;
}

bool PhonePacketQueue::resizeBuffer(size_t bytes)
{
    auto *grown = static_cast<uint8_t *>(reallocate(buffer, bytes));
    if (!grown)
        return false;
    buffer = grown;
    allocated = bytes;
    return true;
}

void PhonePacketQueue::dropOldest()
{
    const size_t oldest = nextFrame(0);
    memmove(buffer, buffer + oldest, used - oldest);
    used = used - oldest;
    frames = frames - 1;
}

void PhonePacketQueue::releaseIfDrained()
{
    if (storageMode != Storage::OnDemand || frames > 0)
        return;
    free(buffer);
    buffer = nullptr;
    allocated = 0;
}
