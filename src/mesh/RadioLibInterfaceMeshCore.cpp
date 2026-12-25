// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
// MeshCore side of RadioLibInterface: raw frame TX, the relay and ADVERT schedule, the repeater identity and the
// companion bridge. Kept out of RadioLibInterface.cpp so that file stays close to the jentastic upstream and a merge of
// origin/main does not collide with this code. The hooks that call into it remain in RadioLibInterface.cpp.
#include "ContentionStats.h"
#include "MeshCoreProtocol.h"
#include "MeshTypes.h"
#include "NodeDB.h"
#include "PowerMon.h"
#include "RadioLibInterface.h"
#include "RadioTxHook.h"
#include "SPILock.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "configuration.h"
#include "error.h"
#include "main.h"
#include "mesh-pb-constants.h"
#include "modules/NexusModule.h"
#include <math.h>
#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
#include "FSCommon.h"
#include "HardwareRNG.h"
#include "MeshCoreRepeater.h"
#if MESHTASTIC_ENABLE_MESHCORE_COMPANION
#include "MeshCoreCompanion.h"
#endif
#include "NodeDB.h"
#include "Router.h"
#include "SafeFile.h"
#include "gps/RTC.h"
#endif
#include <pb_decode.h>
#include <pb_encode.h>

bool RadioLibInterface::sendRawFrame(const uint8_t *bytes, size_t len)
{
    // Must not collide with the normal packet TX path or an in-flight raw frame. Listen-before-talk
    // is the caller's job (see maybeSendMeshCoreFrame), which leaves the radio in standby.
    if (len == 0 || len > sizeof(rawTxBuf) || isSending()) {
        LOG_WARN("sendRawFrame rejected (len=%u sending=%d)", (unsigned)len, isSending());
        return false;
    }
    // Without a region there is no legal frequency or power: RadioLibInterface::send() refuses it too.
    if (disabled || !config.lora.tx_enabled || config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET) {
        LOG_WARN("sendRawFrame - tx disabled or region unset");
        return false;
    }

    memcpy(rawTxBuf, bytes, len);
    rawTxLen = len;

    // As startSend(): the TX ends any CAD handoff wait and the held preamble the scan just judged clear.
    cadHandoffRxStart = 0;
    preambleHoldStart = 0;
    preambleHoldHeaderSeen = false;

    // Drive the radio into TX. startTransmit() arms the TX-done IRQ which
    // handleTransmitInterrupt() will route to completeRawSend(). rawSending is set before
    // configHardwareForSend() so drivers can pick the MeshCore sync word for this frame.
    rawSending = true;
    int16_t res = configHardwareForSend();
    if (res == RADIOLIB_ERR_NONE)
        res = startTransmitChecked(rawTxBuf, rawTxLen);
    if (res != RADIOLIB_ERR_NONE) {
        LOG_ERROR("sendRawFrame TX failed, error=%d", res);
        rawSending = false;
        rawTxLen = 0;
        powerMon->clearState(meshtastic_PowerMon_State_Lora_TXOn);
        return false; // scanAndSendMeshCoreFrame owns the return to RX
    }
    // As in startSend(), arm only once startTransmit has cleared stale IRQ flags.
    enableInterrupt(isrTxLevel0);
    // unset-sentinel-ok: busyTx/rawSending is the armed flag, so 0 is a legal stamp
    lastTxStart = Time::getMillis();
    return true;
}

bool RadioLibInterface::meshCoreTxPossible()
{
    // In transparent mode the client owns the air: nothing generated on-device goes out.
    if (disabled || !config.lora.tx_enabled || config.lora.transparent_mode ||
        config.lora.region == meshtastic_Config_LoRaConfig_RegionCode_UNSET)
        return false;
    // MeshCore is LoRa with its own sync word: not on the alternate modem (FSK/FLRC), and only on chips whose driver
    // sets that sync word for a raw frame.
    return !altModemActive() && meshCoreTxSupported();
}

bool RadioLibInterface::meshCoreWithinDutyCycle()
{
    // Same duty-cycle guard as Router::send: a foreign-protocol frame must not push us over the regional limit.
    const float effectiveDutyCycle = getEffectiveDutyCycle();
    return config.lora.override_duty_cycle || effectiveDutyCycle >= 100 || airTime->utilizationTXPercent() <= effectiveDutyCycle;
}

bool RadioLibInterface::meshCoreTxAllowed()
{
    return meshCoreTxPossible() && meshCoreWithinDutyCycle();
}

bool RadioLibInterface::queueMeshCoreFrame(const uint8_t *bytes, size_t len, uint32_t delayMs)
{
#if MESHTASTIC_ENABLE_MESHCORE_COMPANION
    if (!bytes || len == 0 || len > MeshCoreRepeater::MAX_FRAME_LEN)
        return false;

    if (!meshCoreTxAllowed()) {
        LOG_WARN("MeshCore TX refused: tx disabled or duty cycle exceeded");
        return false;
    }

    // Our own text outranks every queued flood (it evicts the worst one when the queue is full) but never evicts
    // another frame of ours (advert, discover reply) or routed traffic.
    if (!meshCoreRepeater.queueOwnFrame(bytes, len, delayMs)) {
        LOG_WARN("MeshCore TX refused: the relay queue holds only own and routed frames");
        return false;
    }

    meshCoreCompanion.noteTransmitted(bytes, len);
    meshCoreCompanion.txSent++;
    wakeMeshCoreRelay();
    return true;
#else
    (void)bytes;
    (void)len;
    (void)delayMs;
    return false;
#endif
}

void RadioLibInterface::completeRawSend()
{
    rawSending = false;
    uint32_t xmitMsec = getPacketTime(rawTxLen, false);
    airTime->logAirtime(TX_LOG, xmitMsec);
#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
    meshCoreRepeater.txAirtimeMs += xmitMsec;
#endif
    // txGood feeds the Meshtastic num_packets_tx telemetry: MeshCore frames are counted by meshCoreRepeater/Companion.
    rawTxLen = 0;
}

#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
static constexpr size_t MESHCORE_SEED_LEN = 32;
static constexpr uint32_t MESHCORE_IDENTITY_LOAD_MS = 5 * 1000; // identity ready early: discovery needs it
// Flood adverts only, which reach the direct neighbours too: the first a few minutes after boot so the node shows up
// without waiting, then every advert period (12 hours unless Nexus changed it). A flood is re-sent by every node, so it
// must stay rare.
static constexpr uint32_t MESHCORE_FLOOD_ADVERT_FIRST_MS = 3 * 60 * 1000;
static constexpr uint32_t MESHCORE_MS_PER_HOUR = 60UL * 60 * 1000;
// A flood asked for by Nexus goes out at once; a request closer than this to the last one is refused, so a loop of
// requests cannot flood the mesh.
static constexpr uint32_t MESHCORE_ADVERT_NOW_MIN_MS = 10UL * 60 * 1000;
// A node that relays while announcing itself as a chat node also floods a repeater-typed ADVERT signed with its relay
// alias: MeshCore applications only name a path hop from a contact held as a repeater, so without it the hop we append
// shows as an unknown repeater. It rides the same slot as the main flood, one own frame at a time, so the cost is one
// extra flood per interval.
static const char MESHCORE_ALIAS_SUFFIX[] = " (rep)";
// The alias flood bypasses the 12 h deadline while it is pending, so a queue that keeps refusing it must give up.
static constexpr uint8_t MESHCORE_ALIAS_ADVERT_MAX_ATTEMPTS = 3;
static constexpr uint32_t MESHCORE_ADVERT_RETRY_MS = 60 * 1000;           // no identity / no valid time / queue full
static constexpr uint32_t MESHCORE_ADVERT_NUDGE_MS = 1000;                // radio busy: ask again
static constexpr uint32_t MESHCORE_SERVICE_MS = 5 * 1000;                 // longest wait between housekeeping steps
static constexpr uint32_t MESHCORE_CONTACTS_SAVE_MIN_MS = 60 * 60 * 1000; // flash wear: at most one save per hour
// Repeater names change all the time (every advert heard from a new one) and are relearned from the next advert, so they only
// earn a flash write now and then. The file is rewritten whole, contacts included, whichever of the two asked for it.
static constexpr uint32_t MESHCORE_REPEATERS_SAVE_MIN_MS = 3 * 60 * 60 * 1000; // at most one save per 3 hours for them
// Marks and favourite stars need not follow the node DB within seconds; the sync costs a lookup per stored node.
static constexpr uint32_t MESHCORE_NODEDB_SYNC_MS = 60 * 1000;
static_assert(MESHCORE_CONTACTS_SAVE_MIN_MS <= MESHCORE_REPEATERS_SAVE_MIN_MS, "the save gate waits for the shorter");
static constexpr uint32_t MESHCORE_TX_POLL_MS = 100; // a raw frame is on air: look again for a lost TX-done

