/*
 * SPDX-FileCopyrightText: Copyright 2020-2026 OpenRTX Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#ifndef OPENRTX_TETRA_DEMOD_H
#define OPENRTX_TETRA_DEMOD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Streaming TETRA pi/4-DQPSK demodulator for FM discriminator audio.
 *
 * The input is the 48 kHz output of an FM discriminator (the radio's flat
 * RX audio). Its integral over one symbol (integrate-and-dump) is the
 * symbol's phase change, which is what pi/4-DQPSK carries. Steps:
 *
 *  1. interpolate to 144 kHz (8 samples per symbol)
 *  2. integrate over one symbol (moving sum of 8 samples)
 *  3. gain and carrier offset: running least-squares fit to the decisions
 *  4. timing: running decision error at the 8 phases of a symbol, the loop
 *     steers to the minimum (acquires first, then tracks clock drift, and
 *     jumps when the signal's timing jumps, e.g. after lost samples)
 *  5. 9-tap symbol-spaced decision-directed equalizer
 *  6. soft bits for libtetra (int8, > 0 means '1'); spectrum polarity is
 *     detected from the synchronisation training sequence
 */

#define TETRA_DEMOD_IN_RATE 48000
#define TETRA_DEMOD_SPS 8
#define TETRA_DEMOD_HIST 64       /* 144 kHz samples kept, power of two */
#define TETRA_DEMOD_INTERP 12     /* FIR taps per polyphase branch */
#define TETRA_DEMOD_EQ_TAPS 9
#define TETRA_DEMOD_CTX_LEN 5     /* Symbols in a context: 2 each side */
#define TETRA_DEMOD_CTX_SIZE 1024 /* 4 values per symbol, 5 symbols */

/*
 * Loop constants, shared by every demodulator instance. The defaults are the
 * tuned values; they can be changed at runtime (C62 remote control, host
 * tests) and take effect at the next symbol.
 */
struct tetraDemodParams {
    float costAlpha; /* Timing cost averaging, per symbol */
    float timingKp;  /* Timing loop, proportional */
    float timingKi;  /* Timing loop, integral */
    float fitAlpha;  /* Gain and offset fit averaging, per symbol */
    float eqMu;      /* Equalizer step size (normalised LMS) */
    float softScale; /* Soft value at pi/4 from the decision boundary */
    float eqBiasMu;  /* Equalizer bias step size (0: the fit alone tracks
                        the carrier offset) */
    float fitHold;   /* Non-zero: no fit adaptation before timing lock */
    float acqEnergy; /* Non-zero: acquire timing at the maximum energy of
                        the integrated signal, and the gain from it */
    float okHold;    /* Seconds after the last good block decoded
                        (tetraDemod_signalOk()) without re-acquiring,
                        however high the phase error; 0: off */
    float ctxMu;     /* Learning rate of the context correction; 0: off */
    float ctxSpan;   /* Neighbours on each side in the context: 1 or 2 */
};

extern struct tetraDemodParams tetraDemodParams;

struct tetraDemod {
    /* Interpolator */
    float fir[3][TETRA_DEMOD_INTERP];
    float in[TETRA_DEMOD_INTERP];
    unsigned inPos;
    /* Integrated signal at 144 kHz */
    float sum[TETRA_DEMOD_SPS];
    unsigned sumPos;
    float hist[TETRA_DEMOD_HIST];
    uint32_t written; /* 144 kHz samples written to hist */
    uint32_t nextInt; /* Position of the next symbol, in 144 kHz samples: */
    float nextFrac;   /* integer and fractional parts */
    /* Gain and offset fit, phi = gain * (d - offset) */
    float gain;
    float offset;
    float sx, sxx, st, sxt; /* Running moments */
    /* Timing */
    float cost[TETRA_DEMOD_SPS];
    float energy[TETRA_DEMOD_SPS]; /* Variance per phase, while acquiring */
    bool acquired;
    float drift;                   /* Total timing correction, samples */
    float rate; /* Timing correction per symbol (clock offset) */
    /* Equalizer */
    float eqIn[TETRA_DEMOD_EQ_TAPS];
    float eq[TETRA_DEMOD_EQ_TAPS];
    float eqBias;
    float eqInit[TETRA_DEMOD_EQ_TAPS]; /* Restored when re-acquiring */
    float eqGood[TETRA_DEMOD_EQ_TAPS]; /* Last taps with a low error */
    float eqBiasGood;
    bool eqHeld;                       /* Restored since the error rose */
    /* Context correction: mean error per pattern of neighbouring symbols */
    float ctxY[TETRA_DEMOD_CTX_LEN]; /* Equalized phases, oldest first */
    uint8_t ctxFill;
    float ctxTable[TETRA_DEMOD_CTX_SIZE];
    /* Polarity */
    uint64_t srNorm;
    uint64_t srInv;
    uint32_t hitsNorm;
    uint32_t hitsInv;
    uint32_t polaritySymbols;
    bool inverted;
    /* Statistics */
    uint32_t symbols;
    float errPow;        /* Running mean square phase error, rad^2 */
    float errFast;       /* The same over a few ms: fades, glitches */
    uint32_t badSymbols; /* Consecutive symbols with a high phase error */
    uint32_t holdLeft;   /* Symbols left without re-acquiring (okHold) */
    uint32_t failedAcq;  /* Re-acquisitions since the last good block */
    float share[4];      /* Running share of each symbol value */
    uint32_t reacquired; /* Number of re-acquisitions */
    uint32_t slips;      /* Number of timing jumps followed */
};

/**
 * Initialise or reset the demodulator.
 */
void tetraDemod_init(struct tetraDemod *dm);

/**
 * Set the initial equalizer taps, measured on the radio's RX path, so the
 * adaptive equalizer starts converged. Call after tetraDemod_init().
 *
 * @param taps: TETRA_DEMOD_EQ_TAPS values, oldest symbol first.
 */
void tetraDemod_setEqualizer(struct tetraDemod *dm, const float *taps);

/**
 * Process 48 kHz discriminator samples.
 *
 * @param dm: demodulator.
 * @param in: input samples.
 * @param n: number of input samples.
 * @param soft: output soft bits, room for at least n * 3 / 4 + 4 values.
 * @return number of soft bits written (two per symbol).
 */
size_t tetraDemod_process(struct tetraDemod *dm, const int16_t *in, size_t n,
                          int8_t *soft);

/**
 * Tell the demodulator that the decoder just decoded a good block (a CRC
 * passed): the signal is being received, so it must not acquire again
 * however high its phase error. Near the sensitivity limit the phase error
 * of a still decodable signal reaches the re-acquisition threshold.
 */
void tetraDemod_signalOk(struct tetraDemod *dm);

/**
 * @return RMS phase error, in percent of pi/4 (lower is better: about 20%
 * on a clean signal, decoding fails above 50%).
 */
unsigned tetraDemod_phaseError(const struct tetraDemod *dm);

/**
 * @return carrier offset in Hz, given the discriminator gain.
 */
int tetraDemod_carrierOffset(const struct tetraDemod *dm);

/**
 * @return number of times the demodulator lost the signal and acquired it
 * again (the phase error stayed high), plus the timing jumps it followed.
 */
uint32_t tetraDemod_reacquisitions(const struct tetraDemod *dm);

/**
 * @return sample clock offset relative to the transmitter, in ppm.
 */
int tetraDemod_clockOffset(const struct tetraDemod *dm);

#ifdef __cplusplus
}
#endif

#endif /* OPENRTX_TETRA_DEMOD_H */
