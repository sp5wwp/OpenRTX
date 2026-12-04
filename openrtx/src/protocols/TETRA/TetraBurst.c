/*
 * SPDX-FileCopyrightText: Copyright 2020-2026 OpenRTX Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include <math.h>
#include <string.h>
#include "protocols/TETRA/TetraBurst.h"

#define PI_F 3.14159265f
#define SYMBOL_RATE 18000.0f
#define SPS TETRA_BURST_SPS
#define LEN TETRA_BURST_SYMBOLS
#define HIST_MASK (TETRA_BURST_HIST - 1)
#define EQ_TAPS TETRA_BURST_EQ_TAPS
#define EQ_HALF (EQ_TAPS / 2)

/* hist: 4096 per radian. Larger phase changes are clicks: clipped. */
#define HIST_SCALE 4096.0f
/* Full turn of 4 times the phase change = 256 table steps */
#define ANGLE_SCALE (4 * 256 / (2 * PI_F * HIST_SCALE))
/*
 * Detection thresholds, part of the sum's maximum. Noise alone exceeds 0.2
 * once or twice a second (and is then decoded as noise). Weaker bursts are
 * found where they are due: a whole number of slots after a clear burst, or
 * after one that decoded. The position found for a weak burst is off by many
 * symbols, so the due window is wide.
 */
#define POWER(x) ((uint32_t)((x) * (x) * (127.0f * LEN) * (127.0f * LEN)))
#define DET 0.20f
#define DETECT_POW POWER(DET)
#define DUE 0.10f
#define DUE_POW POWER(DUE)
#define CLR 0.30f
#define CLEAR_POW POWER(CLR)
#define SLOT (255 * SPS)
#define DUE_WINDOW (DUE_SYM * SPS) /* Samples either side */
#define DUE_LAST (72u * SLOT)      /* How long: a multiframe */
#define DUE_LAST_OK (288u * SLOT)  /* After a block decoded: 4 s */
#define DUE_SYM 16
/*
 * A steady carrier (a transmitter whose PA stays on between its bursts) has
 * one phase change for every symbol: its 4th power sum is as large as a
 * clean burst's. Its 2nd power sum is just as large, where a burst's, with
 * its phase changes of +-pi/4 and +-3pi/4, is near zero. The detector's
 * power is the 4th power one less the 2nd power one.
 */
/* Bursts are a slot (255 symbols) apart at least, with some tolerance */
#define SPACING (245 * SPS)
/* When to judge a candidate: the peak of a burst in the next slot is seen */
#define HOLD (260 * SPS)
/*
 * Symbols also put out before and after the burst: the peak of a weak one is
 * found many symbols from its end. Its neighbours in time, the guard time or
 * another burst, do no harm there.
 */
#define MARGIN 28
/* Symbols of the burst with the neighbours that the equalizer needs */
#define BLOCK (LEN + 2 * MARGIN)
#define RAW (BLOCK + 2 * EQ_HALF)

/* Following the offset along the burst: symbols averaged on each side */
#define SMOOTH 24
#define SMOOTH_CLIP 0.6f
/*
 * Adapt the equalizer and the context table on bursts this clear (part of
 * the sum's maximum). Not judged by the error: with a wrong equalizer it is
 * high, and would stay so.
 */
#define LEARN_POW POWER(0.35f)
#define SKIP_ERROR (0.70f * PI_F / 4)
/*
 * The equalizer starts again when its centre tap or its DC gain leaves this
 * factor of where it started. All taps near zero is a trap: every symbol then
 * has the same phase, which fits a constellation point with no error at all,
 * so learning keeps it there, and noise too looks like a perfect burst.
 */
#define EQ_RANGE 2.0f
#define EQ_MU 0.002f
#define CTX_MU 0.008f
/* Soft value at pi/4 from the decision boundary, see TetraDemod.c */
#define SOFT_SCALE 200.0f
#define STAT_ALPHA (1.0f / 16)

static int8_t cosTable[256];

static float wrapf(float phi)
{
    while (phi >= PI_F)
        phi -= 2 * PI_F;
    while (phi < -PI_F)
        phi += 2 * PI_F;
    return phi;
}