/** Runs RadioLibInterface::meshCoreAdvertTick() on its own schedule. */
class MeshCoreAdvertThread : public concurrency::OSThread
{
  public:
    explicit MeshCoreAdvertThread(RadioLibInterface *radio) : OSThread("MeshCoreAdvert", MESHCORE_IDENTITY_LOAD_MS), radio(radio)
    {
    }

  protected:
    int32_t runOnce() override { return radio->meshCoreServiceTick(); }

  private:
    RadioLibInterface *radio;
};

// The settings file is the whole MeshCoreConfig image. A missing or unreadable file reads as false and changes nothing.
static const char *meshCoreConfigPath = "/prefs/meshcore_config.bin";

/// The MeshCore settings a build bakes in, over whatever c holds. A value outside the range the commands accept is
/// ignored (0 = built-in).
static void applyFactoryUserPrefs(MeshCoreConfig &c)
{
    (void)c; // a build without USERPREFS bakes nothing in
#ifdef USERPREFS_MESHCORE_RELAY_MODE
    c.relay = (MeshCoreConfig::RelayMode)USERPREFS_MESHCORE_RELAY_MODE;
#endif
#ifdef USERPREFS_MESHCORE_ADVERT_HOURS
    c.advertHours = USERPREFS_MESHCORE_ADVERT_HOURS;
#endif
#ifdef USERPREFS_MESHCORE_PATH_HASH_SIZE
    if (MeshCoreConfig::validPathHashSize(USERPREFS_MESHCORE_PATH_HASH_SIZE))
        c.pathHashSize = USERPREFS_MESHCORE_PATH_HASH_SIZE;
#endif
#ifdef USERPREFS_MESHCORE_FLOOD_MAX
    if (MeshCoreConfig::validFloodMax(USERPREFS_MESHCORE_FLOOD_MAX))
        c.floodMax = USERPREFS_MESHCORE_FLOOD_MAX;
#endif
#ifdef USERPREFS_MESHCORE_FLOOD_MAX_UNSCOPED
    if (MeshCoreConfig::validFloodMax(USERPREFS_MESHCORE_FLOOD_MAX_UNSCOPED))
        c.floodMaxUnscoped = USERPREFS_MESHCORE_FLOOD_MAX_UNSCOPED;
#endif
#ifdef USERPREFS_MESHCORE_FLOOD_MAX_ADVERT
    if (MeshCoreConfig::validFloodMax(USERPREFS_MESHCORE_FLOOD_MAX_ADVERT))
        c.floodMaxAdvert = USERPREFS_MESHCORE_FLOOD_MAX_ADVERT;
#endif
}

enum class MeshCoreConfigFile : uint8_t { Missing, Valid, Unreadable };

static MeshCoreConfigFile loadMeshCoreConfigImage(MeshCoreConfig *out)
{
#ifdef FSCom
    uint8_t image[MeshCoreConfig::IMAGE_LEN];
    size_t n = 0;
    {
        concurrency::LockGuard g(spiLock);
        auto f = FSCom.open(meshCoreConfigPath, FILE_O_READ);
        if (!f)
            return FSCom.exists(meshCoreConfigPath) ? MeshCoreConfigFile::Unreadable : MeshCoreConfigFile::Missing;
        n = f.size() <= sizeof(image) ? f.read(image, f.size()) : 0;
        f.close();
    }
    return MeshCoreConfig::decode(image, n, out) ? MeshCoreConfigFile::Valid : MeshCoreConfigFile::Unreadable;
#else
    (void)out;
    return MeshCoreConfigFile::Missing;
#endif
}

static bool saveMeshCoreConfigImage(const MeshCoreConfig &settings)
{
#ifdef FSCom
    uint8_t image[MeshCoreConfig::IMAGE_LEN];
    const size_t len = MeshCoreConfig::encode(settings, image, sizeof(image));
    if (len == 0)
        return false;
    // SafeFile: atomic replace under spiLock. A bare FILE_O_WRITE appends on nRF52 LittleFS.
    SafeFile out(meshCoreConfigPath, true);
    out.write(image, len);
    return out.close();
#else
    (void)settings;
    return false;
#endif
}

static const char *meshCoreRegionsPath = "/prefs/meshcore_regions.bin";

#if defined(USERPREFS_MESHCORE_REGIONS_DEF) && defined(MTC_BUILDER_PREFS)
static bool meshCoreFileExists(const char *path)
{
#ifdef FSCom
    concurrency::LockGuard g(spiLock);
    return FSCom.exists(path);
#else
    (void)path;
    return false;
#endif
}
#endif

static bool loadMeshCoreRegionsData(MeshCoreRegionMap &map)
{
#ifdef FSCom
    uint8_t image[MeshCoreRegionMap::SERIALIZED_MAX_LEN];
    size_t n = 0;
    {
        concurrency::LockGuard g(spiLock);
        auto f = FSCom.open(meshCoreRegionsPath, FILE_O_READ);
        if (!f)
            return false;
        n = f.size() <= sizeof(image) ? f.read(image, f.size()) : 0;
        f.close();
    }
    return map.decode(image, n);
#else
    (void)map;
    return false;
#endif
}

static bool saveMeshCoreRegionsData(const MeshCoreRegionMap &map)
{
#ifdef FSCom
    uint8_t image[MeshCoreRegionMap::SERIALIZED_MAX_LEN];
    size_t len = map.encode(image, sizeof(image));
    if (len == 0)
        return false;
    SafeFile out(meshCoreRegionsPath, true);
    out.write(image, len);
    return out.close();
#else
    (void)map;
    return false;
#endif
}

/**
 * The repeater's MeshCore identity seed, kept in flash so the node keeps the same MeshCore key across reboots.
 * Created from the hardware RNG on first use; never created from a weak source.
 */
static bool meshCoreSeedCreated = false; // the radio lent its noise to a new seed, which leaves it in standby

static const char *meshCoreIdentityPath = "/prefs/meshcore_identity.bin";

static bool saveMeshCoreSeed(const uint8_t seed[MESHCORE_SEED_LEN])
{
#ifdef FSCom
    // SafeFile: atomic replace under spiLock. A bare FILE_O_WRITE appends on nRF52 LittleFS.
    SafeFile out(meshCoreIdentityPath, true);
    out.write(seed, MESHCORE_SEED_LEN);
    if (out.close())
        return true;
    LOG_ERROR("MeshCore identity: could not save %s, the key will change on reboot", meshCoreIdentityPath);
    return false;
#else
    (void)seed;
    return true;
#endif
}

static bool loadOrCreateMeshCoreSeed(uint8_t seed[MESHCORE_SEED_LEN], bool forceNew)
{
#ifdef FSCom
    const char *path = meshCoreIdentityPath;
    if (!forceNew) {
        concurrency::LockGuard g(spiLock);
        auto f = FSCom.open(path, FILE_O_READ);
        if (f) {
            const bool sizeOk = f.size() == MESHCORE_SEED_LEN;
            bool ok = sizeOk && f.read(seed, MESHCORE_SEED_LEN) == MESHCORE_SEED_LEN;
            if (sizeOk && !ok) { // a full-size file that read short: try once more before doubting it
                f.seek(0);
                ok = f.read(seed, MESHCORE_SEED_LEN) == MESHCORE_SEED_LEN;
            }
            f.close();
            if (ok)
                return true;
            if (sizeOk) {
                // Never replace a well-formed key because of a read error: the node would change identity for good.
                LOG_ERROR("MeshCore identity: could not read %s, keeping it", path);
                return false;
            }
            LOG_WARN("MeshCore identity: %s is corrupt, creating a new key", path);
        } else if (FSCom.exists(path)) {
            LOG_ERROR("MeshCore identity: could not open %s, keeping it", path);
            return false;
        }
    }
#endif
    meshCoreSeedCreated = true;
    if (!HardwareRNG::fill(seed, MESHCORE_SEED_LEN, true)) {
        LOG_ERROR("MeshCore identity: no hardware entropy, not creating a key");
        return false;
    }
    saveMeshCoreSeed(seed);
    LOG_INFO("MeshCore identity created");
    return true;
}

