// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#include "MeshCoreAdmin.h"

#if MESHTASTIC_ENABLE_MESHCORE_ADMIN

#include "MeshCoreCompanion.h"
#include "RadioInterface.h"
#include "Router.h"
#include "Throttle.h"
#include "UptimeClock.h"
#include "gps/RTC.h"
#include "meshUtils.h"
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

MeshCoreAdmin meshCoreAdmin;

namespace
{
// The login answer of a repeater or room (MeshCore MyMesh::handleLoginReq): timestamp, result code, a legacy byte, whether
// the client is admin, its permissions, a random blob and the firmware level. A wrong password gets no answer at all.
constexpr size_t LOGIN_CODE_AT = 4;
constexpr size_t LOGIN_IS_ADMIN_AT = 6;
constexpr size_t LOGIN_PERMISSIONS_AT = 7;
constexpr size_t LOGIN_RESPONSE_LEN = 13;
constexpr size_t LOGIN_RESPONSE_MAX = 32; // the cipher pads it to a 16-byte block: the 13 bytes arrive as 14
constexpr uint8_t LOGIN_CODE_OK = 0;
constexpr uint8_t PERMISSIONS_ROLE_MASK = 3;
constexpr uint8_t PERMISSIONS_ADMIN = 3;

constexpr uint32_t NO_SYNC_SINCE = UINT32_MAX; // a room login asks for no backlog

constexpr size_t SHORT_NAME_LEN = 10; // enough to tell nodes apart; 8 of them still fit one Nexus reply

const char *takeWord(const char *args, char *word, size_t wordLen)
{
    while (*args == ' ')
        args++;
    size_t n = 0;
    while (args[n] != '\0' && args[n] != ' ') {
        if (n + 1 < wordLen)
            word[n] = args[n];
        n++;
    }
    word[n < wordLen ? n : wordLen - 1] = '\0';
    const char *rest = args + n;
    while (*rest == ' ')
        rest++;
    return rest;
}

bool isHex(const char *s, size_t len)
{
    if (!len)
        return false;
    for (size_t i = 0; i < len; i++)
        if (!isxdigit((unsigned char)s[i]))
            return false;
    return true;
}

void setName(char *dst, size_t cap, const char *src)
{
    const size_t len = src ? strnlen(src, cap - 1) : 0;
    if (len)
        memcpy(dst, src, len);
    memset(dst + len, 0, cap - len);
}

bool isAdminType(uint8_t type)
{
    return type == MeshCoreNode::REPEATER || type == MeshCoreNode::ROOM;
}

const char *typeLabel(uint8_t type)
{
    return type == MeshCoreNode::ROOM ? "room" : "rpt";
}

/// The start of a name that fits a listing line, cut on a UTF-8 boundary.
void shortName(const char *name, char out[SHORT_NAME_LEN + 1])
{
    const size_t len = utf8PrefixLen(name, SHORT_NAME_LEN);
    memcpy(out, name, len);
    out[len] = '\0';
}

/// One listing line: the name cut to fit, the kind, the first three bytes of the key (what a target prefix is typed from)
/// and an optional mark.
struct Described {
    char line[SHORT_NAME_LEN + 1 + 4 + 1 + 6 + 2 + 1];
};

Described describe(const char *name, uint8_t type, const uint8_t pub[32], char mark)
{
    char shown[SHORT_NAME_LEN + 1];
    shortName(name, shown);
    Described d;
    snprintf(d.line, sizeof(d.line), "%s %s %02x%02x%02x%s%c", shown, typeLabel(type), pub[0], pub[1], pub[2], mark ? " " : "", mark);
    return d;
}

/// A listing built line by line into a reply buffer: a line that does not fit is left out whole, never cut in half, and
/// `reserve` bytes stay free for what says how many were left out.
class ReplyBuilder
{
  public:
    ReplyBuilder(char *out, size_t cap, size_t reserve) : out(out), cap(cap), reserve(reserve)
    {
        if (cap)
            out[0] = '\0';
    }

    /// True when the line went in.
    bool add(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        va_list ap;
        va_start(ap, fmt);
        const bool added = append(cap - reserve, fmt, ap);
        va_end(ap);
        return added;
    }

    /// The closing line, which may use the reserve.
    void finish(const char *fmt, ...) __attribute__((format(printf, 2, 3)))
    {
        va_list ap;
        va_start(ap, fmt);
        append(cap, fmt, ap);
        va_end(ap);
    }

