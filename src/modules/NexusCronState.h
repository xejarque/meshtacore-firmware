// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#pragma once

#include <stddef.h>
#include <stdint.h>

/// When each wall-clock CRON job last ran, kept on flash apart from the vault. The vault is only written by SAVE, so a job whose
/// command reboots the node ("CRON ADD SCH 04:00 REBOOT") was due again after every boot and rebooted it for ever.
namespace meshtastic::nexus
{
constexpr size_t CRON_JOBS = 8;

struct CronStamp {
    uint32_t job;     // cronJobKey(), 0: empty
    uint32_t lastRun; // Unix time
};

/// Identifies a job by what it does, so a stamp never applies to another job that later takes the same slot. Never 0.
uint32_t cronJobKey(uint8_t mode, uint32_t value, const char *command);

/// All-empty stamps when there is no file or it is damaged.
void loadCronStamps(CronStamp (&stamps)[CRON_JOBS]);
bool saveCronStamps(const CronStamp (&stamps)[CRON_JOBS]);
} // namespace meshtastic::nexus