bool RadioLibInterface::resaveMeshCoreIdentity()
{
    return !meshCoreRepeater.hasIdentity() || saveMeshCoreSeed(meshCoreRepeater.getIdentitySeed());
}

#if MESHTASTIC_ENABLE_MESHCORE_COMPANION
static const char *meshCoreContactsPath = "/prefs/meshcore_contacts.bin";

/// Read the repeater names that follow the contacts, one record at a time. Returns how many were restored.
template <typename File> static size_t readRepeaterTail(File &f, uint8_t version)
{
    MeshCoreNodeFile::RepeaterTail tail = MeshCoreNodeFile::TAIL_V3;
    uint8_t count = 0;
    if (version == MeshCoreNodeFile::VERSION) {
        uint8_t head[2];
        if (f.read(head, sizeof(head)) != sizeof(head))
            return 0;
        count = head[0];
        tail = {head[1], true};
    } else if (version == MeshCoreNodeFile::TAIL_V3_VERSION) {
        if (f.read(&count, 1) != 1)
            return 0;
        tail = MeshCoreNodeFile::TAIL_V3;
    } else {
        return 0;
    }
    if (tail.nameLen == 0 || tail.nameLen > MeshCoreNodeFile::REPEATER_NAME_LEN_MAX)
        return 0;
    uint8_t record[MeshCoreNodeFile::REPEATER_RECORD_MAX];
    const size_t recordLen = tail.recordLen();
    size_t restored = 0;
    for (uint8_t i = 0; i < count && f.read(record, recordLen) == recordLen; i++)
        if (meshCoreCompanion.restoreRepeater(record, tail))
            restored++;
    return restored;
}

static void loadMeshCoreContacts()
{
#ifdef FSCom
    // The contacts image is read whole and the repeater names after it one record at a time: the loop stack of a small board
    // has no room for a table's worth of them.
    uint8_t image[MeshCoreNodeFile::IMAGE_MAX];
    size_t n = 0;
    size_t used = 0;
    size_t repeatersLoaded = 0;
    {
        concurrency::LockGuard g(spiLock);
        auto f = FSCom.open(meshCoreContactsPath, FILE_O_READ);
        if (!f)
            return;
        const size_t fileSize = f.size();
        n = f.read(image, fileSize < sizeof(image) ? fileSize : sizeof(image));
        used = MeshCoreNodeFile::imageLength(image, n);
        if (used && used < fileSize && f.seek(used))
            repeatersLoaded = readRepeaterTail(f, image[3]);
        f.close();
    }
    const size_t loaded = meshCoreCompanion.importContacts(image, used);
    LOG_INFO("MeshCore nodes: %u contacts and %u repeaters restored from flash", (unsigned)loaded, (unsigned)repeatersLoaded);
#endif
}

// False when the file was not replaced, so the caller keeps the old fingerprints and tries again at the next window.
static bool saveMeshCoreContacts()
{
#ifdef FSCom
    // The repeater walk below holds pointers into the table: no other task may rewrite it until the file is closed. Saves
    // are hours apart, so holding the lock across the flash write costs little.
    concurrency::RecursiveLockGuard storeGuard(meshCoreCompanion.storeLock());
    uint8_t image[MeshCoreNodeFile::IMAGE_MAX];
    const size_t n = meshCoreCompanion.exportContacts(image, sizeof(image));
    if (n == 0)
        return true;                          // nothing worth keeping, nothing to retry
    SafeFile out(meshCoreContactsPath, true); // atomic replace
    out.write(image, n);

    // The repeater names, oldest first so that reading them back in order leaves the newest the most recent, a few records
    // at a time.
    const MeshCoreCompanion::RepeaterTable &names = meshCoreCompanion.repeaterNames();
    const size_t total =
        names.count() < MeshCoreNodeFile::REPEATERS_SAVED_MAX ? names.count() : MeshCoreNodeFile::REPEATERS_SAVED_MAX;
    const uint8_t head[2] = {(uint8_t)total, (uint8_t)MeshCoreNodeFile::TAIL_CURRENT.nameLen};
    out.write(head, sizeof(head));
    constexpr size_t RECORD_LEN = MeshCoreNodeFile::TAIL_CURRENT.recordLen();
    constexpr size_t BATCH = 4;
    uint8_t batch[BATCH * RECORD_LEN];
    size_t inBatch = 0;
    // The oldest one kept is found once; from there each newer one is a single pass, not a rank search per record.
    const MeshCoreRepeaterName *e = total ? names.nthNewest(total - 1) : nullptr;
    for (size_t written = 0; e && written < total; e = names.nextNewer(e->heard)) {
        MeshCoreNodeFile::writeRepeaterRecord(&batch[inBatch++ * RECORD_LEN], *e);
        written++;
        if (inBatch == BATCH || written == total) {
            out.write(batch, inBatch * RECORD_LEN);
            inBatch = 0;
        }
    }
    if (!out.close()) {
        LOG_WARN("MeshCore contacts: could not save %s", meshCoreContactsPath);
        return false;
    }
#endif
    return true;
}
#endif

size_t RadioLibInterface::formatContentionStats(char *buf, size_t len)
{
    ContentionStats s;
    s.mtRxGood = rxGood;
    s.mtRxBad = rxBad;
    s.mtTxGood = txGood;
    s.mtCadBusy = meshtasticCadBusy;
    s.mtTxAirtimeMs = meshtasticTxAirtimeMs;
    s.mtRxAirtimeMs = meshtasticRxAirtimeMs;
    s.mcSeen = meshCoreRepeater.rxSeen;
    s.mcDup = meshCoreRepeater.rxDup;
    s.mcRelayed = meshCoreRepeater.txRelayed;
    s.mcDropped = meshCoreRepeater.txDropped;
    s.mcDeferChannel = meshCoreRepeater.deferChannel;
    s.mcDeferRadio = meshCoreRepeater.deferRadio;
    s.mcTxAirtimeMs = meshCoreRepeater.txAirtimeMs;
    s.mcRxAirtimeMs = meshCoreRepeater.rxAirtimeMs;
    s.channelUtilPercent = airTime->channelUtilizationPercent();
    s.txUtilPercent = airTime->utilizationTXPercent();
    return ::formatContentionStats(buf, len, s);
}

uint32_t RadioLibInterface::meshCoreServiceTick()
{
    ensureMeshCoreConfigLoaded();
    applyStaleMeshCoreSync();
    uint32_t next = meshCoreAdvertTick();
    const uint32_t cadNext = meshCoreCadTick();
    if (cadNext < next)
        next = cadNext;
    meshCoreRepeater.serviceNeighbors();
#if MESHTASTIC_ENABLE_MESHCORE_COMPANION
    if (meshCoreRepeater.hasIdentity() && !meshCoreCompanion.hasIdentity()) {
        meshCoreCompanion.setIdentity(meshCoreRepeater.getIdentitySeed(), meshCoreRepeater.getIdentityPub());
    }
    if (meshCoreRepeater.hasAliasIdentity())
        meshCoreCompanion.setRelayAliasPub(meshCoreRepeater.getAliasPub());
    if (meshCoreCompanion.hasIdentity() && !meshCoreContactsLoaded) {
        meshCoreContactsLoaded = true;
        loadMeshCoreContacts();
        meshCoreContactsFingerprint = meshCoreCompanion.contactsFingerprint();
        meshCoreRepeatersFingerprint = meshCoreCompanion.repeatersFingerprint();
        meshCoreStoreRevisionSeen = meshCoreCompanion.storeRevision();
        lastMeshCoreContactsSaveMs = millis();
    }

    const uint32_t dmNext = meshCoreCompanion.service();
    if (dmNext < next)
        next = dmNext;

    if (meshCoreContactsLoaded && Throttle::hasElapsed(lastMeshCoreNodeDbSyncMs, MESHCORE_NODEDB_SYNC_MS)) {
        meshCoreCompanion.syncWithNodeDB();
        lastMeshCoreNodeDbSyncMs = millis();
    }

    if (meshCoreContactsLoaded)
        saveMeshCoreContactsIfChanged();
#endif
    return next < MESHCORE_SERVICE_MS ? next : MESHCORE_SERVICE_MS;
}

