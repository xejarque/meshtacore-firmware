#pragma once

#include "MeshTypes.h"
#include "concurrency/Lock.h"
#include "concurrency/LockGuard.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>

/// Packets waiting for the phone, protobuf-encoded back to back in a byte budget, each behind a FrameHeader.
/// Thread-safe: the phone APIs pop from their own tasks (the nRF52 BLE event task) while the main loop pushes.
class PhonePacketQueue
{
  public:
    enum class Overflow : uint8_t {
        DropNew,     // a full queue keeps what it holds and refuses the arrival
        EvictOldest, // the oldest frames make room, as many as the arrival needs
    };

    enum class Storage : uint8_t {
        Reserved, // the whole budget is taken at construction: RAM the static packet pool gave up
        OnDemand, // taken as frames arrive and given back when the queue drains, like a dynamic pool's packets
    };

    /// What MeshService reads or rewrites while a packet waits, without decoding it. On pop, its rx_time wins.
    struct FrameHeader {
        uint32_t id;
        uint32_t to;
        uint32_t rxTime;
        uint16_t bodyLen;
        bool hasRxTime;
    };

    /// realloc's contract, and free() must accept what it returns. Tests pass one that runs out of RAM.
    using Reallocate = void *(*)(void *block, size_t bytes);

    PhonePacketQueue(size_t budgetBytes, Storage storage, Reallocate reallocateBuffer = &std::realloc);
    ~PhonePacketQueue();
    PhonePacketQueue(const PhonePacketQueue &) = delete;
    PhonePacketQueue &operator=(const PhonePacketQueue &) = delete;

    /// Queue a copy of p. False when it was not queued: it does not fit the budget, or the queue is full under DropNew.
    bool push(const meshtastic_MeshPacket &p, Overflow overflow);

    /// Decode the oldest packet into out and remove it; a frame that fails to decode is dropped. False when empty.
    bool pop(meshtastic_MeshPacket &out);

    /// Visit every waiting frame's header, oldest first. The visitor may rewrite rxTime and hasRxTime.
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
    size_t budget() const { return limit; }

    /// Bytes a packet whose body encodes to bodyLen takes in the queue.
    static constexpr size_t frameSize(size_t bodyLen) { return sizeof(FrameHeader) + bodyLen; }

  private:
    const Storage storageMode;
    const size_t limit;
    const Reallocate reallocate;
    uint8_t *buffer = nullptr;
    size_t allocated = 0;
    // Atomic because the accessors read them without the lock; only a holder of the lock writes them.
    std::atomic<size_t> used{0};
    std::atomic<size_t> frames{0};
    concurrency::Lock lock;

    FrameHeader readHeader(size_t offset) const;
    void writeHeader(size_t offset, const FrameHeader &header);
    size_t nextFrame(size_t offset) const;
    bool makeRoom(size_t needed, Overflow overflow, size_t capacity);
    bool ensureAllocated(size_t bytes);
    bool resizeBuffer(size_t bytes);
    void dropOldest();
    void releaseIfDrained();
};