  private:
    char *out;
    size_t cap;
    size_t reserve;
    size_t used = 0;

    bool append(size_t limit, const char *fmt, va_list ap)
    {
        if (used >= limit)
            return false;
        const int n = vsnprintf(out + used, limit - used, fmt, ap);
        if (n < 0 || (size_t)n >= limit - used) {
            out[used] = '\0';
            return false;
        }
        used += (size_t)n;
        return true;
    }
};
} // namespace

bool MeshCoreAdmin::parseRequest(const char *args, Request *req)
{
    char first[40];
    const char *rest = takeWord(args, first, sizeof(first));
    if (!first[0])
        return false;

    if (strcasecmp(first, "ADMIN") == 0) {
        req->verb = Verb::ADMIN;
        req->rest = rest;
        return true;
    }
    if (strcasecmp(first, "PASS") == 0 || strcasecmp(first, "CMD") == 0) {
        req->verb = strcasecmp(first, "PASS") == 0 ? Verb::PASS : Verb::CMD;
        req->rest = takeWord(rest, req->target, sizeof(req->target));
        return true;
    }

    // Target first: "<target> PASS <password>" or "<target> CMD <text>".
    char verb[8];
    setName(req->target, sizeof(req->target), first);
    const char *afterVerb = takeWord(rest, verb, sizeof(verb));
    if (strcasecmp(verb, "PASS") == 0)
        req->verb = Verb::PASS;
    else if (strcasecmp(verb, "CMD") == 0)
        req->verb = Verb::CMD;
    else
        return false;
    req->rest = afterVerb;
    return true;
}

MeshCoreAdmin::Outcome MeshCoreAdmin::handleCommand(const char *args, char *reply, size_t replyLen)
{
    Request req;
    if (!args || !reply || replyLen == 0 || !parseRequest(args, &req))
        return Outcome::NOT_ADMIN;

    concurrency::LockGuard guard(&lock);

    if (req.verb == Verb::ADMIN) {
        char word[8];
        const char *rest = takeWord(req.rest, word, sizeof(word));
        if (!word[0])
            handleAdminList(reply, replyLen);
        else if (strcasecmp(word, "HEARD") == 0)
            handleAdminHeard(reply, replyLen);
        else if (strcasecmp(word, "DEL") == 0)
            handleAdminDelete(rest, reply, replyLen);
        else
            snprintf(reply, replyLen, "MESHTACORE: ADMIN [HEARD|DEL <target>]");
        return Outcome::ANSWERED;
    }

    if (!req.target[0]) {
        snprintf(reply, replyLen, "MESHTACORE: target required");
        return Outcome::ANSWERED;
    }

    Target t;
    bool ambiguous = false;
    if (!resolveTarget(req.target, &t, &ambiguous)) {
        snprintf(reply, replyLen, "MESHTACORE: %s target %s%s", ambiguous ? "ambiguous" : "unknown", req.target,
                 ambiguous ? "" : " (ADMIN HEARD lists what was heard)");
        return Outcome::ANSWERED;
    }

    if (req.verb == Verb::PASS) {
        handlePass(t, req.rest, reply, replyLen);
        return Outcome::ANSWERED;
    }
    return handleCmd(t, req.rest, reply, replyLen);
}

void MeshCoreAdmin::handlePass(const Target &t, const char *password, char *reply, size_t replyLen)
{
    if (phaseId != IDLE) {
        snprintf(reply, replyLen, "MESHTACORE: another command is in progress");
        return;
    }
    if (!password || !password[0]) {
        snprintf(reply, replyLen, "MESHTACORE: password required");
        return;
    }
    const size_t len = strlen(password);
    if (len > MeshCoreCompanion::MAX_PASSWORD_LEN) {
        snprintf(reply, replyLen, "MESHTACORE: password too long (max %u)", (unsigned)MeshCoreCompanion::MAX_PASSWORD_LEN);
        return;
    }

    Credential *saved = findCredential(t.pub);
    if (!saved && credCount >= MAX_CREDENTIALS) {
        snprintf(reply, replyLen, "MESHTACORE: credential table full (ADMIN DEL <target> frees one)");
        return;
    }

    Credential updated;
    memcpy(updated.pub, t.pub, sizeof(updated.pub));
    updated.type = t.type;
    setName(updated.name, sizeof(updated.name), t.name);
    updated.passLen = (uint8_t)len;
    memcpy(updated.pass, password, len);

    // The same password again changes nothing, so it does not ask for a save either.
    if (!saved || memcmp(saved, &updated, sizeof(updated)) != 0) {
        if (!saved)
            saved = &creds[credCount++];
        *saved = updated;
        revision++;
        invalidateSession(t.pub);
    }

    snprintf(reply, replyLen, "MESHTACORE: password set for %s (RAM; SAVE persists)", t.name[0] ? t.name : "target");
}

