#pragma once
// The one class NexusModule.h befriends (test seam): runs the private command dispatcher and reads its reply, so native
// suites can check what a command line does without a radio or a phone.
#include "MeshTypes.h"
#include "mesh/generated/meshtastic/mesh.pb.h"
#include "modules/NexusModule.h"
#include <string.h>

namespace meshtastic
{

class NexusModuleTestShim : public NexusModule
{
  public:
    // A NexusModule never writes its vault here: the suites check replies, not persistence.
    bool saveVault() override { return true; }

    /// Runs `cmd` (a command body, after the root) as a command typed on this node's own phone, and returns the reply.
    const char *run(const char *cmd)
    {
        meshtastic_MeshPacket mp = meshtastic_MeshPacket_init_zero;
        mp.to = NODENUM_BROADCAST;
        mp.decoded.portnum = meshtastic_PortNum_TEXT_MESSAGE_APP;
        memset(replyMsg, 0, sizeof(replyMsg));
        handleNexusCommand(mp, cmd, false, 0, true);
        return replyMsg;
    }
};

} // namespace meshtastic
