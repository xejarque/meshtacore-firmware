// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#pragma once

#include <atomic>
#include <stdint.h>
#include <string.h>

/// ToRadio writes on their way from the BLE event task (the only writer) to the main loop (the only reader), without a lock.
/// With room for one, a phone that writes a burst while the main loop is busy for over the wait lost its messages.
template <size_t SLOTS, size_t SLOT_LEN> class BleWriteQueue
{
  public:
    bool full() const { return pushed.load(std::memory_order_acquire) - popped.load(std::memory_order_acquire) >= SLOTS; }
    bool empty() const { return pushed.load(std::memory_order_acquire) == popped.load(std::memory_order_acquire); }

    /// Writer. True if data is byte for byte the last write pushed: the phone sent it twice.
    bool repeatsLast(const uint8_t *data, uint16_t len) const
    {
        const Slot &last = slots[(pushed.load(std::memory_order_relaxed) + SLOTS - 1) % SLOTS];
        return hasLast.load(std::memory_order_acquire) && last.len == len && memcmp(last.data, data, len) == 0;
    }

    /// Writer. False when there is no room or the write does not fit.
    bool push(const uint8_t *data, uint16_t len)
    {
        if (len == 0 || len > SLOT_LEN || full())
            return false;
        const uint32_t at = pushed.load(std::memory_order_relaxed);
        memcpy(slots[at % SLOTS].data, data, len);
        slots[at % SLOTS].len = len;
        hasLast.store(true, std::memory_order_relaxed);
        pushed.store(at + 1, std::memory_order_release);
        return true;
    }

    /// Reader. The oldest write, or nullptr. It stays in place until pop().
    const uint8_t *front(uint16_t &len) const
    {
        if (empty())
            return nullptr;
        const Slot &slot = slots[popped.load(std::memory_order_relaxed) % SLOTS];
        len = slot.len;
        return slot.data;
    }

    /// Reader.
    void pop()
    {
        if (!empty())
            popped.store(popped.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }

    /// Reader, while the writer is held off: the next connection may start with the same bytes this one ended with.
    void forgetLast() { hasLast.store(false, std::memory_order_release); }

  private:
    struct Slot {
        uint16_t len;
        uint8_t data[SLOT_LEN];
    };
    Slot slots[SLOTS] = {};
    std::atomic<uint32_t> pushed{0}, popped{0};
    std::atomic<bool> hasLast{false};
};