/**
 * Nearest constellation point of a wrapped phase, as 0 to 3: -3, -1, 1, 3
 * times pi/4.
 */
static int decide(float phi)
{
    if (phi >= 0)
        return phi >= PI_F / 2 ? 3 : 2;
    return phi >= -PI_F / 2 ? 1 : 0;
}

static float point(int q)
{
    return (2 * q - 3) * (PI_F / 4);
}

void tetraBurst_init(struct tetraBurst *b, float gain, const float *eq)
{
    memset(b, 0, sizeof(*b));

    for (int i = 0; i < 256; i++)
        cosTable[i] = (int8_t)lrintf(127 * cosf(2 * PI_F * i / 256));

    /* 48 -> 144 kHz interpolator, as in TetraDemod.c; with the gain */
    const int len = 3 * TETRA_BURST_INTERP;
    const float fc = 21000.0f / (3 * TETRA_BURST_IN_RATE);
    for (int p = 0; p < 3; p++) {
        float total = 0;
        for (int j = 0; j < TETRA_BURST_INTERP; j++) {
            int n = 3 * j + p;
            float t = n - (len - 1) / 2.0f;
            float s = (t == 0) ? 2 * fc : sinf(2 * PI_F * fc * t) / (PI_F * t);
            float w = 0.42f - 0.5f * cosf(2 * PI_F * n / (len - 1))
                    + 0.08f * cosf(4 * PI_F * n / (len - 1));
            b->fir[p][j] = s * w;
            total += s * w;
        }
        for (int j = 0; j < TETRA_BURST_INTERP; j++)
            b->fir[p][j] *= gain * HIST_SCALE / total;
    }
    if (eq != NULL)
        memcpy(b->eq, eq, sizeof(b->eq));
    else
        b->eq[EQ_HALF] = 1.0f;
    memcpy(b->eqStart, b->eq, sizeof(b->eq));
    b->errPow = 1.0f;
}

/**
 * Integrated signal at a position, linear interpolation, in radians.
 */
static float sampleAt(const struct tetraBurst *b, uint32_t i, float f)
{
    return (b->hist[i & HIST_MASK] * (1 - f) + b->hist[(i + 1) & HIST_MASK] * f)
         * (1 / HIST_SCALE);
}

/**
 * Output symbols without information up to a position.
 */
static size_t idle(struct tetraBurst *b, uint32_t limit, int8_t *soft)
{
    size_t out = 0;
    while ((int32_t)(limit - b->outPos) > 0) {
        soft[out++] = 0;
        soft[out++] = 0;
        b->outPos += SPS;
    }
    return out;
}

/**
 * Slowly varying offset of a block: mean decision error around each symbol,
 * weighted towards none where there are few symbols.
 */
static void followOffset(const float *err, float *offs)
{
    float sum = 0;
    int cnt = 0;
    int lo = 0, hi = 0;
    /* Only the symbols of the burst proper count */
    for (int j = 0; j < BLOCK; j++) {
        int from = j - SMOOTH, to = j + SMOOTH;
        if (from < MARGIN)
            from = MARGIN;
        if (to > MARGIN + LEN - 1)
            to = MARGIN + LEN - 1;
        if (j == 0)
            lo = hi = from;
        for (; hi <= to; hi++) {
            sum += err[hi];
            cnt++;
        }
        for (; lo < from; lo++) {
            sum -= err[lo];
            cnt--;
        }
        offs[j] = cnt > 0 ? sum / cnt : 0;
    }
}

/**
 * Whether the equalizer is still where it can be: finite, centre tap and DC
 * gain within EQ_RANGE of the start.
 */
static bool eqSane(const struct tetraBurst *b)
{
    float dc = 0, dc0 = 0;
    for (int i = 0; i < EQ_TAPS; i++) {
        if (!isfinite(b->eq[i]))
            return false;
        dc += b->eq[i];
        dc0 += b->eqStart[i];
    }
    float c = b->eq[EQ_HALF], c0 = b->eqStart[EQ_HALF];
    return c * EQ_RANGE > c0 && c < c0 * EQ_RANGE && dc * EQ_RANGE > dc0
        && dc < dc0 * EQ_RANGE;
}

