// Unit tests for nexus::writeVault and nexus::adoptKeys in src/modules/NexusRuntime.h, and for the first vault a web builder
// build stores (NexusModule::persistFirstVault).
//
// Why the first vault matters: the Nexus settings chosen in the builder live only in that firmware. Without a vault, an
// update to a stock release loses them, master key included, and the operator of a remote node loses access through it.
// Regressions guarded: the first vault not reaching flash; a later boot replacing a vault, readable or damaged, that is
// already there; a master key overwriting an operator's secondary key.
//
// Also here, what is kept apart from the vault and must outlive a reboot too: the CRON runs (NexusCronState.cpp) and the fixed
// position (FixedPositionStore.cpp).
//
// The hop masks go through loadVault() with the only valid relation, limit <= start. It was checked the other way round, so a
// saved "5 3" came back as 5/7, which other nodes drop.
//
// Why it matters: the vault is written to /nexus.bin.tmp, read back and renamed over /nexus.bin. On a 28 KB LittleFS
// (nRF52) a tmp left behind by a failed save holds blocks that every other save (nodes, config) then lacks.
//
// Regressions guarded: a failed readback or rename that leaves /nexus.bin.tmp on disk; a successful save that leaves
// anything but /nexus.bin; a failed save that touches the previous /nexus.bin.
#include "modules/NexusRuntime.h"

#include "FSCommon.h"
#include "FixedPositionStore.h"
#include "NodeDB.h"
#include "TestUtil.h"
#include "support/NexusModuleTestShim.h"
#include <Arduino.h>
#include <map>
#include <string>
#include <unity.h>
#include <vector>

namespace
{
enum Mode { READ, WRITE };

struct FakeFs;

struct FakeFile {
    FakeFs *fs = nullptr;
    std::string path;
    size_t pos = 0;
    explicit operator bool() const { return fs != nullptr; }
    size_t write(const uint8_t *bytes, size_t size);
    int read();
    size_t size() const;
    void close() {}
};

// In-memory filesystem with switches to make the write short, the readback differ or the rename fail.
struct FakeFs {
    std::map<std::string, std::vector<uint8_t>> files;
    bool shortWrite = false;
    bool corruptReadback = false;
    bool failRename = false;

