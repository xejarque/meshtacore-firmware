#pragma once

#include "MeshTypes.h"
#include "concurrency/Lock.h"
#include "concurrency/LockGuard.h"

#include <cstddef>
#include <cstdint>
#include <vector>

/**
 * Packets waiting for the phone, kept protobuf-encoded in a fixed byte budget.
 *
 * A queued MeshPacket used to hold a whole pool slot (sizeof(meshtastic_MeshPacket), ~424 B) whatever its content,
 * while a typical text encodes to under 100 B. Frames are packed back to back: a FrameHeader, then the encoded packet.
 * The header carries what MeshService reads or rewrites while a packet waits (id, to, rx_time), so those never need a
 * decode; on pop the header's rx_time wins over the one encoded in the body.
 */
class PhonePacketQueue
{
  public:
    enum class Overflow : uint8_t {
        DropNew,      // a full queue keeps what it holds and refuses the arrival
        EvictOldest,  // the oldest frames make room, as many as the arrival needs
    };

    /** What MeshService reads or rewrites while a packet waits, without decoding it. */
    struct FrameHeader {
        uint32_t id;
        uint32_t to;
        uint32_t rxTime;
        uint16_t bodyLen;
        bool hasRxTime;
    };

    explicit PhonePacketQueue(size_t budgetBytes);

    /** Queue a copy of p. False when it was not queued: it does not fit the budget, or the queue is full under DropNew. */
    bool push(const meshtastic_MeshPacket &p, Overflow overflow);

    /** Decode the oldest packet into out and remove it. A frame that fails to decode is dropped and the next is tried.
     *  False when the queue is empty. */
    bool pop(meshtastic_MeshPacket &out);

    /** Visit every waiting frame's header, oldest first. The visitor may rewrite rxTime and hasRxTime. */
    template <class Visitor> void forEachHeader(Visitor visit)
    {
        concurrency::LockGuard guard(&lock);
        for (size_t offset = 0; offset < used; offset = nextFrame(offset)) {
            FrameHeader header = readHeader(offset);
            visit(header);
            writeHeader(offset, header);
        }
    }

    bool isEmpty() const { return frames == 0; }
    size_t count() const { return frames; }
    size_t bytesUsed() const { return used; }
    size_t budget() const { return storage.size(); }

    /** Bytes a packet whose body encodes to bodyLen takes in the queue. */
    static constexpr size_t frameSize(size_t bodyLen) { return sizeof(FrameHeader) + bodyLen; }

  private:
    std::vector<uint8_t> storage;
    size_t used = 0;
    size_t frames = 0;
    concurrency::Lock lock;

    FrameHeader readHeader(size_t offset) const;
    void writeHeader(size_t offset, const FrameHeader &header);
    size_t nextFrame(size_t offset) const;
    bool makeRoom(size_t needed, Overflow overflow);
    void dropOldest();
};
