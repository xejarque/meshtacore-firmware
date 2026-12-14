// SPDX-License-Identifier: AGPL-3.0-only
//
// Work a command asks for that runOnce() does at top level, instead of the command dispatcher: router sends, a trace, the
// config backup and a command inside another. The dispatcher runs about 2 KB deep, and a send from there loops broadcasts
// back through every module on top of it. Adapted from Jentastic 2.8.302, which keeps this in NexusCommands.cpp.

#include "MeshService.h"
#include "NodeDB.h"
#include "Router.h"
#include "concurrency/LockGuard.h"
#include "configuration.h"
#include "modules/AdminModule.h"
#include "modules/NexusModule.h"
#include "modules/TraceRouteModule.h"
#if !MESHTASTIC_EXCLUDE_GPS
#include "modules/PositionModule.h"
#endif
#include <stdlib.h>
#include <string.h>

using namespace meshtastic;

namespace
{

const char *saveConfigBackup()
{
    return nodeDB->backupPreferences(meshtastic_AdminMessage_BackupLocation_FLASH) ? "MESHTACORE: Config snapshot saved to Flash."
                                                                                   : "MESHTACORE: Backup save failed.";
}

} // namespace

bool NexusModule::deferJob(const DeferredJob &job)
{
    {
        concurrency::LockGuard guard(&deferredJobLock);
        if (deferredJobCount >= kDeferredJobSlots)
            return false;
        deferredJobs[(deferredJobHead + deferredJobCount) % kDeferredJobSlots] = job;
        deferredJobCount++;
    }
    setIntervalFromNow(0);
    return true;
}

bool NexusModule::deferSend(meshtastic_MeshPacket *packet)
{
    DeferredJob job;
    job.packet = packet;
    if (deferJob(job))
        return true;
    LOG_WARN("MTC: command queue full, packet 0x%08x dropped", packet->id);
    packetPool.release(packet);
    return false;
}

bool NexusModule::deferCommand(const meshtastic_MeshPacket &request, const char *command, bool isBroadcast, uint32_t replyId,
                               bool toPhoneOnly, int depth)
{
    DeferredJob job;
    job.kind = DeferredKind::Command;
    job.packet = packetPool.allocCopy(request, 0);
    job.command = strdup(command);
    job.replyId = replyId;
    job.depth = static_cast<uint8_t>(depth);
    job.isBroadcast = isBroadcast;
    job.toPhoneOnly = toPhoneOnly;
    if (job.packet && job.command && deferJob(job))
        return true;
    LOG_WARN("MTC: nested command not queued (memory or queue full)");
    if (job.packet)
        packetPool.release(job.packet);
    free(job.command);
    return false;
}

// One job at a time and outside the lock, so that a job may queue another.
void NexusModule::runDeferredJobs()
{
    for (;;) {
        DeferredJob job;
        {
            concurrency::LockGuard guard(&deferredJobLock);
            if (deferredJobCount == 0)
                return;
            job = deferredJobs[deferredJobHead];
            deferredJobHead = (deferredJobHead + 1) % kDeferredJobSlots;
            deferredJobCount--;
        }
        runDeferredJob(job);
    }
}

void NexusModule::runDeferredJob(const DeferredJob &job)
{
    switch (job.kind) {
    case DeferredKind::Packet:
        if (service)
            service->sendToMesh(job.packet);
        else
            packetPool.release(job.packet);
        break;
    case DeferredKind::Command:
        handleNexusCommand(*job.packet, job.command, job.isBroadcast, job.replyId, job.toPhoneOnly, job.depth);
        packetPool.release(job.packet);
        free(job.command);
        break;
    case DeferredKind::Position:
#if !MESHTASTIC_EXCLUDE_GPS
        if (positionModule)
            positionModule->sendOurPosition(job.node, false, job.channel);
#endif
        break;
    case DeferredKind::Trace:
        startDeferredTrace(job);
        break;
    case DeferredKind::BackupSave:
        replyFromDeferredJob(job, saveConfigBackup());
        break;
    case DeferredKind::BackupLoad:
        restoreDeferredBackup(job);
        break;
    }
}

void NexusModule::startDeferredTrace(const DeferredJob &job)
{
    char message[NEXUS_MAX_REPLY];
    if (traceRouteModule && traceRouteModule->startTraceRoute(job.node)) {
        snprintf(message, sizeof(message), "MESHTACORE: Starting trace to !%08x...", job.node);
    } else {
        trace_active = false;
        trace_reply_to = 0;
        if (traceRouteModule)
            traceRouteModule->setNexusTraceCallback(nullptr);
        snprintf(message, sizeof(message), "MESHTACORE: Trace failed to start");
    }
    replyFromDeferredJob(job, message);
}

// A member: AdminModule::reboot() is open to NexusModule only.
void NexusModule::restoreDeferredBackup(const DeferredJob &job)
{
    constexpr int segments = SEGMENT_DEVICESTATE | SEGMENT_CONFIG | SEGMENT_MODULECONFIG | SEGMENT_CHANNELS;
    if (!nodeDB->restorePreferences(meshtastic_AdminMessage_BackupLocation_FLASH, segments)) {
        replyFromDeferredJob(job, "MESHTACORE: BLOAD Error - Backup not found or invalid.");
        return;
    }
    if (adminModule)
        adminModule->reboot(5); // seconds: time for this reply to leave
    replyFromDeferredJob(job, "MESHTACORE: Config restored. Rebooting...");
}

void NexusModule::replyFromDeferredJob(const DeferredJob &job, const char *message)
{
    sendReply(job.reply, message, strlen(message));
}
