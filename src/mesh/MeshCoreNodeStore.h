// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#pragma once

#include "MeshCoreNodeNum.h"

#include "configuration.h" // the ARCH_* macros the memory classes key off
#include "memory/MemClass.h"
#include "meshUtils.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// About 120 B a node, all in RAM. LARGE matches MeshCore's own MAX_CONTACTS; the rest follow the class budgets.
// An nRF52 companion with a screen and a GPS (the ThinkNode M1) is the tight one: measured with 88 % of its heap used and
// 14 KB free. HAS_GPS is no help here: boards leave it 0 and name the GPS pins.
#if MESHTASTIC_MEM_CLASS == MEM_CLASS_SMALL && HAS_SCREEN && defined(ARCH_NRF52) && defined(GPS_RX_PIN)
#define MESHCORE_HEAP_TIGHT_BOARD 1
#endif

#ifndef MESHCORE_NODES_MAX
#if MESHTASTIC_MEM_CLASS <= MEM_CLASS_TINY
#define MESHCORE_NODES_MAX 16
#elif MESHTASTIC_MEM_CLASS == MEM_CLASS_SMALL
#ifdef MESHCORE_HEAP_TIGHT_BOARD
// Contacts only need room for the favourites and the few people it writes to, and repeaters have their own table
// (MeshCoreRepeaterNames.h), so 16 are enough.
#define MESHCORE_NODES_MAX 16
#elif HAS_SCREEN
#define MESHCORE_NODES_MAX 30
#else
#define MESHCORE_NODES_MAX 60
#endif
#elif MESHTASTIC_MEM_CLASS == MEM_CLASS_MEDIUM
#define MESHCORE_NODES_MAX 200
#else
#define MESHCORE_NODES_MAX 350
#endif
#endif

/**
 * A MeshCore node learned from its signed ADVERT: MeshCore's ContactInfo, minus what we do not use. Every default is zero,
 * so a table of them lands in .bss instead of costing its size in flash as initialised data.
 */
struct MeshCoreNode {
    static constexpr size_t NAME_LEN = 32;        // MeshCore's ContactInfo.name
    static constexpr size_t MAX_PATH_HOPS = 16;   // MeshCore allows 64; real routes stay well below 16
    static constexpr uint8_t PATH_UNKNOWN = 0xFF; // MeshCore's out_path_len for "no route yet", as saved

    enum Type : uint8_t { CHAT = 1, REPEATER = 2, ROOM = 3, SENSOR = 4 }; // MeshCore ADV_TYPE_*
    /// IN_NODE_DB is RAM only: the node DB copy has been seen since this node was loaded or last evicted from it.
    enum Flag : uint8_t { FAVORITE = 1 << 0, HAD_DM = 1 << 1, HAS_OUT_PATH = 1 << 2, IN_NODE_DB = 1 << 3 };
    /// What a saved record may carry: a bit an earlier build used and this one dropped is cleared on load, not kept for good.
    static constexpr uint8_t KNOWN_FLAGS = FAVORITE | HAD_DM | HAS_OUT_PATH;

    uint8_t pub[32] = {};
    char name[NAME_LEN] = {};
    uint8_t type = 0;
    uint8_t flags = 0;
    uint8_t outPathLen = 0;  // MeshCore's out_path_len byte (hash size - 1 in the top bits, hops below), with HAS_OUT_PATH
    uint8_t hopsPlusOne = 0; // hops heard over RF, plus one: 0 keeps "unknown" the all-zero default (see hops())
    uint8_t outPath[MAX_PATH_HOPS] = {};
    uint32_t lastAdvert = 0; // the advert timestamp, by THEIR clock
    uint32_t lastMod = 0;    // recency stamp, by our clock; 0 marks a free slot
    uint32_t lastDm = 0;     // recency stamp of the last direct message either way
    int32_t latitudeMicro = 0, longitudeMicro = 0;
    uint32_t nodeNum = 0;
    float snr = 0.0f;
    int32_t rssi = 0;
    uint32_t lastHeard = 0; // epoch seconds when last heard over RF

    static constexpr uint8_t HOPS_UNKNOWN = 0xFF;
    /// Hops the last advert travelled: 0 is a direct RF neighbour, HOPS_UNKNOWN means never heard over RF.
    uint8_t hops() const { return hopsPlusOne ? hopsPlusOne - 1 : HOPS_UNKNOWN; }
    void setHops(uint8_t h) { hopsPlusOne = (h == HOPS_UNKNOWN) ? 0 : h + 1; }

    bool isFavorite() const { return flags & FAVORITE; }
    bool hadDm() const { return flags & HAD_DM; }
    /// Favourites and peers we have messaged are what the user cares about: the last to be evicted, the first saved.
    bool isKept() const { return flags & (FAVORITE | HAD_DM); }
    bool hasOutPath() const { return flags & HAS_OUT_PATH; }

