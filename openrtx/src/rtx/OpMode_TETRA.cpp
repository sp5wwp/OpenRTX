/*
 * SPDX-FileCopyrightText: Copyright 2020-2026 OpenRTX Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <math.h>
#include <stdio.h>
#include <string.h>
#include <hwconfig.h>
#include <tetra/tetra.h>
#include "interfaces/audio.h"
#include "interfaces/delays.h"
#include "interfaces/platform.h"
#include "interfaces/radio.h"
#include "protocols/TETRA/TetraBurst.h"
#include "protocols/TETRA/TetraDemod.h"
#include "protocols/TETRA/TetraSpeech.h"
#include "protocols/TETRA/TetraStatus.h"
#include "rtx/OpMode_TETRA.hpp"
#ifdef CONFIG_TETRA_AFC
#include "core/state.h"
#endif

/* 30 ms per half buffer: room for libtetra's per-slot decoding */
#define HALF_SAMPLES 1440

/* Samples dropped after starting or retuning: 0.5 s */
#define SETTLE_SAMPLES (TETRA_DEMOD_IN_RATE / 2)

/* Large state: static, there is only one TETRA mode */
static int16_t baseband[2 * HALF_SAMPLES];
static int8_t soft[TETRA_BURST_SOFT_MAX(HALF_SAMPLES)];
static struct tetraDemod demod;
static struct tetra_tmo_rx tmo;
static struct tetraBurst burst;
static struct tetra_dmo_rx dmo;

#ifndef CONFIG_TETRA_BURST_GAIN
#define CONFIG_TETRA_BURST_GAIN 1.9e-5f
#endif

/*
 * Trunked (TMO) and direct mode (DMO) are told apart by what decodes: both
 * receivers run until one of them is locked, then only that one does.
 * libtetra tells the two signals apart by their system code. Once nothing
 * has passed its CRC for this long, the other receiver runs again too: the
 * channel may have changed over.
 */
#define MODE_HOLD_MS 2000
static long long tmoLastCrc, dmoLastCrc;
static uint32_t dmoCrc;
static bool tmoRuns, dmoRuns;
static volatile uint32_t updateMax; /* Longest processing of a block, ms */

/* Diagnostics and remote control (see TetraStatus.h) */
static uint32_t crcBase; /* CRC passes of earlier tmo contexts */
static uint32_t lastCrc; /* CRC passes the demodulator was told of */
#ifdef CONFIG_TETRA_AFC
/*
 * Automatic frequency correction: every AFC_PERIOD_MS, the mean carrier
 * offset measured by the demodulator while blocks decode moves the
 * receiver's fine tuning towards a zero reading. That reading is about
 * 0.15 of the real offset (the receive path removes most of the carrier's
 * DC), but it is monotonic and zero where the phase error is lowest; the
 * loop gain allows for it. The offset found is kept across retunes: it is
 * mostly the radio's own (crystal, filters).
 */
#define AFC_PERIOD_MS 2000
#define AFC_GAIN 3       /* Hz of correction per Hz of mean reading */
#define AFC_STEP_MAX 300 /* Hz per period */
#define AFC_DEADBAND 25  /* Hz of mean reading */
#define AFC_RANGE 4000   /* Hz, either way: the C62 decodes about 4 kHz off */
#define AFC_CRC_RECENT_MS 1000
/*
 * Readings are trusted below this phase error (% of pi/4): near the edges
 * of the band where the C62 decodes (above 30%), the offset reading can
 * have the wrong sign
 */
#define AFC_ERROR_MAX 35
/*
 * Nothing decoded this long: the correction may be wrong for this signal
 * (another cell, a jump). Go back to the stored one, or from the stored one
 * to none, and start again.
 */
#define AFC_LOST_MS 8000
/*
 * Only with a signal this strong (dBm): a wrong correction leaves most of a
 * strong signal in the receive filter, but a weak signal that does not
 * decode is just weak, and moving the tuning only makes it worse
 */
#define AFC_LOST_RSSI -90
/*
 * The correction found is stored in the settings, so that a radio turned on
 * with a signal too weak for the loop to steer (above AFC_ERROR_MAX) starts
 * corrected; only moves of this much are stored, to spare the flash.
 */
#define AFC_STORE_STEP 200
static int32_t afcOffset;
static float afcSum;
static uint32_t afcCount;
static long long afcStart;
static long long lastCrcTick;
static int32_t afcApplied;
static bool afcLoaded; /* Stored correction read, once per power on */

