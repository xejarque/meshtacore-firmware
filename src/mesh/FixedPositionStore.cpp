// SPDX-License-Identifier: AGPL-3.0-only
// See LICENSE for the full license text.
#include "FixedPositionStore.h"
#include "FSCommon.h"
#include "SPILock.h"
#include "SafeFile.h"
#include "concurrency/LockGuard.h"
#include "configuration.h"
#include <string.h>

namespace FixedPositionStore
{
const char *const FILE_NAME = "/prefs/fixedpos.dat";

namespace
{
constexpr uint32_t MAGIC = 0x31504658; // "XFP1"

struct Record {
    uint32_t magic;
    int32_t latitude;
    int32_t longitude;
    int32_t altitude;
};
static_assert(sizeof(Record) == 16, "stored on flash");

#ifdef FSCom
bool readRecord(Record &out)
{
    concurrency::LockGuard guard(spiLock);
    auto in = FSCom.open(FILE_NAME, FILE_O_READ);
    if (!in)
        return false;
    const bool ok = in.read((uint8_t *)&out, sizeof(out)) == (int)sizeof(out);
    in.close();
    return ok && out.magic == MAGIC && (out.latitude != 0 || out.longitude != 0);
}
#endif
} // namespace

bool load(meshtastic_Position &out)
{
#ifdef FSCom
    Record stored;
    if (!readRecord(stored))
        return false;
    out = meshtastic_Position_init_default;
    out.has_latitude_i = out.has_longitude_i = out.has_altitude = true;
    out.latitude_i = stored.latitude;
    out.longitude_i = stored.longitude;
    out.altitude = stored.altitude;
    out.location_source = meshtastic_Position_LocSource_LOC_MANUAL;
    return true;
#else
    (void)out;
    return false;
#endif
}

bool sync(bool fixed, const meshtastic_Position &position)
{
#ifdef FSCom
    if (!fixed) {
        concurrency::LockGuard guard(spiLock);
        return !FSCom.exists(FILE_NAME) || FSCom.remove(FILE_NAME);
    }
    // Fixed, but the position is not known yet: keep what is stored.
    if (position.latitude_i == 0 && position.longitude_i == 0)
        return true;
    const Record wanted = {MAGIC, position.latitude_i, position.longitude_i, position.altitude};
    Record stored;
    if (readRecord(stored) && memcmp(&stored, &wanted, sizeof(wanted)) == 0)
        return true;
    SafeFile out(FILE_NAME, true);
    out.write((const uint8_t *)&wanted, sizeof(wanted));
    return out.close();
#else
    (void)fixed;
    (void)position;
    return true;
#endif
}
} // namespace FixedPositionStore