MeshCoreAdmin::Outcome MeshCoreAdmin::handleCmd(const Target &t, const char *text, char *reply, size_t replyLen)
{
    const char *name = t.name[0] ? t.name : "target";
    if (!text || !text[0]) {
        snprintf(reply, replyLen, "MESHTACORE: command required");
        return Outcome::ANSWERED;
    }
    if (strlen(text) > CMD_MAX) {
        snprintf(reply, replyLen, "MESHTACORE: command too long (max %u)", (unsigned)CMD_MAX);
        return Outcome::ANSWERED;
    }
    if (eventReady) {
        snprintf(reply, replyLen, "MESHTACORE: previous reply still pending");
        return Outcome::ANSWERED;
    }
    if (phaseId != IDLE) {
        snprintf(reply, replyLen, "MESHTACORE: another command is in progress");
        return Outcome::ANSWERED;
    }
    if (!findCredential(t.pub)) {
        snprintf(reply, replyLen, "MESHTACORE: no password for %s; use PASS first", name);
        return Outcome::ANSWERED;
    }

    const Session *s = findSession(t.pub);
    const bool cached = hasLiveSession(t.pub);
    if (cached && (s->perms & PERMISSIONS_ROLE_MASK) != PERMISSIONS_ADMIN) {
        snprintf(reply, replyLen, "MESHTACORE: %s is not admin (permissions %u)", name, (unsigned)s->perms);
        return Outcome::ANSWERED;
    }

    if (!getValidTime(RTCQualityFromNet)) {
        snprintf(reply, replyLen, "MESHTACORE: no valid clock yet");
        return Outcome::ANSWERED;
    }

    target = t;
    setName(command, sizeof(command), text);
    commandTimestamp = 0;
    attempt = 0;
    resent = false;

    if (!(cached ? startCommand() : sendLogin())) {
        phaseId = IDLE;
        snprintf(reply, replyLen, "MESHTACORE: cannot send to %s (radio, identity or clock)", name);
        return Outcome::ANSWERED;
    }

    snprintf(reply, replyLen, "MESHTACORE: %s to %s", cached ? "command sent" : "login sent", name);
    return Outcome::ANSWER_LATER;
}

void MeshCoreAdmin::handleAdminList(char *reply, size_t replyLen) const
{
    if (credCount == 0) {
        snprintf(reply, replyLen,
                 "MESHTACORE ADMIN: no passwords saved. PASS <target> <password>; ADMIN HEARD lists what was heard");
        return;
    }
    ReplyBuilder out(reply, replyLen, MORE_RESERVE);
    out.add("MESHTACORE ADMIN %u/%u:", (unsigned)credCount, (unsigned)MAX_CREDENTIALS);
    size_t shown = 0;
    for (size_t i = 0; i < credCount; i++)
        shown += out.add("\n%s", describe(creds[i].name, creds[i].type, creds[i].pub, hasLiveSession(creds[i].pub) ? '*' : 0).line);
    if (shown < credCount)
        out.finish("\n+%u more", (unsigned)(credCount - shown));
}

void MeshCoreAdmin::handleAdminHeard(char *reply, size_t replyLen) const
{
    size_t count = 0;
    for (const Heard &h : heard)
        count += h.type != 0;
    if (count == 0) {
        snprintf(reply, replyLen, "MESHTACORE ADMIN HEARD: none yet; a repeater or room is listed once its ADVERT is heard");
        return;
    }
    ReplyBuilder out(reply, replyLen, MORE_RESERVE);
    out.add("MESHTACORE ADMIN HEARD %u (+ has a password):", (unsigned)count);

    // Most recently heard first, so the ones left out are the ones about to give way.
    size_t shown = 0;
    uint32_t newerThan = UINT32_MAX;
    for (size_t rank = 0; rank < count; rank++) {
        const Heard *latest = nullptr;
        for (const Heard &h : heard)
            if (h.type != 0 && (rank == 0 || h.seen < newerThan) && (!latest || h.seen > latest->seen))
                latest = &h;
        if (!latest)
            break;
        newerThan = latest->seen;
        shown += out.add("\n%s", describe(latest->name, latest->type, latest->pub, findCredential(latest->pub) ? '+' : 0).line);
    }
    if (shown < count)
        out.finish("\n+%u more", (unsigned)(count - shown));
}