static int32_t afcStored(void)
{
    return state.settings.tetraAfcOffset;
}

/**
 * Store the correction in the settings when it has moved far enough; they
 * are saved to flash a few seconds later (CONFIG_NVM_SAVE_ON_CHANGE).
 */
static void afcStore(void)
{
    int32_t delta = afcOffset - afcStored();
    if (delta < AFC_STORE_STEP && delta > -AFC_STORE_STEP)
        return;
    pthread_mutex_lock(&state_mutex);
    state.settings.tetraAfcOffset = (int16_t)afcOffset;
    pthread_mutex_unlock(&state_mutex);
}

static bool afcEnabled(void)
{
    return state.settings.tetraAfcOff == 0;
}

/**
 * Apply an offset to the receiver, if it is not applied already.
 */
static void afcApply(int32_t offset)
{
    if (offset != afcApplied) {
        radio_setRxOffset(offset);
        afcApplied = offset;
    }
}

/**
 * Called after each block of samples.
 */
static void afcUpdate(void)
{
    if (!afcEnabled()) {
        afcApply(0);
        afcSum = 0;
        afcCount = 0;
        return;
    }
    afcApply(afcOffset); /* Turned on again */

    /* Measure only while blocks decode: never steer on noise */
    long long now = getTick();
    if (tetra_tmo_locked(&tmo) && (now - lastCrcTick) < AFC_CRC_RECENT_MS
        && tetraDemod_phaseError(&demod) < AFC_ERROR_MAX) {
        afcSum += tetraDemod_carrierOffset(&demod);
        afcCount++;
    }

    /*
     * Lost for long, maybe because the correction is wrong for this signal
     * (another cell, a jump): from no correction it can be found again
     */
    if ((now - lastCrcTick) > AFC_LOST_MS && rtx_getRssi() > AFC_LOST_RSSI) {
        int32_t stored = afcStored();
        int32_t next = (afcOffset != stored) ? stored : 0;
        if (next == afcOffset)
            return;
        afcOffset = next;
        afcApply(afcOffset);
        lastCrcTick = now; /* Give it the time to decode */
        afcSum = 0;
        afcCount = 0;
        afcStart = now;
        return;
    }
    if ((now - afcStart) < AFC_PERIOD_MS)
        return;
    afcStart = now;

    uint32_t count = afcCount;
    float mean = (count > 0) ? afcSum / count : 0;
    afcSum = 0;
    afcCount = 0;
    if (count < 10 || fabsf(mean) <= AFC_DEADBAND)
        return;

    float step = AFC_GAIN * mean;
    if (step > AFC_STEP_MAX)
        step = AFC_STEP_MAX;
    else if (step < -AFC_STEP_MAX)
        step = -AFC_STEP_MAX;
    int32_t next = afcOffset + (int32_t)lrintf(step);
    if (next > AFC_RANGE)
        next = AFC_RANGE;
    else if (next < -AFC_RANGE)
        next = -AFC_RANGE;
    afcOffset = (next / 10) * 10; /* The BK4819 tunes in 10 Hz steps */
    afcApply(afcOffset);
    afcStore();
}
#endif
static volatile bool resetRequest;
static volatile bool eqSeed = true; /* Start from CONFIG_TETRA_EQ_INIT */

OpMode_TETRA::OpMode_TETRA()
    : startRx(false)
    , dataErrors(0)
    , settle(SETTLE_SAMPLES)
    , demodJumps(0)
    , basebandPath(-1)
    , basebandId(-1)
{
}

OpMode_TETRA::~OpMode_TETRA()
{
    disable();
}

void OpMode_TETRA::initDemod()
{
    tetraDemod_init(&demod);
#ifdef CONFIG_TETRA_EQ_INIT
    static const float eqInit[TETRA_DEMOD_EQ_TAPS] = CONFIG_TETRA_EQ_INIT;
    if (eqSeed)
        tetraDemod_setEqualizer(&demod, eqInit);
#endif
    demodJumps = 0;
}

void OpMode_TETRA::reset()
{
    settle = SETTLE_SAMPLES;
    initDemod();
    tmoRuns = dmoRuns = true;
    resetDmo();
    resync(false);
    crcBase = 0;
    lastCrc = 0;
    tetraStatus_reset();
}

