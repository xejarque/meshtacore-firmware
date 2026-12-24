// SPDX-License-Identifier: AGPL-3.0-only
// Adapted from ZephCore 1.19.0 zephcore/helpers/RouteHold.h (MIT): LICENSES/MIT-ZephCore.txt.
#pragma once

#include <cstdint>
#include <cstring>

/// A route's identity: FNV-1a over the encoded path length and the path bytes it names (at most maxBytes of them).
inline uint32_t meshCoreRouteFingerprint(const uint8_t *path, uint8_t pathLenByte, uint8_t maxBytes)
{
    uint32_t h = 2166136261u;
    uint32_t n = (uint32_t)(pathLenByte & 63) * (uint32_t)((pathLenByte >> 6) + 1);
    if (n > maxBytes)
        n = maxBytes;
    h = (h ^ pathLenByte) * 16777619u;
    for (uint32_t i = 0; i < n; i++)
        h = (h ^ path[i]) * 16777619u;
    return h;
}

/**
 * Contacts whose stored route got a direct text ACKed (ZephCore 1.19.0): a path return does not replace such a route
 * until it misses MAX_MISSES in a row or is released. RAM only.
 */
class MeshCoreRouteHold
{
  public:
    static constexpr int SLOTS = 8;
    static constexpr int KEY_LEN = 6; // the start of the contact's public key
    static constexpr uint8_t MAX_MISSES = 2;

    /// A direct text sent over route fp was acknowledged.
    void delivered(const uint8_t *key, uint32_t fp, uint32_t nowMs)
    {
        int i = find(key);
        if (i < 0)
            i = freeOrLeastRecentlyProven();
        memcpy(slots[i].key, key, KEY_LEN);
        slots[i].fp = fp;
        slots[i].provenMs = nowMs;
        slots[i].misses = 0;
        slots[i].used = true;
        slots[i].held = true;
    }

    /// A direct text sent over route fp got no ACK in time.
    void missed(const uint8_t *key, uint32_t fp)
    {
        const int i = find(key);
        if (i >= 0 && slots[i].held && slots[i].fp == fp && ++slots[i].misses >= MAX_MISSES)
            slots[i].held = false;
    }

    /// The route was reset, or our ACK over it was lost: no longer held.
    void release(const uint8_t *key)
    {
        const int i = find(key);
        if (i >= 0)
            slots[i].held = false;
    }

    /// Whether a path return must leave route fp in place.
    bool holds(const uint8_t *key, uint32_t fp) const
    {
        const int i = find(key);
        return i >= 0 && slots[i].held && slots[i].fp == fp;
    }

  private:
    struct Slot {
        uint8_t key[KEY_LEN];
        uint32_t fp;
        uint32_t provenMs;
        uint8_t misses;
        bool used;
        bool held;
    };
    Slot slots[SLOTS] = {};

    int find(const uint8_t *key) const
    {
        for (int i = 0; i < SLOTS; i++) {
            if (slots[i].used && memcmp(slots[i].key, key, KEY_LEN) == 0)
                return i;
        }
        return -1;
    }

    int freeOrLeastRecentlyProven() const
    {
        int pick = 0;
        for (int k = 0; k < SLOTS; k++) {
            if (!slots[k].used)
                return k;
            if ((int32_t)(slots[k].provenMs - slots[pick].provenMs) < 0)
                pick = k;
        }
        return pick;
    }
};

/// Received texts, to tell a repeat of one already received: the sender never saw our ACK.
class MeshCoreTextRepeats
{
  public:
    static constexpr int SLOTS = 8;
    static constexpr int KEY_LEN = 6;

    /// What a received text is: a new one, the first time it comes again, or any time after that.
    enum class Copy : uint8_t { New, FirstRepeat, LaterRepeat };

    /// Records a received text and says which copy of it this is. The text counts too: a sender whose clock was reset
    /// reuses timestamps.
    Copy note(const uint8_t *key, uint32_t timestamp, const char *text)
    {
        const uint32_t digest = textDigest(text);
        for (auto &s : slots) {
            if (s.state != FREE && s.timestamp == timestamp && s.digest == digest && memcmp(s.key, key, KEY_LEN) == 0) {
                if (s.state != SEEN)
                    return Copy::LaterRepeat;
                s.state = REPEATED;
                return Copy::FirstRepeat;
            }
        }
        Slot &s = slots[next];
        next = (uint8_t)((next + 1) % SLOTS);
        memcpy(s.key, key, KEY_LEN);
        s.timestamp = timestamp;
        s.digest = digest;
        s.state = SEEN;
        return Copy::New;
    }

    /// Undoes the last note() that returned New: that text was not delivered, so its next copy is new again.
    void forgetLast()
    {
        next = (uint8_t)((next + SLOTS - 1) % SLOTS);
        slots[next].state = FREE;
    }

  private:
    enum : uint8_t { FREE = 0, SEEN, REPEATED };
    struct Slot {
        uint8_t key[KEY_LEN];
        uint32_t timestamp;
        uint32_t digest;
        uint8_t state;
    };
    Slot slots[SLOTS] = {};
    uint8_t next = 0;

    /// FNV-1a of the text.
    static uint32_t textDigest(const char *text)
    {
        uint32_t hash = 2166136261u;
        for (; *text; text++)
            hash = (hash ^ (uint8_t)*text) * 16777619u;
        return hash;
    }
};