/**
 * Demodulate the burst found: candidate's end position.
 */
static size_t demodulate(struct tetraBurst *b, int8_t *soft)
{
    /* Peak of the detector's power, between samples */
    float pm = (float)b->cand.before, p0 = (float)b->cand.pow;
    float pp = (float)b->cand.after;
    float den = pm - 2 * p0 + pp;
    float frac = den < 0 ? 0.5f * (pm - pp) / den : 0;
    /* The detector's newest symbol is the burst's last one */
    uint32_t start = b->cand.at - (LEN - 1 + MARGIN) * SPS;
    if (frac < 0) {
        start--;
        frac += 1.0f;
    }

    /*
     * The output symbol clock moves to this burst's timing, by less than
     * half a symbol: the bits before it stay in number.
     */
    size_t out = idle(b, start - SPS / 2, soft);
    /* Symbols already put out, after the burst before this one */
    int skip = ((int32_t)(b->outPos - start) + SPS / 2) / SPS;
    if (skip < 0)
        skip = 0;

    /* Carrier offset: 4 (phi + offset) = pi + 4 offset */
    float offset = atan2f(-(float)b->cand.s, -(float)b->cand.c) / 4;

    static float raw[RAW], y[BLOCK], err[BLOCK], offs[BLOCK];
    for (int j = 0; j < RAW; j++)
        raw[j] = sampleAt(b, start + (j - EQ_HALF) * SPS, frac);
    for (int j = 0; j < BLOCK; j++) {
        float acc = 0;
        for (int i = 0; i < EQ_TAPS; i++)
            acc += b->eq[i] * raw[j + i];
        y[j] = wrapf(acc - offset);
    }

    /* The rest of the offset, along the burst, from the decisions: twice */
    memset(offs, 0, sizeof(offs));
    for (int pass = 0; pass < 2; pass++) {
        for (int j = 0; j < BLOCK; j++) {
            float v = wrapf(y[j] - offs[j]);
            float e = wrapf(v - point(decide(v)));
            e = e > SMOOTH_CLIP ? SMOOTH_CLIP :
                                  (e < -SMOOTH_CLIP ? -SMOOTH_CLIP : e);
            err[j] = e + offs[j];
        }
        followOffset(err, offs);
    }
    if (b->cand.pow > CLEAR_POW) {
        b->grid = true;
        b->gridAt = b->cand.at;
        b->gridUntil = b->cand.at + DUE_LAST;
    }

    float mean = 0;
    for (int j = 0; j < BLOCK; j++) {
        y[j] = wrapf(y[j] - offs[j]);
        if (j < MARGIN + 2 || j >= MARGIN + LEN)
            continue;
        mean += offs[j];
    }
    mean = offset + mean / (LEN - 2);
    bool learn = b->cand.pow > LEARN_POW;

    if (learn) {
        for (int j = MARGIN + 4; j < MARGIN + LEN - 4; j++) {
            float e = wrapf(y[j] - point(decide(y[j])));
            if (fabsf(e) > SKIP_ERROR)
                continue;
            float pow = 1e-3f;
            for (int i = 0; i < EQ_TAPS; i++)
                pow += raw[j + i] * raw[j + i];
            float mu = EQ_MU * e / pow;
            for (int i = 0; i < EQ_TAPS; i++)
                b->eq[i] -= mu * (raw[j + i] - (i == EQ_HALF ? mean : 0));
        }
        if (!eqSane(b)) {
            memcpy(b->eq, b->eqStart, sizeof(b->eq));
            memset(b->ctxTable, 0, sizeof(b->ctxTable));
            b->eqResets++;
            learn = false;
        }
    }

    /* Context correction (TetraDemod.c), then soft bits */
    float mseOut = 0;
    const float k = SOFT_SCALE / (PI_F / 4);
    for (int j = 0; j < BLOCK; j++) {
        float v = y[j];
        if (j >= MARGIN + 2 && j < MARGIN + LEN - 2) {
            int idx = 0;
            for (int i = -2; i <= 2; i++)
                idx = idx * 4 + decide(y[j + i]);
            float *corr = &b->ctxTable[idx];
            v = wrapf(v - *corr);
            if (learn) {
                float e = wrapf(y[j] - point(decide(v)));
                *corr += CTX_MU * (e - *corr);
            }
            float e = wrapf(v - point(decide(v)));
            mseOut += e * e;
        }
        float s1 = -v * k;
        float s2 = (fabsf(v) - PI_F / 2) * k;
        s1 = s1 > 127 ? 127 : (s1 < -127 ? -127 : s1);
        s2 = s2 > 127 ? 127 : (s2 < -127 ? -127 : s2);
        if (j < skip)
            continue;
        soft[out++] = (int8_t)lrintf(s1);
        soft[out++] = (int8_t)lrintf(s2);
    }
    b->outPos = start + BLOCK * SPS;

    mseOut /= LEN - 4;
    b->bursts++;
    b->lastAt = b->cand.at;
    if (learn) {
        b->errPow += STAT_ALPHA * (mseOut - b->errPow);
        b->offset += STAT_ALPHA * (mean - b->offset);
        b->goodBursts++;
    }
    return out;
}

