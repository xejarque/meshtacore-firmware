// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#include "modules/NexusScratch.h"

#include <cstdlib>
#include <cstring>

namespace meshtastic::nexus
{

ScratchArena::Frame::Frame(ScratchArena &owner) : arena(owner), mark(owner.used) {}

ScratchArena::Frame::~Frame()
{
    while (spilled) {
        Spill *next = spilled->next;
        free(spilled);
        spilled = next;
    }
    arena.used = mark;
}

void *ScratchArena::Frame::takeZeroed(size_t size)
{
    void *memory = arena.fromBlock(size);
    if (!memory)
        memory = spill(size);
    return memory ? memset(memory, 0, size) : nullptr;
}

void *ScratchArena::Frame::spill(size_t size)
{
    auto *raw = static_cast<uint8_t *>(arena.allocate(SPILL_HEADER + size));
    if (!raw)
        return nullptr;
    auto *head = reinterpret_cast<Spill *>(raw);
    head->next = spilled;
    spilled = head;
    ++arena.spillCount;
    return raw + SPILL_HEADER;
}

void *ScratchArena::fromBlock(size_t size)
{
    const size_t start = (used + ALIGNMENT - 1) & ~(ALIGNMENT - 1);
    if (size > capacity || start > capacity - size)
        return nullptr;
    used = start + size;
    if (used > highWater)
        highWater = used;
    return block + start;
}

} // namespace meshtastic::nexus
