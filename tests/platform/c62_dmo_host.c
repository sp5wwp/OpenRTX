/*
 * SPDX-FileCopyrightText: Copyright 2020-2026 OpenRTX Contributors
 *
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

/*
 * Host harness for the C62 TETRA direct mode chain: runs TetraBurst.c and
 * libtetra's DMO receiver on 48 kHz discriminator audio (a C62 baseband dump
 * or a simulation) and prints figures of merit. Build as c62_tetra_host.c,
 * with TetraBurst.c.
 *
 *   c62_dmo_host [-v] [-e] [-g gain] [-s speech.ser] input.wav|input.s16
 *
 *  -v  print libtetra events
 *  -e  do not start from the C62's equalizer
 *  -g  radians per unit of integrated input (default: the C62's)
 *  -s  write the speech frames, ETSI serial format
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <tetra/tetra.h>
#include "protocols/TETRA/TetraBurst.h"

#define HALF_SAMPLES 1440

static const float eqInit[TETRA_BURST_EQ_TAPS] = { 0.007f,  -0.004f, 0.036f,
                                                   -0.185f, 1.149f,  -0.187f,
                                                   0.033f,  -0.001f, 0.0f };

static struct tetraBurst demod;
static struct tetra_dmo_rx dmo;
static struct tetra_speech_ws ws;
static int verbose;
static unsigned nTraffic, nGood, nCalls, nSds, nPresence, nLocks;
static FILE *speech;
static size_t total; /* Input samples read */

static void onEvent(void *user, const struct tetra_event *ev)
{
    (void)user;
    if (ev->type == TETRA_EV_TRAFFIC) {
        struct tetra_speech sp;
        nTraffic++;
        int good = tetra_speech_decode(&ws, &ev->u.traffic, &sp);
        nGood += good;
        if (verbose)
            printf("[%02u/%u] traffic %d at %.3f s\n", ev->time.fn, ev->time.tn,
                   good, total / 48000.0);
        for (int i = 0; speech && i < 2; i++) {
            int16_t w[1 + TETRA_SPEECH_BITS] = { sp.bfi[i] };
            for (int j = 0; j < TETRA_SPEECH_BITS; j++)
                w[1 + j] = sp.bits[i][j];
            fwrite(w, sizeof(w), 1, speech);
        }
        return;
    }
    nCalls += ev->type == TETRA_EV_CALL;
    /* Whole ones only */
    nSds += ev->type == TETRA_EV_SDS && ev->u.sds.complete
         && (!ev->u.sds.has_fcs || ev->u.sds.fcs_ok);
    nPresence += ev->type == TETRA_EV_PRESENCE;
    nLocks += ev->type == TETRA_EV_SYNC && ev->u.sync.locked;
    if (verbose && ev->type == TETRA_EV_CALL)
        printf("[%02u/%u] call %d %u -> %u\n", ev->time.fn, ev->time.tn,
               ev->u.call.what, ev->u.call.src_ssi, ev->u.call.dst_ssi);
    else if (verbose)
        printf("[%02u/%u] event %d\n", ev->time.fn, ev->time.tn, ev->type);
}

int main(int argc, char **argv)
{
    float gain = 1.9e-5f;
    int seed = 1, opt;

    while ((opt = getopt(argc, argv, "veg:s:")) != -1) {
        if (opt == 'v')
            verbose = 1;
        else if (opt == 'e')
            seed = 0;
        else if (opt == 'g')
            gain = strtof(optarg, NULL);
        else if (opt == 's')
            speech = fopen(optarg, "wb");
        else
            return 2;
    }
    FILE *f = optind < argc ? fopen(argv[optind], "rb") : NULL;
    if (!f) {
        fprintf(stderr, "no input\n");
        return 1;
    }
    char hdr[44];
    if (fread(hdr, 1, 44, f) != 44 || memcmp(hdr, "RIFF", 4))
        fseek(f, 0, SEEK_SET);

    struct tetra_rx_config cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.cb = onEvent;
    cfg.promiscuous = true;
    tetra_dmo_init(&dmo, &cfg);
    tetraBurst_init(&demod, gain, seed ? eqInit : NULL);

    static int16_t buf[HALF_SAMPLES];
    static int8_t soft[TETRA_BURST_SOFT_MAX(HALF_SAMPLES)];
    uint32_t crc = 0;
    size_t n, bits = 0, most = 0;
    while ((n = fread(buf, 2, HALF_SAMPLES, f)) > 0) {
        size_t k = tetraBurst_process(&demod, buf, n, soft);
        most = k > most ? k : most;
        tetra_dmo_push_soft(&dmo, soft, k);
        if (tetra_dmo_crc_ok(&dmo) != crc) {
            crc = tetra_dmo_crc_ok(&dmo);
            tetraBurst_signalOk(&demod);
        }
        total += n;
        bits += k;
    }
    printf("secs %.1f bursts %u good %u err %u%% cfo %d traffic %u frames %u "
           "bad %u calls %u sds %u presence %u locks %u maxbits %zu/%zu "
           "rate %.1f eq %.3f %.3f %.3f eqresets %u\n",
           total / 48000.0, demod.bursts, demod.goodBursts,
           tetraBurst_phaseError(&demod), tetraBurst_carrierOffset(&demod),
           nTraffic, 2 * nTraffic, 2 * nTraffic - nGood, nCalls, nSds,
           nPresence, nLocks, most, sizeof(soft), bits * 48000.0 / total,
           demod.eq[3], demod.eq[4], demod.eq[5], demod.eqResets);
    return 0;
}