/**
 * Detection threshold for a burst ending at a position.
 */
static uint32_t threshold(const struct tetraBurst *b, uint32_t at)
{
    if (!b->grid || (int32_t)(b->gridUntil - at) < 0)
        return DETECT_POW;
    uint32_t d = (at - b->gridAt) % SLOT;
    return d <= DUE_WINDOW || d >= SLOT - DUE_WINDOW ? DUE_POW : DETECT_POW;
}

static void setAfter(struct tetraBurstPeak *k, uint32_t pow)
{
    k->after = pow;
    k->next = false;
}

/**
 * A candidate is old enough. It is a burst, unless a better peak overlaps
 * it: then that one is the candidate. But a burst in the next slot, when it
 * is stronger, also beats the candidate already while the detector's window
 * slides onto it: in that case the power rises further, up to the peak that
 * follows.
 */
static size_t judge(struct tetraBurst *b, int8_t *soft)
{
    size_t out = 0;
    if (b->rival.valid && !(b->follow.valid && b->follow.pow > b->rival.pow)) {
        b->cand = b->rival;
    } else {
        out = demodulate(b, soft);
        b->cand = b->follow;
    }
    b->rival.valid = b->rival.next = false;
    b->follow.valid = b->follow.next = false;
    return out;
}

/**
 * Run the detector on the newest 144 kHz sample.
 *
 * @return number of soft bits written.
 */