    bool exists(const char *path) const { return files.count(path) != 0; }
    bool remove(const char *path) { return files.erase(path) != 0; }
    FakeFile open(const char *path, Mode mode)
    {
        if (mode == WRITE)
            files[path].clear();
        else if (!exists(path))
            return FakeFile();
        FakeFile f;
        f.fs = this;
        f.path = path;
        return f;
    }
    bool rename(const char *from, const char *to)
    {
        if (failRename || !exists(from))
            return false;
        files[to] = files[from];
        files.erase(from);
        return true;
    }
};

size_t FakeFile::write(const uint8_t *bytes, size_t size)
{
    const size_t kept = fs->shortWrite ? size / 2 : size;
    fs->files[path].insert(fs->files[path].end(), bytes, bytes + kept);
    return kept;
}

int FakeFile::read()
{
    const std::vector<uint8_t> &data = fs->files[path];
    if (pos >= data.size())
        return -1;
    const uint8_t byte = data[pos++];
    return fs->corruptReadback ? (uint8_t)(byte ^ 0xFF) : byte;
}

size_t FakeFile::size() const
{
    return fs->files[path].size();
}

const uint8_t kImage[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
const std::vector<uint8_t> kPrevious = {0xAA, 0xBB};

bool save(FakeFs &fs)
{
    return meshtastic::nexus::writeVault(fs, kImage, sizeof(kImage), READ, WRITE);
}

void assertFailedCleanly(FakeFs &fs)
{
    TEST_ASSERT_FALSE(fs.exists("/nexus.bin.tmp"));
    TEST_ASSERT_TRUE(fs.files["/nexus.bin"] == kPrevious);
}
} // namespace

void setUp() {}
void tearDown() {}

void test_a_good_save_leaves_only_the_vault()
{
    FakeFs fs;
    fs.files["/nexus.bin"] = kPrevious;
    TEST_ASSERT_TRUE(save(fs));
    TEST_ASSERT_FALSE(fs.exists("/nexus.bin.tmp"));
    TEST_ASSERT_EQUAL_MEMORY(kImage, fs.files["/nexus.bin"].data(), sizeof(kImage));
}

void test_a_short_write_removes_the_tmp()
{
    FakeFs fs;
    fs.files["/nexus.bin"] = kPrevious;
    fs.shortWrite = true;
    TEST_ASSERT_FALSE(save(fs));
    assertFailedCleanly(fs);
}

void test_a_failed_readback_removes_the_tmp()
{
    FakeFs fs;
    fs.files["/nexus.bin"] = kPrevious;
    fs.corruptReadback = true;
    TEST_ASSERT_FALSE(save(fs));
    assertFailedCleanly(fs);
}

void test_a_failed_rename_removes_the_tmp()
{
    FakeFs fs;
    fs.files["/nexus.bin"] = kPrevious;
    fs.failRename = true;
    TEST_ASSERT_FALSE(save(fs));
    assertFailedCleanly(fs);
}

void test_a_stale_tmp_is_replaced()
{
    FakeFs fs;
    fs.files["/nexus.bin.tmp"] = {0x01, 0x02, 0x03};
    TEST_ASSERT_TRUE(save(fs));
    TEST_ASSERT_FALSE(fs.exists("/nexus.bin.tmp"));
    TEST_ASSERT_EQUAL_UINT32(sizeof(kImage), fs.files["/nexus.bin"].size());
}

static bool allBytes(const uint8_t *key, uint8_t value)
{
    for (int i = 0; i < 32; i++)
        if (key[i] != value)
            return false;
    return true;
}

void test_the_first_vault_brings_the_build_settings_back_on_the_next_boot()
{
    FSCom.remove("/nexus.bin");
    meshtastic::NexusModuleTestShim firstBoot;
    firstBoot.writesVault = true;
    firstBoot.setSecondaryKey(2, 0x5A);
    TEST_ASSERT_TRUE(firstBoot.persistFirst());
    TEST_ASSERT_TRUE(FSCom.exists("/nexus.bin"));

    meshtastic::NexusModuleTestShim nextBoot;
    TEST_ASSERT_TRUE(allBytes(nextBoot.secondaryKey(2), 0x5A));
    FSCom.remove("/nexus.bin");
}

void test_the_hop_masks_come_back_with_the_limit_never_above_the_start()
{
    FSCom.remove("/nexus.bin");
    meshtastic::NexusModuleTestShim before;
    before.writesVault = true;
    before.hop_mask_start = 5;
    before.hop_mask_limit = 3;
    before.nexus_per_ch_hopmask[1].start = 6;
    before.nexus_per_ch_hopmask[1].limit = 2;
    before.nexus_per_port_hopmask[1].start = 4;
    before.nexus_per_port_hopmask[1].limit = 4;
    // Accepted by earlier versions
    before.nexus_per_ch_hopmask[2].start = 3;
    before.nexus_per_ch_hopmask[2].limit = 7;
    before.nexus_per_port_hopmask[2].start = 0;
    before.nexus_per_port_hopmask[2].limit = 7;
    TEST_ASSERT_TRUE(before.saveVault());

    meshtastic::NexusModuleTestShim after;
    TEST_ASSERT_EQUAL_UINT8(5, after.hop_mask_start);
    TEST_ASSERT_EQUAL_UINT8(3, after.hop_mask_limit);
    TEST_ASSERT_EQUAL_UINT8(6, after.nexus_per_ch_hopmask[1].start);
    TEST_ASSERT_EQUAL_UINT8(2, after.nexus_per_ch_hopmask[1].limit);
    TEST_ASSERT_EQUAL_UINT8(4, after.nexus_per_port_hopmask[1].limit);
    TEST_ASSERT_EQUAL_UINT8(3, after.nexus_per_ch_hopmask[2].limit);
    TEST_ASSERT_EQUAL_UINT8(0, after.nexus_per_port_hopmask[2].limit);
    FSCom.remove("/nexus.bin");
}

void test_an_existing_vault_is_never_replaced()
{
    const uint8_t damaged[] = {'?', 1, 2, 3};
    FSCom.remove("/nexus.bin");
    File f = FSCom.open("/nexus.bin", FILE_O_WRITE);
    f.write(damaged, sizeof(damaged));
    f.close();

    meshtastic::NexusModuleTestShim boot;
    boot.writesVault = true;
    TEST_ASSERT_FALSE(boot.persistFirst());
    f = FSCom.open("/nexus.bin", FILE_O_READ);
    TEST_ASSERT_EQUAL_UINT32(sizeof(damaged), f.size());
    f.close();
    FSCom.remove("/nexus.bin");
}

void test_master_keys_take_free_slots_only()
{
    uint8_t slots[4][32] = {};
    memset(slots[0], 1, 32);
    memset(slots[2], 2, 32);
    uint8_t held[32], fresh[32], second[32], noRoom[32];
    memset(held, 2, 32);
    memset(fresh, 3, 32);
    memset(second, 4, 32);
    memset(noRoom, 5, 32);
    const uint8_t *keys[] = {held, fresh, second, noRoom};
    meshtastic::nexus::adoptKeys(slots, keys, 4);
    const uint8_t expected[4] = {1, 3, 2, 4};
    for (int i = 0; i < 4; i++)
        TEST_ASSERT_TRUE(allBytes(slots[i], expected[i]));
}

// The vault is only written by SAVE. Regression guard: a daily REBOOT, or a one-shot job, was due again after every boot, so
// the node rebooted without end.
void test_a_cron_job_that_ran_is_not_due_again_after_a_reboot()
{
    using meshtastic::nexus::dailyDue;
    constexpr uint32_t NOW = 1800000000;
    meshtastic::NexusModuleTestShim boot;
    auto daily = boot.cronJob(0) = {1, 1, NOW % 86400, NOW - 86400, "REBOOT"};
    auto once = boot.cronJob(1) = {1, 2, NOW, NOW - 100, "REBOOT"};
    boot.cronJob(0).last_run = boot.cronJob(1).last_run = NOW;
    TEST_ASSERT_TRUE(boot.storeCronRunForTest(0));
    TEST_ASSERT_TRUE(boot.storeCronRunForTest(1));

    // What the vault still says after the reboot
    boot.cronJob(0) = daily;
    boot.cronJob(1) = once;
    TEST_ASSERT_TRUE(dailyDue(NOW + 60, daily.value, boot.cronJob(0).last_run));
    boot.restoreCronRunsForTest();
    TEST_ASSERT_FALSE(dailyDue(NOW + 60, daily.value, boot.cronJob(0).last_run));
    TEST_ASSERT_TRUE(dailyDue(NOW + 86400, daily.value, boot.cronJob(0).last_run));
    TEST_ASSERT_EQUAL_UINT8(0, boot.cronJob(1).active);

    // Another job in the same slot has not run
    boot.cronJob(0) = {1, 1, NOW % 86400, NOW - 86400, "ADVERT"};
    boot.restoreCronRunsForTest();
    TEST_ASSERT_EQUAL_UINT32(NOW - 86400, boot.cronJob(0).last_run);
    FSCom.remove("/prefs/nexuscron.dat");
}

void test_a_run_stamped_with_a_wrong_clock_does_not_hold_a_daily_job()
{
    TEST_ASSERT_TRUE(meshtastic::nexus::dailyDue(1800000000, 0, 1800000000 + 30 * 86400));
}

// Boards built without the position database lost their fixed position on every reboot.
void test_a_fixed_position_is_stored_until_it_is_no_longer_fixed()
{
    meshtastic_Position set = meshtastic_Position_init_default, got = meshtastic_Position_init_default;
    TEST_ASSERT_TRUE(FixedPositionStore::sync(false, set));
    TEST_ASSERT_FALSE(FixedPositionStore::load(got));
    set.latitude_i = 413851000;
    set.longitude_i = -21734000;
    set.altitude = 2648;
    TEST_ASSERT_TRUE(FixedPositionStore::sync(true, set));
    // Position not known yet, as early in a boot: what is stored stays.
    TEST_ASSERT_TRUE(FixedPositionStore::sync(true, meshtastic_Position_init_default));
    TEST_ASSERT_TRUE(FixedPositionStore::load(got));
    TEST_ASSERT_EQUAL_INT32(set.latitude_i, got.latitude_i);
    TEST_ASSERT_EQUAL_INT32(set.longitude_i, got.longitude_i);
    TEST_ASSERT_EQUAL_INT32(set.altitude, got.altitude);
    TEST_ASSERT_TRUE(got.has_latitude_i && got.has_longitude_i);
    TEST_ASSERT_TRUE(FixedPositionStore::sync(false, set));
    TEST_ASSERT_FALSE(FSCom.exists(FixedPositionStore::FILE_NAME));
}

void setup()
{
    initializeTestEnvironment();
    nodeDB = new NodeDB();
    UNITY_BEGIN();
    RUN_TEST(test_a_good_save_leaves_only_the_vault);
    RUN_TEST(test_a_short_write_removes_the_tmp);
    RUN_TEST(test_a_failed_readback_removes_the_tmp);
    RUN_TEST(test_a_failed_rename_removes_the_tmp);
    RUN_TEST(test_a_stale_tmp_is_replaced);
    RUN_TEST(test_the_first_vault_brings_the_build_settings_back_on_the_next_boot);
    RUN_TEST(test_the_hop_masks_come_back_with_the_limit_never_above_the_start);
    RUN_TEST(test_an_existing_vault_is_never_replaced);
    RUN_TEST(test_master_keys_take_free_slots_only);
    RUN_TEST(test_a_cron_job_that_ran_is_not_due_again_after_a_reboot);
    RUN_TEST(test_a_run_stamped_with_a_wrong_clock_does_not_hold_a_daily_job);
    RUN_TEST(test_a_fixed_position_is_stored_until_it_is_no_longer_fixed);
    exit(UNITY_END());
}

void loop() {}