void MeshCoreAdmin::handleAdminDelete(const char *targetArgs, char *reply, size_t replyLen)
{
    char word[40];
    takeWord(targetArgs, word, sizeof(word));
    if (!word[0]) {
        snprintf(reply, replyLen, "MESHTACORE: ADMIN DEL <target>");
        return;
    }
    if (phaseId != IDLE) {
        snprintf(reply, replyLen, "MESHTACORE: another command is in progress");
        return;
    }

    Target t;
    bool ambiguous = false;
    if (!resolveTarget(word, &t, &ambiguous)) {
        snprintf(reply, replyLen, "MESHTACORE: %s target %s", ambiguous ? "ambiguous" : "unknown", word);
        return;
    }
    const Credential *saved = findCredential(t.pub);
    if (!saved) {
        snprintf(reply, replyLen, "MESHTACORE: no password for %s", t.name[0] ? t.name : "target");
        return;
    }

    const size_t at = (size_t)(saved - creds);
    for (size_t i = at; i + 1 < credCount; i++)
        creds[i] = creds[i + 1]; // keeps the order they were added in
    creds[--credCount] = Credential();
    revision++;
    invalidateSession(t.pub);
    snprintf(reply, replyLen, "MESHTACORE: password of %s removed (SAVE persists)", t.name[0] ? t.name : "target");
}

bool MeshCoreAdmin::sendLogin()
{
    const Credential *c = findCredential(target.pub);
    const uint8_t *seed = meshCoreCompanion.getIdentitySeed();
    const uint8_t *ourPub = meshCoreCompanion.getIdentityPub();
    const uint32_t epoch = getValidTime(RTCQualityFromNet);
    if (!c || !seed || !ourPub || !epoch)
        return false;

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const size_t len = MeshCoreCompanion::encodeAnonLogin(seed, ourPub, target.pub, meshCoreCompanion.nextTxTimestamp(epoch),
                                                          NO_SYNC_SINCE, target.type == MeshCoreNode::ROOM, c->pass, frame,
                                                          sizeof(frame));
    RadioInterface *iface = router ? router->getRadioIface() : nullptr;
    if (!len || !iface || !iface->queueMeshCoreFrame(frame, len))
        return false;

    phaseId = LOGIN_SENT;
    startedMs = Time::getMillis();
    return true;
}

bool MeshCoreAdmin::startCommand()
{
    const uint32_t epoch = getValidTime(RTCQualityFromNet);
    if (!epoch)
        return false;
    // Taken once the login is done, not before: the repeater drops a command older than its last login as a replay.
    commandTimestamp = meshCoreCompanion.nextTxTimestamp(epoch);
    attempt = 0;
    return transmitCommand();
}

bool MeshCoreAdmin::transmitCommand()
{
    const uint8_t *seed = meshCoreCompanion.getIdentitySeed();
    const uint8_t *ourPub = meshCoreCompanion.getIdentityPub();
    uint8_t secret[32];
    if (!seed || !ourPub || !MeshCoreCompanion::sharedSecret(seed, target.pub, secret))
        return false;

    uint8_t frame[MeshCoreRepeater::MAX_FRAME_LEN];
    const uint8_t flags = (attempt & 3) | MeshCoreCompanion::TXT_FLAGS_CLI;
    const size_t len = MeshCoreCompanion::encodeDirectText(secret, target.pub[0], ourPub[0], commandTimestamp, flags, command,
                                                           frame, sizeof(frame));
    RadioInterface *iface = router ? router->getRadioIface() : nullptr;
    if (!len || !iface || !iface->queueMeshCoreFrame(frame, len))
        return false;

    attempt = (attempt + 1) & 3;
    phaseId = COMMAND_SENT;
    startedMs = Time::getMillis();
    return true;
}