void OpMode_TETRA::resetDmo()
{
#ifdef CONFIG_TETRA_EQ_INIT
    static const float eqInit[TETRA_BURST_EQ_TAPS] = CONFIG_TETRA_EQ_INIT;
    tetraBurst_init(&burst, CONFIG_TETRA_BURST_GAIN, eqSeed ? eqInit : NULL);
#else
    tetraBurst_init(&burst, CONFIG_TETRA_BURST_GAIN, NULL);
#endif

    struct tetra_rx_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cb = tetraStatus_onEvent;
    cfg.promiscuous = true;
    tetra_dmo_init(&dmo, &cfg);
    dmoCrc = 0;
    dmoLastCrc = getTick() - MODE_HOLD_MS;
}

/*
 * Restart libtetra's burst synchronisation. After a jump in the symbol
 * stream (samples lost, the demodulator re-acquiring) it would otherwise
 * keep decoding on the old slot grid for seconds before noticing.
 */
void OpMode_TETRA::resync(bool overrun)
{
    crcBase += tetra_tmo_crc_ok(&tmo);

    struct tetra_rx_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cb = tetraStatus_onEvent;
    cfg.promiscuous = true;
    tetra_tmo_init(&tmo, &cfg);
    tmoLastCrc = getTick() - MODE_HOLD_MS;
    tetraStatus_lostSync(overrun);
}

void OpMode_TETRA::enable()
{
#ifdef CONFIG_TETRA_AFC
    /* The stored correction, once per power on */
    if (!afcLoaded) {
        int32_t stored = afcStored();
        if (stored > AFC_RANGE || stored < -AFC_RANGE)
            stored = 0;
        afcOffset = (stored / 10) * 10;
        afcLoaded = true;
    }
    /* Before receiving starts: no retune once it has settled */
    afcApply(afcEnabled() ? afcOffset : 0);
    afcSum = 0;
    afcCount = 0;
    afcStart = getTick();
    lastCrcTick = afcStart; /* Not "lost" before trying */
#endif
    reset();
    tetraSpeech_start();
    startRx = true;
}

void OpMode_TETRA::disable()
{
    startRx = false;
    stopSampling();
    tetraSpeech_stop();
#ifdef CONFIG_TETRA_AFC
    afcApply(0); /* The other modes tune where they are told */
#endif
    radio_disableRtx();
    platform_ledOff(GREEN);
    tetraStatus_reset();
}

void OpMode_TETRA::startSampling()
{
    basebandPath = audioPath_request(SOURCE_RTX, SINK_MCU, PRIO_RX);
    basebandId = audioStream_start(basebandPath, baseband, 2 * HALF_SAMPLES,
                                   TETRA_DEMOD_IN_RATE,
                                   STREAM_INPUT | BUF_CIRC_DOUBLE);
}

void OpMode_TETRA::stopSampling()
{
    if (basebandId >= 0)
        audioStream_terminate(basebandId);
    if (basebandPath >= 0)
        audioPath_release(basebandPath);
    basebandId = -1;
    basebandPath = -1;
}

/*
 * Trunked mode: continuous downlink.
 */
void OpMode_TETRA::receiveTmo(const int16_t *samples, size_t len)
{
    size_t n = tetraDemod_process(&demod, samples, len, soft);

    /* The demodulator followed a timing jump or re-acquired: resync too */
    uint32_t jumps = tetraDemod_reacquisitions(&demod);
    if (jumps != demodJumps) {
        demodJumps = jumps;
        resync(false);
    }

    tetra_tmo_push_soft(&tmo, soft, n);

    /* Blocks decode: the demodulator keeps its lock */
    uint32_t crc = crcBase + tetra_tmo_crc_ok(&tmo);
    if (crc != lastCrc) {
        lastCrc = crc;
        tmoLastCrc = getTick();
        tetraDemod_signalOk(&demod);
#ifdef CONFIG_TETRA_AFC
        lastCrcTick = tmoLastCrc;
#endif
    }
#ifdef CONFIG_TETRA_AFC
    afcUpdate();
#endif
}

