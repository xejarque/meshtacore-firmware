// SPDX-License-Identifier: AGPL-3.0-only
#include "modules/NexusOxiBackupCommand.h"
#include "NodeDB.h"
#include "mesh/OxiBackupStore.h"
#include "modules/NexusRuntime.h"
#include <memory>
#include <new>
#include <stdio.h>
#include <strings.h>

namespace meshtastic::nexus
{
namespace
{

constexpr const char *TAG = "MESHTACORE OXIBACKUP";

enum class Action : uint8_t { Show, Write, AskRestore, Restore, Invalid };

Action parseAction(const char *args)
{
    char a1[12] = {0}, a2[12] = {0}, extra[2] = {0};
    const int n = sscanf(args, "%11s %11s %1s", a1, a2, extra);
    if (n <= 0)
        return Action::Show;
    if (n == 1 && strcasecmp(a1, "NOW") == 0)
        return Action::Write;
    if (n == 1 && strcasecmp(a1, "RESTORE") == 0)
        return Action::AskRestore;
    if (n == 2 && strcasecmp(a1, "RESTORE") == 0 && strcasecmp(a2, "CONFIRM") == 0)
        return Action::Restore;
    return Action::Invalid;
}

void writeBackup(char *reply, size_t cap)
{
    uint32_t seq = 0;
    size_t bytes = 0;
    switch (oxibackup::writeNow(&seq, &bytes)) {
    case oxibackup::WriteResult::Written:
        snprintf(reply, cap, "%s: #%u written (%u/%u B)", TAG, (unsigned)seq, (unsigned)bytes, (unsigned)oxibackup::PAGE_LEN);
        break;
    case oxibackup::WriteResult::Unchanged:
        snprintf(reply, cap, "%s: #%u already holds these settings, not rewritten", TAG, (unsigned)seq);
        break;
    case oxibackup::WriteResult::Frozen:
        snprintf(reply, cap, "%s: FREEZE is on, not written", TAG);
        break;
    case oxibackup::WriteResult::Locked:
        snprintf(reply, cap, "%s: encrypted storage is on, keys stay out of plain flash", TAG);
        break;
    case oxibackup::WriteResult::NoMemory:
        snprintf(reply, cap, "%s: not written, could not read all it keeps", TAG);
        break;
    default:
        snprintf(reply, cap, "%s: write failed (read-back did not match)", TAG);
        break;
    }
}

/// Appends printf output at `*used`, never past `cap`
template <typename... Args> void append(char *reply, size_t cap, int *used, const char *fmt, Args... args)
{
    if (*used >= 0 && (size_t)*used < cap)
        *used += snprintf(reply + *used, cap - *used, fmt, args...);
}

void showBackup(const oxibackup::Backup &b, char *reply, size_t cap)
{
    int used =
        snprintf(reply, cap, "%s: #%u %u/%u B\n!%08x [%s] key %s\n%u ch, %u bonds", TAG, (unsigned)b.sequence, (unsigned)b.bytes,
                 (unsigned)oxibackup::PAGE_LEN, (unsigned)b.nodeNum, b.owner.short_name, b.nodeMatchesKey() ? "ok" : "MISMATCH",
                 (unsigned)b.channels.channels_count, (unsigned)(b.bondsLen >= 4 ? (b.bondsLen - 4) / 34 : 0));
    if (b.nexusLeftOut)
        append(reply, cap, &used, "\nNexus vault NOT KEPT (too large)");
    else if (b.nexusLen && !isOurVault(b.nexusVault, b.nexusLen))
        append(reply, cap, &used, "\nNexus vault %u B, not ours: not restored", (unsigned)b.nexusLen);
    else
        append(reply, cap, &used, "\nNexus vault %u B", (unsigned)b.nexusLen);
    if (b.oxiLen || b.oxiLeftOut)
        append(reply, cap, &used, "\nOxi vault %u B (OxiMesh only)", (unsigned)b.oxiLen);
    if (b.bondsLeftOut)
        append(reply, cap, &used, "\nBLE bonds NOT KEPT (too many)");
    if (b.fieldsDefaulted)
        append(reply, cap, &used, "\nsome settings restore as defaults");
}

void askRestore(const oxibackup::Backup &b, char *reply, size_t cap)
{
    snprintf(reply, cap, "%s: restore #%u (!%08x [%s], %u ch) over the\ncurrent settings and reboot? OXIBACKUP RESTORE CONFIRM",
             TAG, (unsigned)b.sequence, (unsigned)b.nodeNum, b.owner.short_name, (unsigned)b.channels.channels_count);
}

/// True when the restored settings are on disk, so the node can reboot into them
bool restoreBackup(const oxibackup::Backup &b, char *reply, size_t cap)
{
    if (oxibackup::writesFrozen()) {
        snprintf(reply, cap, "%s: FREEZE is on, not restored", TAG);
        return false;
    }
    oxibackup::apply(b, oxibackup::Parts::all());
    const bool vault = oxibackup::restoreNexusVault(b);
    if (!nodeDB->saveToDisk(SEGMENT_CONFIG | SEGMENT_CHANNELS | SEGMENT_DEVICESTATE)) {
        snprintf(reply, cap, "%s: #%u not saved, not rebooting", TAG, (unsigned)b.sequence);
        return false;
    }
    snprintf(reply, cap, "%s: #%u restored%s, rebooting", TAG, (unsigned)b.sequence, vault ? " with the Nexus vault" : "");
    return true;
}

} // namespace

void runOxiBackupCommand(const char *args, char *reply, size_t cap, bool *rebootNeeded)
{
    *rebootNeeded = false;
    const Action action = parseAction(args);
    if (!oxibackup::supported()) {
        snprintf(reply, cap, "%s: no backup page on this board", TAG);
        return;
    }
    if (action == Action::Invalid) {
        snprintf(reply, cap, "%s: usage OXIBACKUP [NOW|RESTORE [CONFIRM]]", TAG);
        return;
    }
    if (action == Action::Write) {
        writeBackup(reply, cap);
        return;
    }
    std::unique_ptr<oxibackup::Backup> b(new (std::nothrow) oxibackup::Backup());
    if (!b) {
        snprintf(reply, cap, "%s: out of memory", TAG);
        return;
    }
    const oxibackup::Error err = oxibackup::read(*b);
    if (err != oxibackup::Error::None) {
        snprintf(reply, cap, "%s: no valid backup (%s)", TAG, oxibackup::errorName(err));
        return;
    }
    if (action == Action::Show) {
        showBackup(*b, reply, cap);
    } else if (action == Action::AskRestore) {
        askRestore(*b, reply, cap);
    } else {
        *rebootNeeded = restoreBackup(*b, reply, cap);
    }
}

void describeOxiBackup(char *out, size_t cap)
{
    if (!oxibackup::supported()) {
        snprintf(out, cap, "Oxi Backup: none on this board");
        return;
    }
    std::unique_ptr<oxibackup::Backup> b(new (std::nothrow) oxibackup::Backup());
    if (!b) {
        snprintf(out, cap, "Oxi Backup: out of memory");
        return;
    }
    const oxibackup::Error err = oxibackup::read(*b);
    if (err == oxibackup::Error::None)
        snprintf(out, cap, "Oxi Backup: #%u, %u/%u B", (unsigned)b->sequence, (unsigned)b->bytes, (unsigned)oxibackup::PAGE_LEN);
    else
        snprintf(out, cap, "Oxi Backup: %s", oxibackup::errorName(err));
}

} // namespace meshtastic::nexus