bool MeshCoreAdmin::onPathResponse(const uint8_t *raw, size_t len, const MeshCoreRepeater::FrameInfo &info)
{
    concurrency::LockGuard guard(&lock);
    if (phaseId != LOGIN_SENT || !raw || info.payload_len < 2 || (size_t)info.header_len + 2 > len)
        return false;

    const uint8_t *seed = meshCoreCompanion.getIdentitySeed();
    const uint8_t *ourPub = meshCoreCompanion.getIdentityPub();
    if (!seed || !ourPub)
        return false;

    const uint8_t *payload = raw + info.header_len;
    if (payload[0] != ourPub[0] || payload[1] != target.pub[0])
        return false;

    uint8_t secret[32], response[LOGIN_RESPONSE_MAX];
    size_t responseLen = 0;
    if (!MeshCoreCompanion::sharedSecret(seed, target.pub, secret) ||
        !MeshCoreCompanion::decodePathResponse(secret, raw, len, info, response, sizeof(response), &responseLen) ||
        responseLen < LOGIN_RESPONSE_LEN)
        return false;

    if (response[LOGIN_CODE_AT] != LOGIN_CODE_OK) {
        phaseId = IDLE;
        finishWithEvent("%s login refused (code %u)", targetName(), (unsigned)response[LOGIN_CODE_AT]);
        return true;
    }

    const uint8_t perms = response[LOGIN_PERMISSIONS_AT];
    noteSession(target.pub, perms);
    if (response[LOGIN_IS_ADMIN_AT] != 1) {
        phaseId = IDLE;
        finishWithEvent("%s login ok but not admin (permissions %u)", targetName(), (unsigned)perms);
        return true;
    }

    if (!startCommand()) {
        phaseId = IDLE;
        finishWithEvent("%s login ok but command could not be sent", targetName());
    }
    return true;
}

bool MeshCoreAdmin::onCliText(const uint8_t *raw, size_t len, const MeshCoreRepeater::FrameInfo &info)
{
    concurrency::LockGuard guard(&lock);
    if (phaseId != COMMAND_SENT || !raw || info.payload_len < 2 || (size_t)info.header_len + 2 > len)
        return false;

    const uint8_t *seed = meshCoreCompanion.getIdentitySeed();
    const uint8_t *ourPub = meshCoreCompanion.getIdentityPub();
    if (!seed || !ourPub)
        return false;

    const uint8_t *payload = raw + info.header_len;
    if (payload[0] != ourPub[0] || payload[1] != target.pub[0])
        return false;

    uint8_t secret[32];
    char text[CMD_MAX + 1];
    uint32_t timestamp = 0;
    uint8_t flags = 0;
    if (!MeshCoreCompanion::sharedSecret(seed, target.pub, secret) ||
        !MeshCoreCompanion::decodeDirectTextType(secret, MeshCoreCompanion::TXT_FLAGS_CLI >> 2, raw, len, info, text,
                                                 sizeof(text), &timestamp, &flags))
        return false;

    noteSession(target.pub, PERMISSIONS_ADMIN);
    phaseId = IDLE;
    finishWithEvent("%s: %s", targetName(), text[0] ? text : "(no output)");
    return true;
}

void MeshCoreAdmin::service()
{
    concurrency::LockGuard guard(&lock);
    if (phaseId == LOGIN_SENT && !Throttle::isWithinTimespanMs(startedMs, LOGIN_TIMEOUT_MS)) {
        phaseId = IDLE;
        finishWithEvent("no login response from %s (wrong password, out of range, or relay off)", targetName());
        return;
    }
    if (phaseId != COMMAND_SENT || Throttle::isWithinTimespanMs(startedMs, COMMAND_TIMEOUT_MS))
        return;

    // Once, with the same timestamp and no new login: if the first one arrived, the repeater sees the repeat for what it is
    // and does not run it twice; if it did not, this one runs it. A new login would make this timestamp older than the
    // repeater's last, and the command would be dropped as a replay.
    if (!resent) {
        resent = true;
        if (transmitCommand())
            return;
    }
    phaseId = IDLE;
    invalidateSession(target.pub); // the repeater may have forgotten us (a reboot): the next CMD logs in again
    finishWithEvent("no command reply from %s (it may have run; the next CMD logs in again)", targetName());
}

bool MeshCoreAdmin::pollEvent(char *out, size_t cap)
{
    concurrency::LockGuard guard(&lock);
    if (!eventReady || !out || !cap)
        return false;
    snprintf(out, cap, "%s", event);
    eventReady = false;
    return true;
}

