// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#pragma once

#include "MeshCoreAdminFile.h"
#include "MeshCoreRepeater.h"
#include "concurrency/Lock.h"
#include "concurrency/LockGuard.h"
#include <stddef.h>
#include <stdint.h>

#if MESHTASTIC_ENABLE_MESHCORE_ADMIN

/**
 * Remote administration of MeshCore repeaters and room servers from Nexus: one saved password per node, a login handshake,
 * and the CLI command carried as TXT_MSG/CLI_DATA. All the radio work happens in the radio thread through
 * MeshCoreCompanion::service(); the Nexus module only starts an operation and polls for the final event.
 *
 * Two small tables, both kept here so that neither costs the contact table or the repeater table a slot:
 *   - the credentials (up to 8): the full key, name, type and password of the nodes this device administers. The only
 *     thing that goes to flash, and only once something changed.
 *   - the heard ring (up to 12): the full key of the repeaters and rooms whose ADVERT was verified recently. RAM only. The
 *     repeater table keeps 3 bytes of a key, and a login needs all 32, so this is where a node comes from the first time
 *     it is given a password.
 *
 * Lock order: the companion lock is taken first and calls into this class, never the other way round. Nothing in here may
 * call back into the companion while holding `lock`, except the leaf calls nextTxTimestamp() and the identity getters.
 */
class MeshCoreAdmin
{
  public:
    using Credential = MeshCoreAdminFile::Credential;

    static constexpr size_t MAX_CREDENTIALS = MeshCoreAdminFile::MAX_CREDENTIALS;
    static constexpr size_t MAX_HEARD = 12;
    static constexpr size_t MAX_SESSIONS = 8;
    static constexpr size_t CMD_MAX = 160; // MeshCore MAX_TEXT_LEN
    static constexpr size_t EVENT_MAX = 200;
    static constexpr uint32_t SESSION_TTL_MS = 10 * 60 * 1000;
    static constexpr uint32_t LOGIN_TIMEOUT_MS = 45 * 1000;
    static constexpr uint32_t COMMAND_TIMEOUT_MS = 30 * 1000;
    static constexpr size_t MORE_RESERVE = 12; // room kept in a listing for its "+N more" line

    enum Phase : uint8_t { IDLE = 0, LOGIN_SENT = 1, COMMAND_SENT = 2 };

    /// What handleCommand() did with the text it was given.
    enum class Outcome : uint8_t {
        NOT_ADMIN,    ///< not a PASS, CMD or ADMIN command: the caller keeps dispatching
        ANSWERED,     ///< the reply is complete
        ANSWER_LATER, ///< the reply says it was sent; the final answer comes from pollEvent()
    };

    /**
     * Handle PASS, CMD and ADMIN [HEARD|DEL <target>]. PASS and CMD take the target first (34fa CMD tx 22) or after the
     * verb (CMD 34fa tx 22).
     */
    Outcome handleCommand(const char *args, char *reply, size_t replyLen);

    /// Poll the one pending final event. Returns false when there is none; clears it when true.
    bool pollEvent(char *out, size_t cap);

    /// Drain timeouts and resend a command that got no answer. Called from the MeshCore service tick.
    void service();

    /// Drop any operation and session (the identity changed).
    void abort();

    /// Empty the heard ring (RAM only: it refills from the ADVERTs that follow).
    void forgetHeard();

    /// A repeater or room whose ADVERT was verified: remember its whole key so it can be given a password.
    void noteHeard(const uint8_t pub[32], uint8_t type, const char *name);

    /// Login response carried by a PATH frame. Returns true when it was ours and consumed.
    bool onPathResponse(const uint8_t *raw, size_t len, const MeshCoreRepeater::FrameInfo &info);

    /// CLI reply carried by a TXT_MSG. Returns true when it was ours and consumed.
    bool onCliText(const uint8_t *raw, size_t len, const MeshCoreRepeater::FrameInfo &info);

    /// Flash image helpers, used by RadioLibInterfaceMeshCore. exportFile() says which revision it wrote; markSaved()
    /// takes it back once the write succeeded, so a change made meanwhile is still pending.
    size_t exportFile(uint8_t *buf, size_t cap, uint32_t *revision);
    size_t importFile(const uint8_t *buf, size_t len);
    bool needsSave() const;
    void markSaved(uint32_t revision);

    size_t credentialCount() const;
    Phase phase() const;
    bool hasCredential(const uint8_t pub[32]) const;
    /// Copies credential i (never the password) to out. False past the last one.
    bool credentialAt(size_t i, Credential *out) const;

  private:
    struct Session {
        uint8_t pub[32] = {};
        uint32_t lastOkMs = 0;
        uint8_t perms = 0;
        bool used = false;
    };

    struct Target {
        uint8_t pub[32] = {};
        uint8_t type = 0;
        char name[MeshCoreNode::NAME_LEN] = {};
    };

    /// A node heard advertising. A zero type marks a free slot.
    struct Heard {
        uint8_t pub[32] = {};
        uint8_t type = 0;
        uint32_t seen = 0; // heardSequence when last advertised: the lowest gives way
        char name[MeshCoreNode::NAME_LEN] = {};
    };

    /// What a target resolved to: the first match and how many there were.
    struct Match {
        Target first;
        size_t count = 0;
    };

    enum class Verb : uint8_t { PASS, CMD, ADMIN };

    struct Request {
        Verb verb = Verb::PASS;
        char target[40] = {};
        const char *rest = nullptr; // what follows the target (the password, the command), or the ADMIN arguments
    };

    mutable concurrency::Lock lock;
    Credential creds[MAX_CREDENTIALS];
    size_t credCount = 0;
    uint32_t revision = 0; // bumped on every change a save has to carry
    uint32_t savedRevision = 0;
    Heard heard[MAX_HEARD];
    uint32_t heardSequence = 0;
    Session sessions[MAX_SESSIONS];

    Phase phaseId = IDLE;
    Target target;
    char command[CMD_MAX + 1] = {};
    uint32_t commandTimestamp = 0; // one per command: a resend repeats it, so the repeater can tell it from a new command
    uint8_t attempt = 0;
    bool resent = false;
    uint32_t startedMs = 0;

    bool eventReady = false;
    char event[EVENT_MAX] = {};

    static bool parseRequest(const char *args, Request *req);

    void handlePass(const Target &t, const char *password, char *reply, size_t replyLen);
    Outcome handleCmd(const Target &t, const char *text, char *reply, size_t replyLen);
    void handleAdminList(char *reply, size_t replyLen) const;
    void handleAdminHeard(char *reply, size_t replyLen) const;
    void handleAdminDelete(const char *targetWord, char *reply, size_t replyLen);

    bool resolveTarget(const char *arg, Target *out, bool *ambiguous) const;
    template <typename Predicate> void collectMatches(Predicate matches, Match *out) const;
    const Credential *findCredential(const uint8_t pub[32]) const;
    Credential *findCredential(const uint8_t pub[32]);
    Heard *findHeard(const uint8_t pub[32]);
    Session *findSession(const uint8_t pub[32]);
    bool hasLiveSession(const uint8_t pub[32]) const;
    void noteSession(const uint8_t pub[32], uint8_t perms);
    void invalidateSession(const uint8_t pub[32]);

    bool sendLogin();
    bool startCommand();
    bool transmitCommand();
    void finishWithEvent(const char *fmt, ...);
    void clearOperationLocked();
    const char *targetName() const { return target.name[0] ? target.name : "target"; }
};

extern MeshCoreAdmin meshCoreAdmin;

#endif // MESHTASTIC_ENABLE_MESHCORE_ADMIN