#if MESHTASTIC_ENABLE_MESHCORE_COMPANION
void RadioLibInterface::saveMeshCoreContactsIfChanged()
{
    // Nothing can be saved before the shorter window has run out.
    if (!Throttle::hasElapsed(lastMeshCoreContactsSaveMs, MESHCORE_CONTACTS_SAVE_MIN_MS))
        return;
    // The fingerprints are a pass over every stored node and repeater: computed again only once the store has changed.
    const uint32_t revision = meshCoreCompanion.storeRevision();
    if (revision != meshCoreStoreRevisionSeen) {
        meshCoreStoreRevisionSeen = revision;
        meshCoreContactsChanged = meshCoreCompanion.contactsFingerprint() != meshCoreContactsFingerprint;
        meshCoreRepeatersChanged = meshCoreCompanion.repeatersFingerprint() != meshCoreRepeatersFingerprint;
    }
    // A change to the contacts waits for its window; one to the repeater names alone waits for the longer one.
    const bool due =
        meshCoreContactsChanged ||
        (meshCoreRepeatersChanged && Throttle::hasElapsed(lastMeshCoreContactsSaveMs, MESHCORE_REPEATERS_SAVE_MIN_MS));
    if (!due)
        return;
    // Fingerprinted again at save time: the store may have moved on since, and what is written is what is on flash.
    const uint32_t contacts = meshCoreCompanion.contactsFingerprint();
    const uint32_t repeaters = meshCoreCompanion.repeatersFingerprint();
    if (saveMeshCoreContacts()) {
        meshCoreContactsFingerprint = contacts;
        meshCoreRepeatersFingerprint = repeaters;
        meshCoreContactsChanged = meshCoreRepeatersChanged = false;
        meshCoreStoreRevisionSeen = meshCoreCompanion.storeRevision();
    }
    lastMeshCoreContactsSaveMs = millis();
}
#endif

// The announced MeshCore type follows the Meshtastic role: a router is a repeater, anything else a companion to
// message. A node that relays under a chat identity also needs the alias, so the hop it appends belongs to a repeater
// ADVERT; a repeater-typed identity needs none, and a mute node relays nothing.
void RadioLibInterface::updateMeshCoreRole()
{
    const uint8_t mainType = MeshCoreRepeater::nodeTypeForRole(config.device.role);
    meshCoreRepeater.setNodeType(mainType);
    const bool aliasWasOn = meshCoreRepeater.usesAlias();
    meshCoreRepeater.setAliasEnabled(mainType != MeshCoreRepeater::ADV_TYPE_REPEATER && meshCoreRepeater.canRelay());
    if (!meshCoreRepeater.usesAlias()) {
        meshCoreAliasFloodPending = false;
        meshCoreAliasFloodAttempts = 0;
    } else if (!aliasWasOn && meshCoreFloodAdvertSent) {
        // The alias came on after the flood ADVERT went out and relayed paths already carry its hop: announce it now.
        meshCoreAliasFloodPending = true;
        meshCoreAliasFloodAttempts = 0;
    }
}

void RadioLibInterface::ensureMeshCoreConfigLoaded()
{
    if (meshCoreConfigLoaded)
        return;
    meshCoreConfigLoaded = true;
    reloadMeshCoreConfig();
}

void RadioLibInterface::reloadMeshCoreConfig()
{
    reloadMeshCoreRegions();
    MeshCoreConfig loaded;
    const MeshCoreConfigFile found = loadMeshCoreConfigImage(&loaded);
    if (found != MeshCoreConfigFile::Valid) {
        applyFactoryUserPrefs(meshCoreConfig);
#ifdef MTC_BUILDER_PREFS
        // Stored now, or an update to a firmware built without these settings would lose them.
        if (found == MeshCoreConfigFile::Missing) {
            MeshCoreConfig baked;
            applyFactoryUserPrefs(baked);
            if (!saveMeshCoreConfigImage(baked))
                LOG_WARN("MeshCore config: could not store the build settings");
        }
#endif
#ifdef USERPREFS_MESHCORE_RELAY_MODE
        meshCoreRepeater.setRelayMode(meshCoreConfig.relay);
#endif
#if defined(USERPREFS_MESHCORE_PATH_HASH_SIZE) || defined(USERPREFS_MESHCORE_FLOOD_MAX) ||                                       \
    defined(USERPREFS_MESHCORE_FLOOD_MAX_UNSCOPED) || defined(USERPREFS_MESHCORE_FLOOD_MAX_ADVERT)
        applyMeshCoreConfig();
        LOG_INFO("MeshCore config: no valid %s, factory USERPREFS limits applied", meshCoreConfigPath);
        return;
#endif
        LOG_INFO("MeshCore config: no valid %s, settings unchanged", meshCoreConfigPath);
        return;
    }
    const bool wasMeshCoreFirst = meshCoreConfig.meshCoreSyncFirst();
    meshCoreConfig = loaded;
    applyMeshCoreConfig();
    if (meshCoreConfig.meshCoreSyncFirst() != wasMeshCoreFirst)
        meshCoreSyncStale = true;
    LOG_INFO("MeshCore config: relay %u, advert every %uh, path %u byte(s), flood max %u/%u/%u", (unsigned)meshCoreConfig.relay,
             (unsigned)meshCoreConfig.effectiveAdvertHours(), (unsigned)meshCoreConfig.effectivePathHashSize(),
             (unsigned)meshCoreConfig.effectiveFloodMax(), (unsigned)meshCoreConfig.effectiveFloodMaxUnscoped(),
             (unsigned)meshCoreConfig.effectiveFloodMaxAdvert());
}

void RadioLibInterface::applyMeshCoreConfig()
{
    meshCoreRepeater.setRelayMode(meshCoreConfig.relay);
    MeshCoreRepeater::setOwnPathHashSize(meshCoreConfig.effectivePathHashSize());
    meshCoreRepeater.setFloodLimits(meshCoreConfig.effectiveFloodMax(), meshCoreConfig.effectiveFloodMaxUnscoped(),
                                    meshCoreConfig.effectiveFloodMaxAdvert());
    meshCoreRepeater.setFirewall(meshCoreConfig.dropMask, meshCoreConfig.advertGapMin, meshCoreConfig.hopRatePerMin);
    meshCoreRepeater.channelAccess().setCeilingSecs(meshCoreConfig.effectiveCadCeilingSecs());
    meshCoreRepeater.setTwinGuard(meshCoreConfig.twinGuardEnabled());
    meshCoreCad.configure(meshCoreConfig.cadAutoEnabled(), meshCoreConfig.cadOffset, meshCoreConfig.effectiveCadProbeSecs(),
                          meshCoreConfig.effectiveCadBusycapPct(), meshCoreConfig.cadBase);
}

bool RadioLibInterface::saveMeshCoreConfig()
{
    const bool regionsSaved = saveMeshCoreRegions();
    if (saveMeshCoreConfigImage(meshCoreConfig))
        return regionsSaved;
    LOG_ERROR("MeshCore config: could not save %s", meshCoreConfigPath);
    return false;
}

bool RadioLibInterface::saveMeshCoreRegions()
{
    if (saveMeshCoreRegionsData(meshCoreRepeater.getRegionMap()))
        return true;
    LOG_ERROR("MeshCore regions: could not save %s", meshCoreRegionsPath);
    return false;
}