void MeshCoreAdmin::abort()
{
    concurrency::LockGuard guard(&lock);
    clearOperationLocked();
    for (auto &s : sessions)
        s = Session();
}

void MeshCoreAdmin::forgetHeard()
{
    concurrency::LockGuard guard(&lock);
    for (Heard &h : heard)
        h = Heard();
    heardSequence = 0;
}

void MeshCoreAdmin::noteHeard(const uint8_t pub[32], uint8_t type, const char *name)
{
    if (!isAdminType(type))
        return;
    concurrency::LockGuard guard(&lock);

    Heard *slot = findHeard(pub);
    if (!slot) {
        slot = &heard[0];
        for (Heard &h : heard) {
            if (h.type == 0) {
                slot = &h;
                break;
            }
            if (h.seen < slot->seen)
                slot = &h;
        }
        memcpy(slot->pub, pub, sizeof(slot->pub));
    }
    slot->type = type;
    slot->seen = ++heardSequence;
    setName(slot->name, sizeof(slot->name), name);

    // A saved password keeps the name the node advertises now; the file takes it with the next change.
    if (Credential *saved = findCredential(pub))
        setName(saved->name, sizeof(saved->name), name);
}

size_t MeshCoreAdmin::exportFile(uint8_t *buf, size_t cap, uint32_t *revisionOut)
{
    concurrency::LockGuard guard(&lock);
    *revisionOut = revision;
    return MeshCoreAdminFile::encode(creds, credCount, buf, cap);
}

size_t MeshCoreAdmin::importFile(const uint8_t *buf, size_t len)
{
    concurrency::LockGuard guard(&lock);
    Credential loaded[MAX_CREDENTIALS];
    bool valid = false;
    const size_t count = MeshCoreAdminFile::decode(buf, len, loaded, MAX_CREDENTIALS, &valid);
    if (!valid)
        return 0;

    for (size_t i = 0; i < MAX_CREDENTIALS; i++)
        creds[i] = i < count ? loaded[i] : Credential();
    credCount = count;
    savedRevision = revision; // the table is the file's now
    for (auto &s : sessions)
        s = Session();
    clearOperationLocked();
    return count;
}

bool MeshCoreAdmin::needsSave() const
{
    concurrency::LockGuard guard(&lock);
    return revision != savedRevision;
}

void MeshCoreAdmin::markSaved(uint32_t savedRevisionValue)
{
    concurrency::LockGuard guard(&lock);
    savedRevision = savedRevisionValue;
}

size_t MeshCoreAdmin::credentialCount() const
{
    concurrency::LockGuard guard(&lock);
    return credCount;
}

bool MeshCoreAdmin::credentialAt(size_t i, Credential *out) const
{
    concurrency::LockGuard guard(&lock);
    if (i >= credCount || !out)
        return false;
    *out = creds[i];
    memset(out->pass, 0, sizeof(out->pass)); // nothing reads a password back
    out->passLen = 0;
    return true;
}

MeshCoreAdmin::Phase MeshCoreAdmin::phase() const
{
    concurrency::LockGuard guard(&lock);
    return phaseId;
}

bool MeshCoreAdmin::hasCredential(const uint8_t pub[32]) const
{
    concurrency::LockGuard guard(&lock);
    return findCredential(pub) != nullptr;
}

const MeshCoreAdmin::Credential *MeshCoreAdmin::findCredential(const uint8_t pub[32]) const
{
    for (size_t i = 0; i < credCount; i++)
        if (memcmp(creds[i].pub, pub, 32) == 0)
            return &creds[i];
    return nullptr;
}

MeshCoreAdmin::Credential *MeshCoreAdmin::findCredential(const uint8_t pub[32])
{
    return const_cast<Credential *>(static_cast<const MeshCoreAdmin *>(this)->findCredential(pub));
}

MeshCoreAdmin::Heard *MeshCoreAdmin::findHeard(const uint8_t pub[32])
{
    for (Heard &h : heard)
        if (h.type != 0 && memcmp(h.pub, pub, 32) == 0)
            return &h;
    return nullptr;
}

MeshCoreAdmin::Session *MeshCoreAdmin::findSession(const uint8_t pub[32])
{
    for (auto &s : sessions)
        if (s.used && memcmp(s.pub, pub, 32) == 0)
            return &s;
    return nullptr;
}