void OpMode_TETRA::update(rtxStatus_t *const rtx, const bool newCfg)
{
    switch (rtx->opStatus) {
        case OFF:
            radio_disableRtx();
            if (startRx) {
                rtx->opStatus = RX;
                return;
            }
            sleepFor(0, 30);
            return;

        case RX:
            break;

        default:
            /* Receive only */
            rtx->opStatus = OFF;
            startRx = true;
            return;
    }

    if (startRx) {
        startSampling();
        radio_enableRx();
        startRx = false;
    }

    /* A new frequency is a new cell: start from scratch */
    if (newCfg || resetRequest) {
        resetRequest = false;
        reset();
    }

    if (audioPath_getStatus(basebandPath) != PATH_OPEN) {
        sleepFor(0, 10);
        return;
    }

    /*
     * Wait for the next half buffer of samples. A failed read means we were
     * late and samples were lost: the symbol stream jumped, so resync, and
     * do not lose more by sleeping (unless the stream keeps failing).
     */
    dataBlock_t block = inputStream_getData(basebandId);
    if (block.data == NULL) {
        if (dataErrors++ == 0) {
            resync(true);
            resetDmo();
        } else
            sleepFor(0, 10);
        return;
    }
    dataErrors = 0;

    /*
     * Drop what follows a start or a retune: the receiver and the audio
     * path settle, and the demodulator would take their transient for the
     * carrier offset and keep it.
     */
    if (settle > 0) {
        settle -= (block.len < settle) ? block.len : settle;
        return;
    }

    long long now = getTick();
    bool runTmo = !tetra_dmo_locked(&dmo) || now - dmoLastCrc >= MODE_HOLD_MS;
    bool runDmo = !tetra_tmo_locked(&tmo) || now - tmoLastCrc >= MODE_HOLD_MS;

    if (runTmo) {
        receiveTmo(block.data, block.len);
    } else if (tmoRuns) {
        /* Its samples stop here: nothing it knows will hold */
        initDemod();
        resync(false);
    }
    tmoRuns = runTmo;

    if (runDmo) {
        size_t n = tetraBurst_process(&burst, block.data, block.len, soft);
        tetra_dmo_push_soft(&dmo, soft, n);
        if (tetra_dmo_crc_ok(&dmo) != dmoCrc) {
            dmoCrc = tetra_dmo_crc_ok(&dmo);
            dmoLastCrc = now;
            tetraBurst_signalOk(&burst);
        }
    } else if (dmoRuns) {
        resetDmo();
    }
    dmoRuns = runDmo;

    uint32_t took = (uint32_t)(getTick() - now);
    if (took > updateMax)
        updateMax = took;

    if (tetra_dmo_locked(&dmo)) {
#ifdef CONFIG_TETRA_AFC
        /* The stored correction (the radio's own) stays in DMO */
        lastCrcTick = now;
        afcSum = 0;
        afcCount = 0;
        afcStart = now;
#endif
        tetraStatus_setDemod(tetraBurst_phaseError(&burst),
                             tetraBurst_carrierOffset(&burst));
    } else {
        tetraStatus_setDemod(tetraDemod_phaseError(&demod),
                             tetraDemod_carrierOffset(&demod));
    }

    if (tetraStatus_sync())
        platform_ledOn(GREEN);
    else
        platform_ledOff(GREEN);
}

void tetra_getDiag(struct tetraDiag *out)
{
    out->crcOk = crcBase + tetra_tmo_crc_ok(&tmo);
    out->realigned = tetra_tmo_realigned(&tmo, NULL);
    out->locked = tetra_tmo_locked(&tmo);
    out->reacquired = demod.reacquired;
    out->slips = demod.slips;
    out->symbols = demod.symbols;
    out->phaseErr = tetraDemod_phaseError(&demod);
    out->carrierHz = tetraDemod_carrierOffset(&demod);
    out->clockPpm = tetraDemod_clockOffset(&demod);
    out->dmoLocked = tetra_dmo_locked(&dmo);
    out->dmoBursts = burst.bursts;
    out->dmoGood = burst.goodBursts;
    out->eqResets = burst.eqResets;
    if (out->dmoLocked) {
        out->phaseErr = tetraBurst_phaseError(&burst);
        out->carrierHz = tetraBurst_carrierOffset(&burst);
    }
    out->updateMax = updateMax;
    out->eqSeed = eqSeed;
    memcpy(out->eq, demod.eq, sizeof(out->eq));
}

void tetra_requestReset(bool seedEqualizer)
{
    eqSeed = seedEqualizer;
    resetRequest = true;
}
