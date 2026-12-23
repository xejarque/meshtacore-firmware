// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <type_traits>

namespace meshtastic::nexus
{

/// Shared LIFO block for Nexus's per-reply buffers, taken through a Frame; what does not fit spills to the heap.
/// Frames must close in reverse order: use it from the main loop only.
class ScratchArena
{
  public:
    static constexpr size_t ALIGNMENT = 8;
    using SpillAllocator = void *(*)(size_t);

    class Frame
    {
      public:
        explicit Frame(ScratchArena &owner);
        ~Frame();
        Frame(const Frame &) = delete;
        Frame &operator=(const Frame &) = delete;

        /// A zeroed array or struct, or nullptr if neither the block nor the heap can supply it.
        template <typename T> [[nodiscard]] T *tryTake()
        {
            static_assert(std::is_trivially_copyable<T>::value && std::is_trivially_destructible<T>::value,
                          "only plain data: the arena runs no constructor or destructor");
            static_assert(alignof(T) <= ALIGNMENT, "the arena aligns to 8 bytes");
            return static_cast<T *>(takeZeroed(sizeof(T)));
        }

      private:
        struct Spill {
            Spill *next;
        };
        static constexpr size_t SPILL_HEADER = (sizeof(Spill) + ALIGNMENT - 1) & ~(ALIGNMENT - 1);

        void *takeZeroed(size_t size);
        void *spill(size_t size);

        ScratchArena &arena;
        const size_t mark;
        Spill *spilled = nullptr;
    };

    ScratchArena(const ScratchArena &) = delete;
    ScratchArena &operator=(const ScratchArena &) = delete;

    /// Most bytes ever taken at once: what the block has to cover.
    size_t peak() const { return highWater; }
    /// Buffers that did not fit and came from the heap.
    uint32_t spills() const { return spillCount; }
    /// Bytes the block can still hand out, before alignment.
    size_t room() const { return capacity - used; }

  protected:
    ScratchArena(uint8_t *storage, size_t size, SpillAllocator allocator) : block(storage), capacity(size), allocate(allocator) {}

  private:
    void *fromBlock(size_t size);

    uint8_t *const block;
    const size_t capacity;
    const SpillAllocator allocate;
    size_t used = 0;
    size_t highWater = 0;
    uint32_t spillCount = 0;
};

/// A ScratchArena that owns its Capacity bytes.
template <size_t Capacity> class FixedScratchArena : public ScratchArena
{
  public:
    // A replacement allocator must return null or memory compatible with free().
    explicit FixedScratchArena(SpillAllocator allocator = std::malloc) : ScratchArena(storage, Capacity, allocator) {}

  private:
    alignas(ALIGNMENT) uint8_t storage[Capacity];
};

} // namespace meshtastic::nexus

// Keep array extents for sizeof() while requiring each caller to handle exhaustion before using the buffer.
#define NEXUS_TAKE_SCRATCH(frame, type, name, ...)                                                                               \
    auto *name##Storage = (frame).tryTake<type>();                                                                               \
    if (!name##Storage) {                                                                                                        \
        __VA_ARGS__;                                                                                                             \
    }                                                                                                                            \
    auto &name = *name##Storage