bool MeshCoreAdmin::hasLiveSession(const uint8_t pub[32]) const
{
    for (const auto &s : sessions)
        if (s.used && memcmp(s.pub, pub, 32) == 0)
            return Throttle::isWithinTimespanMs(s.lastOkMs, SESSION_TTL_MS);
    return false;
}

void MeshCoreAdmin::noteSession(const uint8_t pub[32], uint8_t perms)
{
    Session *s = findSession(pub);
    if (!s) {
        Session *oldest = &sessions[0];
        for (auto &candidate : sessions) {
            if (!candidate.used) {
                oldest = &candidate;
                break;
            }
            if (candidate.lastOkMs < oldest->lastOkMs)
                oldest = &candidate;
        }
        s = oldest;
        *s = Session();
        memcpy(s->pub, pub, 32);
    }
    s->used = true;
    s->lastOkMs = Time::getMillis();
    s->perms = perms;
}

void MeshCoreAdmin::invalidateSession(const uint8_t pub[32])
{
    if (Session *s = findSession(pub))
        *s = Session();
}

/// Adds every known node the predicate accepts: the saved credentials first, then the ones only heard (a node in both is
/// the credential's). Counts them; the first is what a single match resolves to.
template <typename Predicate> void MeshCoreAdmin::collectMatches(Predicate matches, Match *out) const
{
    auto add = [out](const uint8_t pub[32], uint8_t type, const char *name) {
        if (out->count++ == 0) {
            memcpy(out->first.pub, pub, 32);
            out->first.type = type;
            setName(out->first.name, sizeof(out->first.name), name);
        }
    };
    for (size_t i = 0; i < credCount; i++)
        if (isAdminType(creds[i].type) && matches(creds[i].pub, creds[i].name))
            add(creds[i].pub, creds[i].type, creds[i].name);
    for (const Heard &h : heard)
        if (h.type != 0 && !findCredential(h.pub) && matches(h.pub, h.name))
            add(h.pub, h.type, h.name);
}

/// A target is, in this order: an 8 hex node number, an even-length 2-8 hex key prefix, or a name (case-insensitive). A
/// leading "!" is optional. More than one match is refused rather than guessed.
bool MeshCoreAdmin::resolveTarget(const char *arg, Target *out, bool *ambiguous) const
{
    *ambiguous = false;
    if (!arg || !arg[0] || !out)
        return false;

    const char *hex = arg[0] == '!' ? arg + 1 : arg;
    const size_t hexLen = strlen(hex);
    const bool isHexToken = isHex(hex, hexLen) && hexLen <= 8;

    Match match;
    if (isHexToken && hexLen == 8) {
        const uint32_t nodeNum = (uint32_t)strtoul(hex, nullptr, 16);
        collectMatches([nodeNum](const uint8_t pub[32], const char *) { return MeshCoreNodeStore<1>::nodeNumForKey(pub) == nodeNum; },
                       &match);
    }
    if (match.count == 0 && isHexToken && (hexLen & 1) == 0) {
        uint8_t prefix[4];
        const size_t prefixLen = hexLen / 2;
        for (size_t i = 0; i < prefixLen; i++) {
            const char pair[3] = {hex[i * 2], hex[i * 2 + 1], 0};
            prefix[i] = (uint8_t)strtoul(pair, nullptr, 16);
        }
        collectMatches([&](const uint8_t pub[32], const char *) { return memcmp(pub, prefix, prefixLen) == 0; }, &match);
    }
    if (match.count == 0)
        collectMatches([arg](const uint8_t *, const char *name) { return strcasecmp(name, arg) == 0; }, &match);

    if (match.count > 1) {
        *ambiguous = true;
        return false;
    }
    if (match.count == 0)
        return false;
    *out = match.first;
    return true;
}

void MeshCoreAdmin::finishWithEvent(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(event, sizeof(event), fmt, ap);
    va_end(ap);
    eventReady = true;
}

void MeshCoreAdmin::clearOperationLocked()
{
    phaseId = IDLE;
    attempt = 0;
    resent = false;
    commandTimestamp = 0;
    command[0] = '\0';
    target = Target();
    event[0] = '\0';
    eventReady = false;
}

#endif // MESHTASTIC_ENABLE_MESHCORE_ADMIN