bool RadioLibInterface::reloadMeshCoreRegions()
{
    if (loadMeshCoreRegionsData(meshCoreRepeater.getRegionMap())) {
        LOG_INFO("MeshCore regions: loaded %d regions", meshCoreRepeater.getRegionMap().getCount());
        return true;
    }
#ifdef USERPREFS_MESHCORE_REGIONS_DEF
    char error[64] = {0};
    if (!meshCoreRepeater.getRegionMap().processDef((const char *)USERPREFS_MESHCORE_REGIONS_DEF, error, sizeof(error)))
        LOG_ERROR("MeshCore regions: the build's definition stopped short after %d regions: %s",
                  meshCoreRepeater.getRegionMap().getCount(), error);
#ifdef USERPREFS_MESHCORE_HOME_REGION
    RegionEntry *home = meshCoreRepeater.getRegionMap().findByNamePrefix((const char *)USERPREFS_MESHCORE_HOME_REGION);
    if (home)
        meshCoreRepeater.getRegionMap().setHomeRegion(home);
#endif
#ifdef USERPREFS_MESHCORE_DEFAULT_REGION
    RegionEntry *def = meshCoreRepeater.getRegionMap().findByNamePrefix((const char *)USERPREFS_MESHCORE_DEFAULT_REGION);
    if (def)
        meshCoreRepeater.getRegionMap().setDefaultRegion(def);
#endif
    LOG_INFO("MeshCore regions: factory defaults installed (%d regions)", meshCoreRepeater.getRegionMap().getCount());
#ifdef MTC_BUILDER_PREFS
    if (!meshCoreFileExists(meshCoreRegionsPath))
        saveMeshCoreRegions();
#endif
    return true;
#endif
    return false;
}

void RadioLibInterface::setMeshCoreRelayMode(MeshCoreConfig::RelayMode mode)
{
    ensureMeshCoreConfigLoaded();
    meshCoreConfig.relay = mode;
    meshCoreRepeater.setRelayMode(mode);
}

void RadioLibInterface::setMeshCoreAdvertHours(uint8_t hours)
{
    ensureMeshCoreConfigLoaded();
    meshCoreConfig.advertHours = hours;
}

MeshCoreConfig RadioLibInterface::currentMeshCoreConfig()
{
    ensureMeshCoreConfigLoaded();
    return meshCoreConfig;
}

void RadioLibInterface::setMeshCoreFirewall(uint8_t dropMask, uint8_t advertGapMin, uint8_t hopRatePerMin)
{
    ensureMeshCoreConfigLoaded();
    meshCoreConfig.dropMask = dropMask;
    meshCoreConfig.advertGapMin = advertGapMin;
    meshCoreConfig.hopRatePerMin = hopRatePerMin;
    meshCoreRepeater.setFirewall(dropMask, advertGapMin, hopRatePerMin);
}

void RadioLibInterface::setMeshCorePathHashSize(uint8_t bytes)
{
    ensureMeshCoreConfigLoaded();
    meshCoreConfig.pathHashSize = bytes;
    applyMeshCoreConfig();
}

void RadioLibInterface::setMeshCoreCadCeiling(uint8_t secs)
{
    ensureMeshCoreConfigLoaded();
    meshCoreConfig.cadCeilingSecs = secs;
    applyMeshCoreConfig(); // read per transmit: applies at once
}

void RadioLibInterface::setMeshCoreTwinGuard(bool on)
{
    ensureMeshCoreConfigLoaded();
    if (on)
        meshCoreConfig.flags &= (uint8_t)~MeshCoreConfig::FLAG_TWIN_GUARD_OFF;
    else
        meshCoreConfig.flags |= MeshCoreConfig::FLAG_TWIN_GUARD_OFF;
    applyMeshCoreConfig(); // read per packet: applies at once
}

void RadioLibInterface::setMeshCoreCadAuto(bool on)
{
    ensureMeshCoreConfigLoaded();
    if (on)
        meshCoreConfig.flags &= (uint8_t)~MeshCoreConfig::FLAG_CAD_AUTO_OFF;
    else
        meshCoreConfig.flags |= MeshCoreConfig::FLAG_CAD_AUTO_OFF;
    applyMeshCoreConfig();
}

void RadioLibInterface::setMeshCoreCadOffset(int8_t offset)
{
    ensureMeshCoreConfigLoaded();
    meshCoreConfig.cadOffset = offset;
    meshCoreConfig.cadBase = meshCoreCadBasePeak(); // set against the base in use now
    applyMeshCoreConfig();
}

void RadioLibInterface::setMeshCoreCadProbeSecs(uint8_t secs, bool useDefault)
{
    ensureMeshCoreConfigLoaded();
    meshCoreConfig.flags &= (uint8_t)~MeshCoreConfig::FLAG_CAD_PROBE_OFF;
    meshCoreConfig.cadProbeSecs = 0;
    if (!useDefault && secs == 0)
        meshCoreConfig.flags |= MeshCoreConfig::FLAG_CAD_PROBE_OFF;
    else if (!useDefault)
        meshCoreConfig.cadProbeSecs = secs;
    applyMeshCoreConfig();
}

void RadioLibInterface::setMeshCoreCadBusycap(uint8_t pct, bool useDefault)
{
    ensureMeshCoreConfigLoaded();
    meshCoreConfig.flags &= (uint8_t)~MeshCoreConfig::FLAG_CAD_BUSYCAP_OFF;
    meshCoreConfig.cadBusycapPct = 0;
    if (!useDefault && pct == 0)
        meshCoreConfig.flags |= MeshCoreConfig::FLAG_CAD_BUSYCAP_OFF;
    else if (!useDefault)
        meshCoreConfig.cadBusycapPct = pct;
    applyMeshCoreConfig();
}

void RadioLibInterface::resetMeshCoreCad()
{
    ensureMeshCoreConfigLoaded();
    meshCoreCad.resetStats();
    setMeshCoreCadOffset(0);
}

size_t RadioLibInterface::formatMeshCoreCadStatus(char *buf, size_t len)
{
    ensureMeshCoreConfigLoaded();
    return meshCoreCad.formatStatus(buf, len);
}

/// How often the adaptive CAD looks whether the radio is back on the node's own LoRa settings.
static constexpr uint32_t MESHCORE_CAD_RADIO_AWAY_RECHECK_MS = 60000;

uint32_t RadioLibInterface::meshCoreCadTick()
{
    // Nothing to learn while no frame of ours can go out (transparent mode, TX off, FSK/FLRC), and a beacon's temporary
    // preset says nothing about our own channel.
    if (!meshCoreTxPossible() || RadioTxHooks::radioOverridden())
        return MESHCORE_CAD_RADIO_AWAY_RECHECK_MS;
    const uint8_t base = meshCoreCadBasePeak();
    switch (meshCoreCadModem.note(sf, bw, base)) {
    case MeshCoreCadModemWatch::FIRST_SEEN:
        applyMeshCoreConfig(); // the stored offset is re-anchored against the base now that the modem is set
        break;
    case MeshCoreCadModemWatch::CHANGED:
        forgetMeshCoreCadLearning(base);
        break;
    case MeshCoreCadModemWatch::SAME:
        break;
    }
    const uint32_t next = meshCoreCad.tick(millis());
    if (meshCoreCad.takeOffsetChanged())
        persistMeshCoreCadOffset(meshCoreCad.offset(), base);
    return next;
}

void RadioLibInterface::forgetMeshCoreCadLearning(uint8_t base)
{
    // New modem settings: what was learnt belongs to the old ones (ZephCore resets cad on `set radio`).
    LOG_INFO("MeshCore CAD: modem changed (SF%u BW%.1f), offset back to 0", (unsigned)sf, bw);
    meshCoreCad.resetStats();
    persistMeshCoreCadOffset(0, base);
    applyMeshCoreConfig();
}

void RadioLibInterface::persistMeshCoreCadOffset(int8_t offset, uint8_t base)
{
    meshCoreConfig.cadOffset = offset;
    meshCoreConfig.cadBase = base;
    // Only the learnt values go to flash: settings changed without SAVE stay unsaved. With no file yet, the one created
    // must hold the factory settings, or it would hide them from the next boot.
    MeshCoreConfig stored;
    const MeshCoreConfigFile found = loadMeshCoreConfigImage(&stored);
    if (found == MeshCoreConfigFile::Unreadable) {
        LOG_WARN("MeshCore CAD: %s unreadable, offset not saved", meshCoreConfigPath);
        return;
    }
    if (found == MeshCoreConfigFile::Missing)
        applyFactoryUserPrefs(stored);
    stored.cadOffset = offset;
    stored.cadBase = base;
    if (!saveMeshCoreConfigImage(stored))
        LOG_WARN("MeshCore CAD: could not save the offset");
}

void RadioLibInterface::noteMeshCoreCadProbeOutcome(uint32_t handoffStart, MeshCoreCadController::ProbeOutcome outcome)
{
    if (handoffStart == 0 || handoffStart != meshCoreCadPort.probeHandoff)
        return;
    meshCoreCadPort.probeHandoff = 0;
    meshCoreCad.noteProbeOutcome(outcome);
}