    /// Bytes a route with this out_path_len byte names.
    static constexpr size_t outPathBytes(uint8_t pathLenByte) { return (size_t)(pathLenByte & 63) * ((pathLenByte >> 6) + 1); }
    /// A route this record can hold: a real hash size (1-3 bytes) and no more bytes than outPath has.
    static constexpr bool storableOutPath(uint8_t pathLenByte)
    {
        return (pathLenByte >> 6) < 3 && outPathBytes(pathLenByte) <= MAX_PATH_HOPS;
    }
    /// Hops of the stored route.
    uint8_t outPathHops() const { return outPathLen & 63; }
    /// Learn the route to this node (MeshCore's out_path). False, with the route forgotten, when it does not fit.
    bool setOutPath(const uint8_t *path, uint8_t pathLenByte)
    {
        if (!storableOutPath(pathLenByte)) {
            clearOutPath();
            return false;
        }
        memset(outPath, 0, sizeof(outPath));
        memcpy(outPath, path, outPathBytes(pathLenByte));
        outPathLen = pathLenByte;
        flags |= HAS_OUT_PATH;
        return true;
    }
    /// MeshCore's resetPathTo(): back to flooding.
    void clearOutPath()
    {
        flags &= (uint8_t)~HAS_OUT_PATH;
        outPathLen = 0;
    }

    void setName(const char *s)
    {
        const size_t len = s ? utf8PrefixLen(s, NAME_LEN - 1) : 0;
        if (len)
            memcpy(name, s, len);
        memset(&name[len], 0, NAME_LEN - len);
    }
};

/**
 * Every MeshCore node we know, in RAM, kept apart from the Meshtastic node database so MeshCore traffic never takes a
 * Meshtastic slot. A full table gives up its oldest entry, sparing favourites and peers we have messaged while it can.
 */
