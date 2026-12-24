// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#include "modules/NexusCronState.h"
#include "FSCommon.h"
#include "SPILock.h"
#include "SafeFile.h"
#include "concurrency/LockGuard.h"
#include "configuration.h"
#include <string.h>

namespace meshtastic::nexus
{
namespace
{
constexpr const char *CRON_FILE = "/prefs/nexuscron.dat";
constexpr uint32_t CRON_MAGIC = 0x314E5243; // "CRN1"
} // namespace

uint32_t cronJobKey(uint8_t mode, uint32_t value, const char *command)
{
    // FNV-1a
    uint32_t hash = 2166136261u;
    auto add = [&hash](uint8_t byte) { hash = (hash ^ byte) * 16777619u; };
    add(mode);
    for (int shift = 0; shift < 32; shift += 8)
        add((uint8_t)(value >> shift));
    for (; *command; command++)
        add((uint8_t)*command);
    return hash ? hash : 1;
}

void loadCronStamps(CronStamp (&stamps)[CRON_JOBS])
{
    memset(stamps, 0, sizeof(stamps));
#ifdef FSCom
    concurrency::LockGuard guard(spiLock);
    auto in = FSCom.open(CRON_FILE, FILE_O_READ);
    if (!in)
        return;
    uint32_t magic = 0;
    if (in.read((uint8_t *)&magic, sizeof(magic)) != (int)sizeof(magic) || magic != CRON_MAGIC ||
        in.read((uint8_t *)stamps, sizeof(stamps)) != (int)sizeof(stamps))
        memset(stamps, 0, sizeof(stamps));
    in.close();
#endif
}

bool saveCronStamps(const CronStamp (&stamps)[CRON_JOBS])
{
#ifdef FSCom
    SafeFile out(CRON_FILE, true);
    out.write((const uint8_t *)&CRON_MAGIC, sizeof(CRON_MAGIC));
    out.write((const uint8_t *)stamps, sizeof(stamps));
    return out.close();
#else
    (void)stamps;
    return false;
#endif
}
} // namespace meshtastic::nexus
