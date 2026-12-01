#include "PhonePacketQueue.h"

#include "DebugConfiguration.h"
#include "mesh-pb-constants.h"

#include <cstring>
#include <pb_encode.h>

PhonePacketQueue::PhonePacketQueue(size_t budgetBytes) : storage(budgetBytes) {}

bool PhonePacketQueue::push(const meshtastic_MeshPacket &p, Overflow overflow)
{
    size_t bodyLen = 0;
    if (!pb_get_encoded_size(&bodyLen, &meshtastic_MeshPacket_msg, &p)) {
        LOG_ERROR("ToPhone queue: packet 0x%08x does not encode", p.id);
        return false;
    }

    concurrency::LockGuard guard(&lock);
    const size_t needed = frameSize(bodyLen);
    if (!makeRoom(needed, overflow))
        return false;

    const FrameHeader header = {p.id, p.to, p.rx_time, static_cast<uint16_t>(bodyLen), p.has_rx_time};
    if (pb_encode_to_bytes(&storage[used + sizeof(FrameHeader)], bodyLen, &meshtastic_MeshPacket_msg, &p) != bodyLen)
        return false;
    writeHeader(used, header);
    used += needed;
    frames++;
    return true;
}

bool PhonePacketQueue::pop(meshtastic_MeshPacket &out)
{
    concurrency::LockGuard guard(&lock);
    while (frames > 0) {
        const FrameHeader header = readHeader(0);
        out = meshtastic_MeshPacket_init_zero;
        const bool decoded =
            pb_decode_from_bytes(&storage[sizeof(FrameHeader)], header.bodyLen, &meshtastic_MeshPacket_msg, &out);
        dropOldest();
        if (decoded) {
            out.rx_time = header.rxTime;
            out.has_rx_time = header.hasRxTime;
            return true;
        }
        LOG_ERROR("ToPhone queue: drop packet 0x%08x that no longer decodes", header.id);
    }
    return false;
}

PhonePacketQueue::FrameHeader PhonePacketQueue::readHeader(size_t offset) const
{
    FrameHeader header;
    memcpy(&header, &storage[offset], sizeof(header));
    return header;
}

void PhonePacketQueue::writeHeader(size_t offset, const FrameHeader &header)
{
    memcpy(&storage[offset], &header, sizeof(header));
}

size_t PhonePacketQueue::nextFrame(size_t offset) const
{
    return offset + frameSize(readHeader(offset).bodyLen);
}

bool PhonePacketQueue::makeRoom(size_t needed, Overflow overflow)
{
    if (needed > storage.size()) {
        LOG_WARN("ToPhone queue: %u B packet is larger than the %u B queue", (unsigned)needed, (unsigned)storage.size());
        return false;
    }
    if (storage.size() - used >= needed)
        return true;
    if (overflow == Overflow::DropNew) {
        LOG_WARN("ToPhone queue full, drop packet");
        return false;
    }
    LOG_WARN("ToPhone queue full, discard oldest");
    while (storage.size() - used < needed)
        dropOldest();
    return true;
}

void PhonePacketQueue::dropOldest()
{
    const size_t oldest = nextFrame(0);
    memmove(&storage[0], &storage[oldest], used - oldest);
    used -= oldest;
    frames--;
}