template <size_t N> class MeshCoreNodeStore
{
  public:
    /// Node number standing in for a MeshCore name: 'M' in the top byte, 24 bits hashed from the name. A contact and
    /// the sender of a channel text with the same name share it, so the client shows one node, not two.
    static uint32_t nodeNumForName(const char *name)
    {
        uint32_t h = 2166136261u; // FNV-1a
        for (const char *p = name; p && *p; p++)
            h = (h ^ (uint8_t)*p) * 16777619u;
        return meshCoreNodeNum(h ^ (h >> 24));
    }

    /// Node number for a node known by its key alone (a repeater): hashed from the public key.
    static uint32_t nodeNumForKey(const uint8_t pub[32])
    {
        uint32_t h = 2166136261u; // FNV-1a
        for (size_t i = 0; i < 32; i++)
            h = (h ^ pub[i]) * 16777619u;
        return meshCoreNodeNum(h ^ (h >> 24));
    }

    /// Give n the wanted node number, moved on while another node owns it or it is reserved.
    void assignNodeNum(MeshCoreNode *n, uint32_t wanted, uint32_t reserved)
    {
        n->nodeNum = 0; // so n does not collide with itself
        uint32_t num = wanted;
        while (findByNodeNum(num) || num == reserved)
            num = meshCoreNodeNum(num + 1);
        n->nodeNum = num;
        revision++;
    }

    /// The node with this key, created if new. Refreshes its recency either way.
    MeshCoreNode *upsert(const uint8_t pub[32])
    {
        MeshCoreNode *n = find(pub);
        if (!n) {
            n = &entries[victim()];
            *n = MeshCoreNode();
            memcpy(n->pub, pub, 32);
        }
        touch(n);
        return n;
    }

    /// The first free slot, or -1 when the table is full. Never picks an occupied one, unlike victim().
    int freeSlot() const
    {
        for (size_t i = 0; i < N; i++)
            if (!entries[i].lastMod)
                return (int)i;
        return -1;
    }

    /**
     * The node with this key, created only when the table has a free slot. A full table leaves the contact store
     * untouched and returns null: a discovery scan must not evict a node the operator saved or talked to. A node
     * that already exists is returned as it is, recency included: answering a scan says nothing about the operator
     * having talked to it, so it must not climb above the contacts that were.
     */
    MeshCoreNode *upsertIfRoom(const uint8_t pub[32])
    {
        MeshCoreNode *n = find(pub);
        if (!n) {
            const int slot = freeSlot();
            if (slot < 0)
                return nullptr;
            n = &entries[(size_t)slot];
            *n = MeshCoreNode();
            memcpy(n->pub, pub, 32);
            touch(n);
        }
        return n;
    }

    MeshCoreNode *find(const uint8_t pub[32]) { return const_cast<MeshCoreNode *>(findEntry(pub)); }
    const MeshCoreNode *find(const uint8_t pub[32]) const { return findEntry(pub); }

    MeshCoreNode *findByNodeNum(uint32_t nodeNum)
    {
        for (auto &e : entries)
            if (e.lastMod && e.nodeNum == nodeNum)
                return &e;
        return nullptr;
    }
    const MeshCoreNode *findByNodeNum(uint32_t nodeNum) const
    {
        for (const auto &e : entries)
            if (e.lastMod && e.nodeNum == nodeNum)
                return &e;
        return nullptr;
    }

    /// The node of this type with exactly this name, or null when none or several have it (a name alone cannot pick).
    MeshCoreNode *findUniqueByName(const char *name, uint8_t type)
    {
        MeshCoreNode *found = nullptr;
        for (auto &e : entries) {
            if (!e.lastMod || e.type != type || strcmp(e.name, name) != 0)
                continue;
            if (found)
                return nullptr;
            found = &e;
        }
        return found;
    }

    /// Nodes whose public key starts with prefix (MeshCore hashes collide, so there can be several). Returns how many
    /// match; up to max are written to out.
    size_t findByPrefix(const uint8_t *prefix, uint8_t size, MeshCoreNode **out, size_t max)
    {
        return collectByPrefix(entries, prefix, size, out, max);
    }
    size_t findByPrefix(const uint8_t *prefix, uint8_t size, const MeshCoreNode **out, size_t max) const
    {
        return collectByPrefix(entries, prefix, size, out, max);
    }

    void touch(MeshCoreNode *n)
    {
        n->lastMod = ++clock;
        revision++;
    }

    void noteDirectMessage(MeshCoreNode *n)
    {
        n->flags |= MeshCoreNode::HAD_DM;
        n->lastDm = ++clock;
        revision++;
    }

    void setFavorite(MeshCoreNode *n, bool on)
    {
        if (n->isFavorite() == on)
            return;
        if (on)
            n->flags |= MeshCoreNode::FAVORITE;
        else
            n->flags &= ~MeshCoreNode::FAVORITE;
        revision++;
    }

    bool remove(const uint8_t pub[32])
    {
        MeshCoreNode *n = find(pub);
        if (!n)
            return false;
        *n = MeshCoreNode();
        revision++;
        return true;
    }

    /// Moves on with every change made through this class: equal values mean nothing was added, removed, touched,
    /// renumbered or starred in between. A field written straight through a node pointer does not move it.
    uint32_t getRevision() const { return revision; }

    static constexpr size_t capacity() { return N; }

    /// The node in slot i, or null for a free slot: a stable order to walk the table in several steps.
    const MeshCoreNode *at(size_t i) const { return i < N && entries[i].lastMod ? &entries[i] : nullptr; }

    size_t count() const
    {
        size_t n = 0;
        for (const auto &e : entries)
            if (e.lastMod)
                n++;
        return n;
    }

    /// The nodes worth saving, best first: favourites, then peers we have messaged, then the rest, newest first
    /// within each. Returns how many were written to out.
    size_t pickForSaving(const MeshCoreNode **out, size_t max) const
    {
        size_t picked = 0;
        for (; picked < max; picked++) {
            const MeshCoreNode *best = nullptr;
            for (const auto &e : entries)
                if (e.lastMod && !contains(out, picked, &e) && (!best || savesBefore(e, *best)))
                    best = &e;
            if (!best)
                break;
            out[picked] = best;
        }
        return picked;
    }

    template <typename F> void forEach(F fn)
    {
        for (auto &e : entries)
            if (e.lastMod)
                fn(e);
    }

    template <typename F> void forEach(F fn) const
    {
        for (const auto &e : entries)
            if (e.lastMod)
                fn(e);
    }

  private:
    MeshCoreNode entries[N];

    const MeshCoreNode *findEntry(const uint8_t pub[32]) const
    {
        for (const auto &e : entries)
            if (e.lastMod && memcmp(e.pub, pub, 32) == 0)
                return &e;
        return nullptr;
    }

    template <typename Entries, typename Out>
    static size_t collectByPrefix(Entries &all, const uint8_t *prefix, uint8_t size, Out **out, size_t max)
    {
        size_t total = 0;
        for (auto &e : all) {
            if (!e.lastMod || memcmp(e.pub, prefix, size) != 0)
                continue;
            if (total < max && out)
                out[total] = &e;
            total++;
        }
        return total;
    }
    uint32_t clock = 0;
    uint32_t revision = 0;

    /// A free slot, else the oldest node not kept, else the oldest of all.
    size_t victim() const
    {
        size_t oldest = N, oldestUnkept = N;
        for (size_t i = 0; i < N; i++) {
            const MeshCoreNode &e = entries[i];
            if (!e.lastMod)
                return i;
            if (oldest == N || e.lastMod < entries[oldest].lastMod)
                oldest = i;
            if (!e.isKept() && (oldestUnkept == N || e.lastMod < entries[oldestUnkept].lastMod))
                oldestUnkept = i;
        }
        return oldestUnkept != N ? oldestUnkept : oldest;
    }

    static uint8_t saveRank(const MeshCoreNode &n) { return n.isFavorite() ? 0 : n.hadDm() ? 1 : 2; }

    /// Peers we have messaged rank by the conversation, not by how recently they last advertised.
    static uint32_t recency(const MeshCoreNode &n) { return saveRank(n) == 1 ? n.lastDm : n.lastMod; }

    static bool savesBefore(const MeshCoreNode &a, const MeshCoreNode &b)
    {
        if (saveRank(a) != saveRank(b))
            return saveRank(a) < saveRank(b);
        return recency(a) > recency(b);
    }

    static bool contains(const MeshCoreNode **list, size_t n, const MeshCoreNode *x)
    {
        for (size_t i = 0; i < n; i++)
            if (list[i] == x)
                return true;
        return false;
    }
};
