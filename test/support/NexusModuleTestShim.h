#pragma once
// The one class NexusModule.h befriends (test seam): runs the private command dispatcher and reads its reply, so native
// suites can check what a command line does without a radio or a phone.
#include "MeshTypes.h"
#include "NodeDB.h"
#include "mesh/generated/meshtastic/mesh.pb.h"
#include "modules/NexusModule.h"
#include <string.h>

namespace meshtastic
{

class NexusModuleTestShim : public NexusModule
{
  public:
    // A NexusModule only writes its vault when a suite asks for it: most check replies, not persistence.
    bool writesVault = false;
    bool saveVault() override { return writesVault ? NexusModule::saveVault() : true; }

    /// The first-boot store of a build made with the web builder.
    bool persistFirst() { return persistFirstVault(); }
    void setSecondaryKey(int slot, uint8_t fill) { memset(nexus_secondary_keys[slot - 1], fill, 32); }

    /// Runs `cmd` (a command body, after the root) as a command typed on this node's own phone, and returns the reply.
    const char *run(const char *cmd) { return run(cmd, ownPhonePacket()); }

    /// The same, for a command that arrived as `mp`
    const char *run(const char *cmd, const meshtastic_MeshPacket &mp)
    {
        dispatch(cmd, mp);
        runDeferredJobs();
        return replyMsg;
    }

    /// The same, answered over the mesh and not only on this node's phone: how a remote operator's command runs.
    const char *runFromMesh(const char *cmd, const meshtastic_MeshPacket &mp)
    {
        memset(replyMsg, 0, sizeof(replyMsg));
        handleNexusCommand(mp, cmd, false, 0, false);
        return replyMsg;
    }

    // The command alone, with the work it queued for runOnce() still pending.
    const char *dispatch(const char *cmd, const meshtastic_MeshPacket &mp = ownPhonePacket())
    {
        memset(replyMsg, 0, sizeof(replyMsg));
        handleNexusCommand(mp, cmd, false, 0, true);
        return replyMsg;
    }

    ProcessMessage receive(const meshtastic_MeshPacket &mp) { return handleReceived(mp); }

    int pendingJobs() const { return deferredJobCount; }
    const char *lastReply() const { return replyMsg; }
    void runPendingJobs() { runDeferredJobs(); }

    static meshtastic_MeshPacket ownPhonePacket()
    {
        meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
        mp.to = NODENUM_BROADCAST;
        mp.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
        return mp;
    }

    /// What the reply tail sends for a command that wrote nothing
    const char *replyForSilentCommand(const char *cmd)
    {
        memset(replyMsg, 0, sizeof(replyMsg));
        replySuppressed = false;
        finishNexusCommandReply(ownPhonePacket(), cmd, 0, true, pagingGeneration);
        return replyMsg;
    }

    const uint8_t *secondaryKey(int slot) const { return nexus_secondary_keys[slot - 1]; }
    bool scanActive() const { return netscan_active || clientscan_active; }

    NexusCronEntry &cronJob(int slot) { return cron_table[slot]; }
    bool storeCronRunForTest(int slot) { return storeCronRun(slot); }
    void restoreCronRunsForTest() { restoreCronRuns(); }

    void setHibernatingForTest(bool hibernating) { is_hibernating = hibernating; }
    bool hibernating() const { return is_hibernating; }
    void evaluateVoltRules() { runVoltageAutomations(); }
    void runVoltCommand(const char *command) { runRuleCommand(command); }
    int32_t runOncePass() { return runOnce(); }

    /// The LoRa settings waiting to be applied, or nullptr
    const meshtastic_Config_LoRaConfig *stagedLoRa() const
    {
        return pendingLoRaConfig ? &pendingConfig.payload_variant.lora : nullptr;
    }
    void dropStagedLoRa() { pendingLoRaConfig = false; }
    void endFreqScan()
    {
        if (freqscan_active)
            config.lora = freqscan_backup;
        freqscan_active = noise_sampling_active = false;
    }
    const char *pagedText() const { return paging_buf; }
};

} // namespace meshtastic
