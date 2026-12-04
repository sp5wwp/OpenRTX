/*
 * SPDX-FileCopyrightText: Copyright 2020-2026 OpenRTX Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef OPENRTX_TETRA_BURST_H
#define OPENRTX_TETRA_BURST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Burst demodulator for TETRA direct mode (DMO), for FM discriminator audio.
 *
 * In DMO the carrier is there for one burst at a time, and bursts come from
 * different radios: each has its own timing and carrier offset, with noise
 * in between. Nothing can be tracked through that, so each burst is
 * demodulated as a block, about 20 ms after it was received:
 *
 *  1. interpolate to 144 kHz (8 samples per symbol) and integrate over one
 *     symbol, as TetraDemod; equalize
 *  2. four times the phase change of a pi/4-DQPSK symbol is always pi: its
 *     phasor, summed over the length of a burst at each of the 8 sampling
 *     phases, has a large magnitude where a burst is, and only there. The
 *     peak gives the position and timing of the burst, the angle of the sum
 *     the carrier offset. No training sequence or earlier burst is needed.
 *  3. decide, follow the offset along the burst (the audio path removes
 *     DC, with a transient at the start of each burst), decide again
 *  4. soft bits for libtetra; zeros (no information) between bursts
 *
 * The gain, the equalizer and the context correction (see TetraDemod.c)
 * belong to the radio, not to the signal. They are adapted on good bursts.
 */

#define TETRA_BURST_IN_RATE 48000
#define TETRA_BURST_SPS 8
#define TETRA_BURST_SYMBOLS 235 /* Length of a DMO burst */
#define TETRA_BURST_HIST 8192   /* 144 kHz samples kept, power of two */
#define TETRA_BURST_INTERP 12
#define TETRA_BURST_EQ_TAPS 9
#define TETRA_BURST_CTX_SIZE 1024

/** Soft bits that tetraBurst_process() can write for n input samples */
#define TETRA_BURST_SOFT_MAX(n) ((n) * 3 / 4 + 2048)

/** Peak of the detector: the end of a burst, maybe */
struct tetraBurstPeak {
    bool valid;
    bool next; /* The power after the peak is still to come */
    uint32_t at;
    uint32_t pow, before, after;
    int32_t c, s;
};

struct tetraBurst {
    /* Interpolator */
    float fir[3][TETRA_BURST_INTERP];
    float in[2 * TETRA_BURST_INTERP];
    unsigned inPos;
    /* Integrated signal at 144 kHz, 4096 per radian */
    float sum[TETRA_BURST_SPS];
    int16_t hist[TETRA_BURST_HIST];
    uint32_t written;
    /*
     * Detector: 4th power phasors over the last burst length, and 2nd power
     * ones, which are large on a steady carrier but not on a burst
     */
    uint8_t angle[TETRA_BURST_SYMBOLS * TETRA_BURST_SPS];
    uint8_t angle2[TETRA_BURST_SYMBOLS * TETRA_BURST_SPS];
    unsigned anglePos;
    int32_t sumCos[TETRA_BURST_SPS];
    int32_t sumSin[TETRA_BURST_SPS];
    int32_t sumCos2[TETRA_BURST_SPS];
    int32_t sumSin2[TETRA_BURST_SPS];
    uint32_t lastPow;
    /* Candidate, a better one overlapping it, the best one after it */
    struct tetraBurstPeak cand, rival, follow;
    bool grid;          /* A clear burst has been seen, ending at gridAt */
    uint32_t gridAt;
    uint32_t lastAt;    /* End of the last burst demodulated */
    uint32_t gridUntil; /* How long the grid is used */
    uint32_t outPos;    /* Next output symbol, in 144 kHz samples */
    /* Radio: equalizer (with the gain), context correction */
    float eq[TETRA_BURST_EQ_TAPS];
    float eqStart[TETRA_BURST_EQ_TAPS]; /* What it starts from */
    float ctxTable[TETRA_BURST_CTX_SIZE];
    /* Statistics */
    uint32_t bursts;   /* Bursts demodulated */
    float errPow;      /* Mean square phase error of the last bursts, rad^2 */
    float offset;      /* Mean carrier offset of the last bursts, rad/symbol */
    uint32_t goodBursts;
    uint32_t eqResets; /* The equalizer left its range: started again */
};

/**
 * Initialise or reset the demodulator.
 *
 * @param gain: radians of phase change per unit of the integrated input (sum
 * of 8 samples at 144 kHz), a constant of the radio.
 * @param eq: TETRA_BURST_EQ_TAPS equalizer taps measured on the radio, or
 * NULL for none.
 */
void tetraBurst_init(struct tetraBurst *b, float gain, const float *eq);

/**
 * Process 48 kHz discriminator samples.
 *
 * @param soft: output, room for TETRA_BURST_SOFT_MAX(n) soft bits.
 * @return number of soft bits written.
 */
size_t tetraBurst_process(struct tetraBurst *b, const int16_t *in, size_t n,
                          int8_t *soft);

/**
 * Tell the demodulator that a block of the signal was decoded (CRC passed):
 * the slot grid it has holds, look for weak bursts on it.
 */
void tetraBurst_signalOk(struct tetraBurst *b);

/**
 * @return RMS phase error of the last bursts, % of pi/4.
 */
unsigned tetraBurst_phaseError(const struct tetraBurst *b);

/**
 * @return mean carrier offset of the last bursts, Hz at the discriminator.
 */
int tetraBurst_carrierOffset(const struct tetraBurst *b);

#ifdef __cplusplus
}
#endif

#endif /* OPENRTX_TETRA_BURST_H */
