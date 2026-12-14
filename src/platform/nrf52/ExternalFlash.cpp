// SPDX-License-Identifier: AGPL-3.0-only
// Copyright (C) 2026 Jennifer Sanchez

#include "ExternalFlash.h"

#if NEXUS_ENABLE_EXTERNAL_FLASH && defined(ARCH_NRF52)

#include "DebugConfiguration.h"
#include "UptimeClock.h"
#include "mesh/Throttle.h"
#include <Arduino.h>
#include <cstdint>
#include <cstring>
#include <nrfx_qspi.h>

namespace nexus::extflash
{
namespace
{
constexpr uint32_t PROG_SIZE = 256;
constexpr uint32_t IDLE_SLEEP_MS = 5000;
constexpr uint32_t ERASE_TIMEOUT_MS = 500;
constexpr uint32_t EXIT_POWER_DOWN_US = 50;
constexpr uint8_t CMD_WRITE_ENABLE = 0x06;
constexpr uint8_t CMD_READ_STATUS = 0x05;
constexpr uint8_t CMD_SECTOR_ERASE = 0x20;
constexpr uint8_t CMD_DEEP_POWER_DOWN = 0xB9;
constexpr uint8_t CMD_RELEASE_POWER_DOWN = 0xAB;
constexpr uint8_t STATUS_BUSY = 0x01;
uint32_t lastUseMs = 0;

bool tried = false;
bool qspiInited = false;
bool probedReady = false;
uint32_t jedecId = 0;
uint32_t flashBytes = 0;
uint8_t progBounce[PROG_SIZE] __attribute__((aligned(4)));

bool cinstr(uint8_t opcode, uint8_t *rx, uint8_t rxLen, const uint8_t *tx = nullptr, uint8_t txLen = 0)
{
    nrf_qspi_cinstr_conf_t c = {};
    c.opcode = opcode;
    c.length = (nrf_qspi_cinstr_len_t)((rxLen > txLen ? rxLen : txLen) + 1);
    // WP#/HOLD# sit on IO2/IO3 and must stay deasserted.
    c.io2_level = true;
    c.io3_level = true;
    c.wipwait = false;
    c.wren = false;
    return nrfx_qspi_cinstr_xfer(&c, tx, rx) == NRFX_SUCCESS;
}

// nrfx's own busy check reads the status with HOLD# low, so it may never see the chip: poll with ours, bounded.
bool waitReady(uint32_t timeoutMs)
{
    const uint32_t start = Time::getMillis();
    uint8_t status = STATUS_BUSY;
    while (cinstr(CMD_READ_STATUS, &status, 1) && (status & STATUS_BUSY)) {
        if (!Throttle::isWithinTimespanMs(start, timeoutMs))
            return false;
        yield();
    }
    return !(status & STATUS_BUSY);
}

bool probe()
{
    uint8_t id[3] = {};
    if (!cinstr(0x9F, id, 3)) {
        LOG_WARN("ExtFlash: JEDEC read failed");
        probedReady = false;
        return false;
    }
    jedecId = ((uint32_t)id[0] << 16) | ((uint32_t)id[1] << 8) | id[2];
    flashBytes = (id[2] < 32) ? (1UL << id[2]) : 0;
    probedReady = (id[0] != 0x00 && id[0] != 0xFF);
    LOG_INFO("ExtFlash: JEDEC=%06lX size=%luKB", (unsigned long)jedecId, (unsigned long)(flashBytes / 1024));
    return probedReady;
}

bool initQspi()
{
    lastUseMs = Time::getMillis();
    if (qspiInited)
        return true;

#ifndef PIN_QSPI_SCK
#error "NEXUS_ENABLE_EXTERNAL_FLASH requires PIN_QSPI_* in the variant"
#endif

#ifdef PIN_QSPI_POWER
    // Switched 3V3 rail on the X1; the part answers JEDEC only after it settles.
    pinMode(PIN_QSPI_POWER, OUTPUT);
    digitalWrite(PIN_QSPI_POWER, HIGH);
    delay(100);
#endif

    nrfx_qspi_config_t cfg = {};
    cfg.pins.sck_pin = (uint8_t)g_ADigitalPinMap[PIN_QSPI_SCK];
    cfg.pins.csn_pin = (uint8_t)g_ADigitalPinMap[PIN_QSPI_CS];
    cfg.pins.io0_pin = (uint8_t)g_ADigitalPinMap[PIN_QSPI_IO0];
    cfg.pins.io1_pin = (uint8_t)g_ADigitalPinMap[PIN_QSPI_IO1];
    cfg.pins.io2_pin = (uint8_t)g_ADigitalPinMap[PIN_QSPI_IO2];
    cfg.pins.io3_pin = (uint8_t)g_ADigitalPinMap[PIN_QSPI_IO3];
    cfg.prot_if.readoc = NRF_QSPI_READOC_FASTREAD; // single-line 0x0B
    cfg.prot_if.writeoc = NRF_QSPI_WRITEOC_PP;     // single-line 0x02
    cfg.prot_if.addrmode = NRF_QSPI_ADDRMODE_24BIT;
    cfg.prot_if.dpmconfig = false;
    cfg.phy_if.sck_delay = 5;
    cfg.phy_if.dpmen = false;
    cfg.phy_if.spi_mode = NRF_QSPI_MODE_0;
    cfg.phy_if.sck_freq = NRF_QSPI_FREQ_32MDIV16; // 2 MHz, safe on all parts
    cfg.irq_priority = 7;

    if (nrfx_qspi_init(&cfg, nullptr, nullptr) != NRFX_SUCCESS) {
        LOG_WARN("ExtFlash: QSPI init failed");
        return false;
    }
    qspiInited = true;
    // A previous sleep, or the bootloader, may have left the chip in deep power-down
    (void)cinstr(CMD_RELEASE_POWER_DOWN, nullptr, 0);
    delayMicroseconds(EXIT_POWER_DOWN_US);
    return true;
}

// nrfx releases the pins on uninit, and a floating CS# reads as low: the chip would stay selected for as long as the
// node runs, so CS# is driven high by hand.
void powerDown()
{
    if (!qspiInited)
        return;
    (void)cinstr(CMD_DEEP_POWER_DOWN, nullptr, 0);
    nrfx_qspi_uninit();
    qspiInited = false;
    pinMode(PIN_QSPI_CS, OUTPUT);
    digitalWrite(PIN_QSPI_CS, HIGH);
}
} // namespace

bool begin()
{
    if (tried)
        return probedReady;
    tried = true;

    if (!initQspi()) {
        probedReady = false;
        return false;
    }
    return probe();
}

bool retry()
{
    tried = true;
    return initQspi() && probe();
}

void sleepIfIdle()
{
    if (qspiInited && Throttle::hasElapsed(lastUseMs, IDLE_SLEEP_MS))
        powerDown();
}

bool ready()
{
    return probedReady;
}
uint32_t jedec()
{
    return jedecId;
}
uint32_t capacity()
{
    return flashBytes;
}

bool read(uint32_t addr, void *data, size_t len)
{
    uint8_t *p = static_cast<uint8_t *>(data);
    if (!probedReady || !initQspi())
        return false;

    if ((reinterpret_cast<uintptr_t>(p) & 3) != 0) {
        uint8_t buf4[4] __attribute__((aligned(4)));
        size_t count = 4 - (reinterpret_cast<uintptr_t>(p) & 3);
        if (count > len)
            count = len;
        if (nrfx_qspi_read(buf4, 4, addr) != NRFX_SUCCESS)
            return false;
        memcpy(p, buf4, count);
        p += count;
        addr += (uint32_t)count;
        len -= count;
    }
    if (len > 3) {
        size_t len4 = len & ~(size_t)3;
        if (nrfx_qspi_read(p, (uint32_t)len4, addr) != NRFX_SUCCESS)
            return false;
        p += len4;
        addr += (uint32_t)len4;
        len -= len4;
    }
    if (len) {
        uint8_t buf4[4] __attribute__((aligned(4)));
        if (nrfx_qspi_read(buf4, 4, addr) != NRFX_SUCCESS)
            return false;
        memcpy(p, buf4, len);
    }
    return true;
}

bool program(uint32_t addr, const void *data, size_t len)
{
    if (!probedReady || !initQspi())
        return false;

    const uint8_t *src = static_cast<const uint8_t *>(data);
    while (len) {
        size_t n = len < PROG_SIZE ? len : PROG_SIZE;
        size_t n4 = (n + 3) & ~(size_t)3;
        memcpy(progBounce, src, n);
        if (n4 > n)
            memset(progBounce + n, 0xFF, n4 - n);
        if (nrfx_qspi_write(progBounce, (uint32_t)n4, addr) != NRFX_SUCCESS || !waitReady(ERASE_TIMEOUT_MS))
            return false;
        src += n;
        addr += (uint32_t)n;
        len -= n;
    }
    return true;
}

// nrfx_qspi_erase starts the ERASE task and never returns on the MX25R1635F (ThinkNode M1): the watchdog then resets
// the node in a loop. Erase with the chip's own commands instead: write-enable, sector erase, poll the busy bit.
bool erase4k(uint32_t addr)
{
    if (!probedReady || !initQspi())
        return false;
    const uint8_t a[3] = {(uint8_t)(addr >> 16), (uint8_t)(addr >> 8), (uint8_t)addr};
    return cinstr(CMD_WRITE_ENABLE, nullptr, 0) && cinstr(CMD_SECTOR_ERASE, nullptr, 0, a, sizeof(a)) &&
           waitReady(ERASE_TIMEOUT_MS);
}
} // namespace nexus::extflash

#endif // NEXUS_ENABLE_EXTERNAL_FLASH && ARCH_NRF52