static size_t detect(struct tetraBurst *b, int8_t *soft)
{
    /* Equalized phase change of the symbol EQ_HALF symbols ago */
    uint32_t now = b->written - 1 - EQ_HALF * SPS;
    float z = 0;
    for (int i = 0; i < EQ_TAPS; i++)
        z += b->eq[i] * b->hist[(now + (i - EQ_HALF) * SPS) & HIST_MASK];
    uint8_t a = (uint8_t)(int32_t)lrintf(z * ANGLE_SCALE);
    uint8_t a2 = (uint8_t)(int32_t)lrintf(z * (ANGLE_SCALE / 2));
    uint8_t old = b->angle[b->anglePos];
    uint8_t old2 = b->angle2[b->anglePos];
    bool full = b->written > (LEN + EQ_TAPS) * SPS;
    b->angle[b->anglePos] = a;
    b->angle2[b->anglePos] = a2;
    if (++b->anglePos == LEN * SPS)
        b->anglePos = 0;

    unsigned p = now % SPS;
    /* sin(x) = cos(x - 64 steps) */
    b->sumCos[p] += cosTable[a];
    b->sumSin[p] += cosTable[(uint8_t)(a - 64)];
    b->sumCos2[p] += cosTable[a2];
    b->sumSin2[p] += cosTable[(uint8_t)(a2 - 64)];
    if (full) {
        b->sumCos[p] -= cosTable[old];
        b->sumSin[p] -= cosTable[(uint8_t)(old - 64)];
        b->sumCos2[p] -= cosTable[old2];
        b->sumSin2[p] -= cosTable[(uint8_t)(old2 - 64)];
    }
    uint32_t pow4 = (uint32_t)(b->sumCos[p] * b->sumCos[p])
                  + (uint32_t)(b->sumSin[p] * b->sumSin[p]);
    uint32_t pow2 = (uint32_t)(b->sumCos2[p] * b->sumCos2[p])
                  + (uint32_t)(b->sumSin2[p] * b->sumSin2[p]);
    uint32_t pow = pow4 > pow2 ? pow4 - pow2 : 0;

    if (b->cand.next)
        setAfter(&b->cand, pow);
    if (b->rival.next)
        setAfter(&b->rival, pow);
    if (b->follow.next)
        setAfter(&b->follow, pow);

    size_t out = 0;
    if (b->cand.valid && now - b->cand.at >= HOLD)
        out = judge(b, soft);
    if (full && pow > DUE_POW && pow > threshold(b, now)) {
        struct tetraBurstPeak *k;
        if (!b->cand.valid)
            k = &b->cand;
        else if (now - b->cand.at >= SPACING)
            k = &b->follow;
        else
            k = &b->rival;
        uint32_t beat = k->valid ? k->pow : 0;
        if (k == &b->rival && beat < b->cand.pow)
            beat = b->cand.pow;
        if (pow > beat) {
            k->valid = k->next = true;
            k->at = now;
            k->pow = pow;
            k->before = b->lastPow;
            k->after = 0;
            k->c = b->sumCos[p];
            k->s = b->sumSin[p];
        }
    }
    b->lastPow = pow;
    return out;
}

size_t tetraBurst_process(struct tetraBurst *b, const int16_t *in, size_t n,
                          int8_t *soft)
{
    size_t out = 0;

    for (size_t k = 0; k < n; k++) {
        /* Twice, so that the last samples are always contiguous */
        b->in[b->inPos] = b->in[b->inPos + TETRA_BURST_INTERP] = in[k];
        if (++b->inPos == TETRA_BURST_INTERP)
            b->inPos = 0;
        const float *x = &b->in[b->inPos]; /* Oldest first */
        for (int p = 0; p < 3; p++) {
            float acc = 0;
            for (int j = 0; j < TETRA_BURST_INTERP; j++)
                acc += b->fir[p][j] * x[TETRA_BURST_INTERP - 1 - j];
            b->sum[b->written % SPS] = acc;
            float d = 0;
            for (int i = 0; i < SPS; i++)
                d += b->sum[i];
            d = d > 32767 ? 32767 : (d < -32767 ? -32767 : d);
            b->hist[b->written & HIST_MASK] = (int16_t)lrintf(d);
            b->written++;
            out += detect(b, soft + out);
        }
    }

    /* Nothing more can start before this: put out the silence */
    const uint32_t delay = (EQ_HALF + LEN + MARGIN) * SPS + HOLD + 4 * SPS;
    if (b->written > delay)
        out += idle(b, b->written - delay, soft + out);
    return out;
}

void tetraBurst_signalOk(struct tetraBurst *b)
{
    uint32_t until = b->written + DUE_LAST_OK;
    if (b->bursts == 0)
        return;
    if (!b->grid || (int32_t)(b->written - b->gridUntil) > 0) {
        b->grid = true; /* From the burst just decoded, however weak */
        b->gridAt = b->lastAt;
        b->gridUntil = until;
    } else if ((int32_t)(until - b->gridUntil) > 0) {
        b->gridUntil = until;
    }
}

unsigned tetraBurst_phaseError(const struct tetraBurst *b)
{
    return (unsigned)lrintf(100.0f * sqrtf(b->errPow) / (PI_F / 4));
}

int tetraBurst_carrierOffset(const struct tetraBurst *b)
{
    return (int)lrintf(b->offset * SYMBOL_RATE / (2 * PI_F));
}