bool RadioLibInterface::MeshCoreCadPort::idleForNoiseSample()
{
    RadioSequence seq(&radio); // isActivelyReceiving() reads the chip over SPI
    return radio.isReceiving && !radio.isSending() && radio.cadHandoffRxStart == 0 && radio.txQueue.empty() &&
           !radio.hasCapturedFrames() && !radio.isActivelyReceiving();
}

int RadioLibInterface::MeshCoreCadPort::readRssiBurst(int16_t *out, int n)
{
    // Reads spaced by the RSSI averaging window (datasheet: 936 us at 1 kHz), so each one is independent.
    const uint32_t bwKHz = radio.bw > 1.0f ? (uint32_t)radio.bw : 1;
    const uint32_t windowUs = (936 + bwKHz - 1) / bwKHz;
    RadioSequence seq(&radio);
    if (!idleForNoiseSample())
        return -1; // the radio moved on between the caller's check and this sequence
    for (int i = 0; i < n; i++) {
        if (radio.isActivelyReceiving())
            return -1; // a preamble landed: the burst measured a signal
        out[i] = radio.getCurrentRSSI();
        delayMicroseconds(windowUs);
    }
    return n;
}

// kTB at 290 K: -174 dBm/Hz + 10 log10(BW), no noise figure.
int RadioLibInterface::MeshCoreCadPort::noiseFloorMinDbm()
{
    return (int)lroundf(-174.0f + 10.0f * log10f(radio.bw * 1000.0f));
}

MeshCoreCadRadio::ProbeResult RadioLibInterface::MeshCoreCadPort::cadProbe(uint8_t peak)
{
    // The sample this probe rides on is a burst old: a probe must never cost a reception, and skipping one is free.
    RadioSequence seq(&radio);
    if (!idleForNoiseSample())
        return PROBE_FAILED;
    (void)radio.takeCadScanFailure();
    radio.meshCoreCadProbe = true;
    const bool busy = radio.isChannelActiveForMeshCore(peak);
    radio.meshCoreCadProbe = false;
    const bool failed = radio.takeCadScanFailure();
    if (busy) {
        // The chip went on receiving what it found; that RX answers the probe.
        probeHandoff = radio.cadHandoffRxStart;
        radio.rearmReceive();
        return probeHandoff ? PROBE_BUSY : PROBE_FAILED;
    }
    radio.startReceive(); // the scan left the radio in standby
    return failed ? PROBE_FAILED : PROBE_CLEAR;
}

uint32_t RadioLibInterface::MeshCoreCadPort::cadProbeRxMs()
{
    // The bound the drivers give the RX after a detection, plus the 2.4% RadioLib's timeout step adds on the LR chips.
    const uint32_t airtime = radio.getPacketTime(meshtastic_Constants_DATA_PAYLOAD_LEN + sizeof(PacketHeader), false);
    return airtime + airtime / 32;
}

uint32_t RadioLibInterface::MeshCoreCadPort::clockMs()
{
    return millis();
}

void RadioLibInterface::MeshCoreCadPort::pauseMs(uint32_t ms)
{
    delay(ms);
}

size_t RadioLibInterface::formatMeshCoreLbtStatus(char *buf, size_t len)
{
    refreshMeshCoreLbtSlot();
    return meshCoreRepeater.channelAccess().formatStatus(buf, len, millis(), meshCoreRepeater.getLbtSlotMs(),
                                                         getCadSymbolCount());
}

void RadioLibInterface::setMeshCoreFloodLimits(uint8_t general, uint8_t unscoped, uint8_t advert)
{
    ensureMeshCoreConfigLoaded();
    meshCoreConfig.floodMax = general;
    meshCoreConfig.floodMaxUnscoped = unscoped;
    meshCoreConfig.floodMaxAdvert = advert;
    applyMeshCoreConfig();
}

bool RadioLibInterface::setMeshCoreSyncFirst(bool meshCoreFirst)
{
#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
    if (!hasMeshCoreSyncPriority())
        return false;
    ensureMeshCoreConfigLoaded();
    meshCoreConfig.setMeshCoreSyncFirst(meshCoreFirst);
    meshCoreHybridSync = true;
    meshCoreSyncStale = true;
    applyStaleMeshCoreSync();
    return true;
#else
    (void)meshCoreFirst;
    return false;
#endif
}

void RadioLibInterface::applyStaleMeshCoreSync()
{
    if (!meshCoreSyncStale)
        return;
    RadioSequence seq(this);
    // A frame on the air or being received keeps the radio: the next service tick tries again.
    if (disabled || isSending() || (isReceiving && isActivelyReceiving()))
        return;
    meshCoreSyncStale = false;
    startReceive();
}

bool RadioLibInterface::setMeshCoreHybridSync(bool enabled)
{
#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
    if (!meshCoreTxSupported())
        return false;
    meshCoreHybridSync = enabled;
    // Called from a module thread: the chip reads and the re-arm must not be split by the readout task.
    RadioSequence seq(this);
    // Not while a frame is on the air or being received: the stale mark has it applied afterwards.
    meshCoreSyncStale = true;
    applyStaleMeshCoreSync();
    return true;
#else
    (void)enabled;
    return false;
#endif
}

bool RadioLibInterface::isMeshCoreHybridSync() const
{
#if MESHTASTIC_ENABLE_MESHCORE_HYBRID_SYNC
    return meshCoreHybridSync;
#else
    return false;
#endif
}

bool RadioLibInterface::requestMeshCoreAdvertNow()
{
    const uint32_t nowMs = millis();
    if (meshCoreAdvertNowSent && Throttle::isWithinTimespanMs(lastMeshCoreAdvertNowMs, MESHCORE_ADVERT_NOW_MIN_MS))
        return false;
    meshCoreAdvertNowSent = true;
    lastMeshCoreAdvertNowMs = nowMs;
    // The advert thread picks this up on its next step, at most MESHCORE_SERVICE_MS later.
    nextMeshCoreFloodAdvertMs = nowMs;
    meshCoreAdvertHold.clear();
    return true;
}

uint32_t RadioLibInterface::meshCoreAdvertDueInMs() const
{
    const uint32_t nowMs = millis();
    return Throttle::deadlinePassedAt(nowMs, nextMeshCoreFloodAdvertMs) ? 0 : nextMeshCoreFloodAdvertMs - nowMs;
}

uint32_t RadioLibInterface::meshCoreAdvertTick()
{
    if (!meshCoreRepeater.hasIdentity()) {
        uint8_t seed[MESHCORE_SEED_LEN];
        bool ready = loadOrCreateMeshCoreSeed(seed, false);
        // A key MeshCore rejects (public key starting 0x00/0xFF, ~1 in 128) is replaced by a fresh one.
        for (int attempt = 0; ready && !meshCoreRepeater.setIdentitySeed(seed); attempt++)
            ready = attempt < 8 && loadOrCreateMeshCoreSeed(seed, true);
        if (meshCoreSeedCreated) {
            meshCoreSeedCreated = false;
            if (!isSending())
                startReceive();
        }
        if (!ready)
            return MESHCORE_ADVERT_RETRY_MS;
        const uint8_t *pub = meshCoreRepeater.getIdentityPub();
        LOG_INFO("MeshCore identity ready, pub=%02x%02x%02x%02x...", pub[0], pub[1], pub[2], pub[3]);
        if (meshCoreRepeater.hasAliasIdentity()) {
            // The hash clients show for this node in a path is this prefix, the relay alias.
            const uint8_t *alias = meshCoreRepeater.getAliasPub();
            LOG_INFO("MeshCore relay alias ready, pub=%02x%02x%02x%02x...", alias[0], alias[1], alias[2], alias[3]);
        } else {
            LOG_WARN("MeshCore relay alias could not be derived; relayed paths keep the main key");
        }
    }
    updateMeshCoreRole();

    // One of our frames is queued but not on air yet: nudge the relay thread until it goes. A nudge that finds
    // the relay already scheduled changes nothing, so the next tick can repeat it.
    if (meshCoreRepeater.hasPendingOwnFrame()) {
        wakeMeshCoreRelay();
        return MESHCORE_ADVERT_NUDGE_MS;
    }

    // The alias flood is queued on the tick after the main one, once that frame is on air.
    const bool aliasAdvert = meshCoreRepeater.usesAlias() && meshCoreAliasFloodPending;
    if (!aliasAdvert) {
        const uint32_t nowMs = Time::getMillis();
        if (!Throttle::deadlinePassedAt(nowMs, nextMeshCoreFloodAdvertMs))
            return nextMeshCoreFloodAdvertMs - nowMs;
    }
    if (const uint32_t heldMs = meshCoreAdvertHold.leftMs(Time::getMillis()))
        return heldMs;

    // MeshCore clients order adverts by timestamp, so it must be a real time - but any source will do.
    uint32_t now = getValidTime(RTCQualityDevice);
    if (now == 0)
        now = getTime(false);
    if (now == 0) {
        LOG_INFO("MeshCore ADVERT postponed: no valid time yet");
        return MESHCORE_ADVERT_RETRY_MS;
    }

    // MeshCore clients ignore an advert without a name (BaseChatMesh::onAdvertRecv).
    char fallbackName[20];
    const char *name = owner.long_name;
    if (name[0] == 0) {
        snprintf(fallbackName, sizeof(fallbackName), "Meshtastic-%04x", (unsigned)(nodeDB->getNodeNum() & 0xFFFF));
        name = fallbackName;
    }

    // The alias advert keeps the same name with a suffix, so the hop it names reads as this node's relay persona.
    const char *advertName = name;
    char aliasName[MeshCoreRepeater::ADVERT_NAME_MAX + 1];
    if (aliasAdvert) {
        constexpr size_t suffixLen = sizeof(MESHCORE_ALIAS_SUFFIX) - 1;
        size_t keep = strlen(name);
        if (keep > MeshCoreRepeater::ADVERT_NAME_MAX - suffixLen) {
            keep = MeshCoreRepeater::ADVERT_NAME_MAX - suffixLen;
            while (keep > 0 && ((uint8_t)name[keep] & 0xC0) == 0x80)
                keep--; // never split a multi-byte character
        }
        snprintf(aliasName, sizeof(aliasName), "%.*s%s", (int)keep, name, MESHCORE_ALIAS_SUFFIX);
        advertName = aliasName;
    }

    // Flood only: it reaches the direct neighbours too, and every node re-sends it, so it is the only kind worth
    // spending airtime on.
    uint8_t raw[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = meshCoreRepeater.buildAdvert(raw, sizeof(raw), advertName, now, true, aliasAdvert);
    if (len == 0 || !meshCoreRepeater.queueOwnFrame(raw, len)) {
        LOG_WARN("MeshCore ADVERT could not be built or queued");
        // The alias flood has no deadline of its own: stop retrying it every minute until the next 12 h slot.
        if (aliasAdvert && ++meshCoreAliasFloodAttempts >= MESHCORE_ALIAS_ADVERT_MAX_ATTEMPTS) {
            LOG_WARN("MeshCore relay-alias ADVERT abandoned after %u attempts", (unsigned)meshCoreAliasFloodAttempts);
            meshCoreAliasFloodPending = false;
            meshCoreAliasFloodAttempts = 0;
        }
        meshCoreAdvertHold.start(Time::getMillis(), MESHCORE_ADVERT_RETRY_MS);
        return MESHCORE_ADVERT_RETRY_MS;
    }
    LOG_INFO("MeshCore %sflood ADVERT queued (%u bytes, name=%s, ts=%u)", aliasAdvert ? "relay-alias " : "", (unsigned)len,
             advertName, (unsigned)now);
    meshCoreAliasFloodAttempts = 0;
    if (aliasAdvert) {
        meshCoreAliasFloodPending = false;
    } else {
        nextMeshCoreFloodAdvertMs = millis() + (uint32_t)meshCoreConfig.effectiveAdvertHours() * MESHCORE_MS_PER_HOUR;
        meshCoreFloodAdvertSent = true;
        // The alias flood follows as soon as this one is on air.
        meshCoreAliasFloodPending = meshCoreRepeater.usesAlias();
    }
    wakeMeshCoreRelay();
    return MESHCORE_ADVERT_NUDGE_MS;
}

bool RadioLibInterface::isMeshtasticOnOurChannels(size_t length)
{
    // Meshtastic first: a frame that parses as MeshCore may still be a Meshtastic packet between two
    // other nodes. Only the trial decrypt can tell, so it runs on these ambiguous frames alone.
    if (length <= sizeof(PacketHeader))
        return false;
    const PacketHeader &h = radioBuffer.header;
    return decodesOnOurChannels(h.from, h.to, h.id, h.channel, radioBuffer.payload, length - sizeof(PacketHeader));
}

MeshCoreRelayThread::MeshCoreRelayThread(RadioLibInterface *radio) : OSThread("MeshCoreRelay"), radio(radio)
{
    disable();
}

void MeshCoreRelayThread::wakeIn(uint32_t ms)
{
    enabled = true;
    setIntervalFromNow(ms);
}

int32_t MeshCoreRelayThread::runOnce()
{
    return radio->meshCoreRelayTick();
}

void RadioLibInterface::wakeMeshCoreRelay()
{
    if (!meshCoreRelayThread || !meshCoreRepeater.hasPendingFrame())
        return;
    const uint32_t dueIn = meshCoreRepeater.relayDueInMs();
    // A frame that is already due is being retried on its own backoff: pulling that forward would defeat it.
    if (dueIn == 0 && meshCoreRelayThread->isArmed())
        return;
    meshCoreRelayThread->wakeIn(dueIn + 1);
}

void RadioLibInterface::refreshMeshCoreLbtSlot()
{
    meshCoreRepeater.setLbtSlotMs(MeshCoreLbtBackoff::slotMs(getCadSymbolCount(), sf, (uint32_t)(bw * 1000.0f)));
}

void RadioLibInterface::noteMeshCoreRxEnd(uint32_t endMs)
{
    refreshMeshCoreLbtSlot(); // the forward this reception may queue draws its delay from it
    MeshCoreChannelAccess &channel = meshCoreRepeater.channelAccess();
    const bool deferred = channel.waitingForRxEnd();
    channel.noteRxEnd(endMs);
    // The retry is dated from this end: wake the relay now rather than at its fallback timer.
    if (deferred && meshCoreRelayThread)
        meshCoreRelayThread->wakeIn(1);
}

uint32_t RadioLibInterface::meshCoreRelayTick()
{
    maybeSendMeshCoreFrame();

    MeshCoreChannelAccess &channel = meshCoreRepeater.channelAccess();
    if (!meshCoreRepeater.hasPendingFrame()) {
        channel.onQueueEmpty(); // only an empty queue ends a listen-before-talk streak
        return meshCoreRelayThread->disable();
    }
    // On air now: the TX-done event wakes us again; this only covers a TX-done that never comes.
    if (isSending())
        return MESHCORE_TX_POLL_MS;
    // A hold (busy channel, receiving radio) blocks every frame; otherwise come back when the next one is due.
    const uint32_t held = channel.holdRemainingMs(millis());
    const uint32_t due = meshCoreRepeater.relayDueInMs();
    return (held > due ? held : due) + 1;
}

/// A deferred frame is retried on a slot draw; its reason is logged at most once a second.
bool RadioLibInterface::meshCoreDeferralWantsLog()
{
    if (Throttle::isWithinTimespanMs(lastMeshCoreDeferLogMs, 1000))
        return false;
    lastMeshCoreDeferLogMs = millis();
    return true;
}

bool RadioLibInterface::holdMeshCoreWhileRadioBusy(uint32_t now)
{
    if (isReceiving && canSendImmediately())
        return false;
    MeshCoreChannelAccess &channel = meshCoreRepeater.channelAccess();
    meshCoreRepeater.deferRadio++;
    channel.onGateHeld();
    if (meshCoreDeferralWantsLog())
        LOG_DEBUG("MeshCore TX deferred: radio busy");
    channel.holdTxUntil(now, meshCoreRepeater.retryDelayMs()); // the fallback, should no reception end
    channel.waitForRxEnd(now);
    return true;
}

void RadioLibInterface::dropUnsendableMeshCoreFrame()
{
#if MESHTASTIC_ENABLE_MESHCORE_COMPANION
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = meshCoreRepeater.takePendingFrame(frame, sizeof(frame));
    if (len == 0)
        return; // it already discarded the due frame: dropping again would take the next one, not yet due
    if (meshCoreRepeater.pendingIsOwn())
        meshCoreCompanion.noteDropped(frame, len);
#endif
    meshCoreRepeater.dropPendingFrame();
}

/// One step of the relay's channel access, as ZephCore's Dispatcher::checkSend takes it.
void RadioLibInterface::maybeSendMeshCoreFrame()
{
    if (!meshCoreRepeater.hasPendingFrame())
        return;
    refreshMeshCoreLbtSlot();
    MeshCoreChannelAccess &channel = meshCoreRepeater.channelAccess();
    const uint32_t now = millis();

    // A deferral waits for the reception it deferred to, then retries one slot draw after its end - the end itself, not
    // when this thread got round to noticing it.
    if (channel.takeRxEnd())
        channel.holdTxUntil(now - channel.msSinceRxEnd(now), meshCoreRepeater.retryDelayMs());

    // The hold blocks every MeshCore transmit, even once the channel clears: otherwise every node that waited out the same
    // packet would send the instant it ends.
    if (isSending() || channel.txHeld(now) || !meshCoreRepeater.isRelayDue())
        return;

    // MeshBeacon moves the radio to another preset for its packet: a MeshCore frame sent now would go out on it.
    if (txQueue.getFront() && RadioTxHooks::holdsRadio(txQueue.getFront())) {
        if (meshCoreDeferralWantsLog())
            LOG_DEBUG("MeshCore TX deferred: radio held for a beacon");
        channel.holdTxUntil(now, meshCoreRepeater.retryDelayMs());
        return;
    }
    // A permanent refusal would otherwise retry the same frame forever.
    if (!meshCoreTxPossible()) {
        dropUnsendableMeshCoreFrame();
        return;
    }
    // Over the duty cycle the frame waits for the window to free up; one that waits too long expires on its own (a relay
    // after its dupe window, an own frame after MeshCoreRepeater::OWN_EXPIRY_MS).
    if (!meshCoreWithinDutyCycle()) {
        if (meshCoreDeferralWantsLog())
            LOG_DEBUG("MeshCore TX deferred: duty cycle");
        channel.holdTxUntil(now, meshCoreRepeater.retryDelayMs());
        return;
    }
    // A radio that is receiving (or not ready) holds every frame until that reception ends, plus one slot draw.
    if (holdMeshCoreWhileRadioBusy(now))
        return;

    // An ADVERT's signature is checked here, outside the radio sequence: it takes long enough to starve the RX readout.
    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = meshCoreRepeater.takePendingFrame(frame, sizeof(frame));
    if (len == 0)
        return;
    const bool own = meshCoreRepeater.pendingIsOwn();
    // cad.ceiling: a frame a busy channel has held back that long goes out without listening.
    const bool forced = channel.ceilingReached(now, meshCoreRepeater.pendingLbtSinceMs());
    if (!scanAndSendMeshCoreFrame(frame, len, now, forced))
        return;

#if MESHTASTIC_ENABLE_MESHCORE_COMPANION
    // Outside the radio sequence: the companion's lock is taken before the radio's, never inside it.
    if (own) {
        meshCoreCompanion.noteOnAir(frame, len);
        // Its ACK wait may be shorter than the sleep of the thread that runs the companion's retries.
        if (meshCoreAdvertThread)
            meshCoreAdvertThread->setIntervalFromNow(1);
    }
#endif
    channel.onSent(now, forced);
    if (forced)
        LOG_WARN("MeshCore TX without listen-before-talk: cad.ceiling after %us held back", (unsigned)channel.getCeilingSecs());
    // path_len follows the 4 bytes of transport codes on a transport route, so it is read where the route puts it.
    const uint8_t routeType = frame[0] & 0x03;
    const size_t pathLenAt = (routeType == MC_ROUTE_TRANSPORT_FLOOD || routeType == MC_ROUTE_TRANSPORT_DIRECT) ? 5 : 1;
    LOG_INFO("MeshCore TX %s: len=%u header=0x%02x path_len=0x%02x", own ? "own" : "relay", (unsigned)len, frame[0],
             pathLenAt < len ? frame[pathLenAt] : 0);
    if (!own)
        meshCoreRepeater.markRelayed();
    meshCoreRepeater.clearPendingFrame();
}

bool RadioLibInterface::isChannelActiveForMeshCore(uint8_t detPeak)
{
    cadPeakOverride = detPeak;
    meshCoreScan = true;
    const bool busy = isChannelActive();
    meshCoreScan = false;
    cadPeakOverride = 0;
    return busy;
}

bool RadioLibInterface::scanAndSendMeshCoreFrame(const uint8_t *frame, size_t len, uint32_t now, bool forced)
{
    MeshCoreChannelAccess &channel = meshCoreRepeater.channelAccess();
    // The scan and the transmit it decides are one sequence: a readout landing between them would clear the flags the
    // transmit sets up. The radio is asked again, as a reception may have started since the gate.
    RadioSequence seq(this);
    if (holdMeshCoreWhileRadioBusy(now))
        return false;

    (void)takeCadScanFailure(); // a Meshtastic scan's failure is not ours to act on
    const bool channelBusy = !forced && isChannelActiveForMeshCore(meshCoreCad.lbtPeak());
    if (channelBusy) {
        // A busy verdict: the frame keeps its place in the queue (takePendingFrame copies, not clears) and everything waits
        // for the reception this most likely was.
        meshCoreRepeater.deferChannel++;
        meshCoreRepeater.notePendingRefused(now);
        channel.onRefused(now, getPacketTime(MeshCoreRepeater::MAX_FRAME_LEN, false) + 100);
        // A minute of nothing but refusals: the detector, not the channel, is the likelier cause (ZephCore 1.19.0).
        if (channel.takeStarvation(now)) {
            meshCoreCad.onTxStarved();
            meshCoreConfig.cadOffset = meshCoreCad.offset(); // a settings change must not undo it before it is saved
        }
        if (meshCoreDeferralWantsLog())
            LOG_DEBUG("MeshCore TX deferred: channel busy");
        channel.holdTxUntil(now, meshCoreRepeater.retryDelayMs());
        channel.waitForRxEnd(now);
        // Not startReceive(): after a CAD detect the chip is already listening to the frame the scan found, and a
        // standby here would abort it. rearmReceive() adopts that RX.
        rearmReceive();
        return false;
    }
    // A failed scan is no verdict, and MeshCore never transmits without one. It is a driver error, not a busy channel: the
    // frame is retried in place one slot draw later, and the streak and cad.ceiling are left alone (ZephCore 1.19.0).
    if (!forced && takeCadScanFailure()) {
        channel.onCadError();
        if (meshCoreDeferralWantsLog())
            LOG_WARN("MeshCore TX deferred: channel scan failed");
        channel.holdTxUntil(now, meshCoreRepeater.retryDelayMs());
        if (!isSending())
            startReceive(); // the failed scan left the radio in standby
        return false;
    }
    // A clear scan leaves the radio in standby, ready to transmit. A forced send skips the scan, so it leaves RX here.
    if (forced && trySetStandby() != RADIOLIB_ERR_NONE) {
        maybeRecoverChipStateLoss();
        channel.holdTxUntil(now, meshCoreRepeater.retryDelayMs());
        if (!isSending())
            startReceive(); // the failed standby may have left RX: without this the node stays deaf until the next TX
        return false;
    }
    // The scan or the standby can dispatch a pending radio event that starts a Meshtastic TX: leave that one alone.
    if (isSending())
        return false;
    if (!sendRawFrame(frame, len)) {
        channel.holdTxUntil(now, meshCoreRepeater.retryDelayMs());
        startReceive(); // the radio is in standby
        return false;
    }
    return true;
}
#else
void RadioLibInterface::maybeSendMeshCoreFrame() {}
size_t RadioLibInterface::formatContentionStats(char *, size_t)
{
    return 0;
}
#endif

#if MESHTASTIC_ENABLE_MESHCORE_SNIFFER
void RadioLibInterface::startMeshCoreThreads()
{
    if (meshCoreAdvertThread)
        return;
    // The first flood advert goes out a few minutes after boot, once the identity and the clock are ready.
    nextMeshCoreFloodAdvertMs = millis() + MESHCORE_FLOOD_ADVERT_FIRST_MS;
    meshCoreAdvertThread = new MeshCoreAdvertThread(this);
    meshCoreRelayThread = new MeshCoreRelayThread(this);
}
#endif
