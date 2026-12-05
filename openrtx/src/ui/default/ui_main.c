/*
 * SPDX-FileCopyrightText: Copyright 2020-2026 OpenRTX Contributors
 * 
 * SPDX-License-Identifier: GPL-3.0-or-later
 */

#include "interfaces/platform.h"
#include "interfaces/cps_io.h"
#include "interfaces/delays.h"
#include <stdio.h>
#include <stdint.h>
#include "ui/ui_default.h"
#include <string.h>
#include "ui/ui_strings.h"
#include "core/utils.h"
#include "ui/utils.h"
#ifdef CONFIG_TETRA
#include "protocols/TETRA/TetraStatus.h"

/* An SDS text stays on the main screen this long */
#define TETRA_SDS_SHOW_MS 30000

/*
 * Text beside a symbol keeps this far from where gfx_drawSymbol() says the
 * symbol ends: the symbol bitmaps are wider than their advance (13 against
 * 9 pixels at 8 pt), and a gap keeps the two apart.
 */
#define TETRA_SYMBOL_GAP 6

/**
 * Print, centred on a line, the first of several texts that fits clear of a
 * left margin and the same margin on the right, measured in the font; the
 * last one is printed in any case. gfx_print() does not clip: text wider
 * than the screen wraps onto the line below.
 *
 * @param pos: line position.
 * @param font: font.
 * @param left: left margin, pixels.
 * @param texts: candidate texts, longest first.
 * @param n: number of candidates.
 */
static void _ui_printFit(point_t pos, fontSize_t font, uint16_t left,
                         const char *const *texts, size_t n)
{
    uint16_t avail = 0;
    if (CONFIG_SCREEN_WIDTH > 2 * left)
        avail = CONFIG_SCREEN_WIDTH - 2 * left;

    size_t i = 0;
    while (i + 1 < n && gfx_getTextWidth(font, texts[i]) > avail)
        i++;
    gfx_print(pos, font, TEXT_ALIGN_CENTER, color_white, "%s", texts[i]);
}

/**
 * Draw a symbol at the left of a line and centre a text clear of it.
 */
static void _ui_printWithSymbol(point_t pos, symbolSize_t symSize,
                                symbol_t symbol, fontSize_t font,
                                const char *const *texts, size_t n)
{
    point_t end = gfx_drawSymbol(pos, symSize, TEXT_ALIGN_LEFT, color_white,
                                 symbol);
    _ui_printFit(pos, font, end.x + TETRA_SYMBOL_GAP, texts, n);
}

/**
 * Format an SSI, or a dash if it is not known.
 */
static void _ui_formatSsi(char *buf, size_t size, const char *prefix,
                          uint32_t ssi)
{
    if (ssi != 0)
        snprintf(buf, size, "%s%lu", prefix, (unsigned long)ssi);
    else
        snprintf(buf, size, "%s-", prefix);
}

/**
 * Check whether a TETRA call takes over the main screen.
 */
static bool _ui_tetraCallShown(const struct tetraStatus *ts)
{
    return ts->sync && ts->call;
}

/**
 * TETRA direct mode: how the channel is relayed, and the network.
 */
static void _ui_formatDmo(char *buf, size_t len, const struct tetraStatus *ts)
{
    static const char *const relays[] = { "Direct", "Repeater", "Gateway",
                                          "Rep/Gate" };
    if (ts->relay == 0)
        snprintf(buf, len, "DMO %s", relays[0]);
    else
        snprintf(buf, len, "%s %u", relays[ts->relay & 3], ts->relayAddr);
}

/**
 * TETRA cell or call information, from line 1 to line 4 during a call,
 * on line 2 otherwise.
 */
static void _ui_drawTetraInfo(void)
{
    struct tetraStatus ts;
    tetra_getStatus(&ts);
    const uint16_t pad = layout.horizontal_pad;
    char a[32], b[32], c[32];

    if (_ui_tetraCallShown(&ts)) {
        // Talking party
        _ui_formatSsi(a, sizeof(a), "", ts.talker);
        const char *talker[] = { a };
        _ui_printWithSymbol(layout.line1_pos, layout.line1_symbol_size,
                            SYMBOL_CALL_MADE, layout.line1_font, talker, 1);

        // Called group or individual
        _ui_formatSsi(a, sizeof(a), ts.callGroup ? "G " : "", ts.callDst);
        const char *called[] = { a };
        _ui_printWithSymbol(layout.line2_pos, layout.line2_symbol_size,
                            SYMBOL_CALL_RECEIVED, layout.line2_font, called,
                            1);

        // Cell, without a symbol: the text is too wide to go beside one
        if (ts.dmo) {
            _ui_formatDmo(b, sizeof(b), &ts);
            snprintf(a, sizeof(a), "%.16s %u-%u", b,
                     (unsigned)(ts.dmoMni >> 14),
                     (unsigned)(ts.dmoMni & 0x3fff));
            if (ts.dmoMni == 0)
                memcpy(a, b, sizeof(a));
        } else {
            snprintf(a, sizeof(a), "%u-%u LA %u", ts.mcc, ts.mnc, ts.la);
            snprintf(b, sizeof(b), "%u-%u", ts.mcc, ts.mnc);
        }
        const char *cell[] = { a, b };
        _ui_printFit(layout.line3_pos, layout.line3_font, pad, cell, 2);

        // Call state
        if (ts.callEncrypted) {
            const char *enc[] = { "Encrypted" };
            _ui_printWithSymbol(layout.line4_pos, layout.line4_symbol_size,
                                SYMBOL_LOCK, layout.line4_font, enc, 1);
        } else {
            const char *voice = ts.voice ? "Voice" : "Idle";
            snprintf(a, sizeof(a), "%s, call %u", voice, ts.callId);
            const char *state[] = { a, voice };
            _ui_printFit(layout.line4_pos, layout.line4_font, pad,
                         ts.callId != 0 ? state : state + 1,
                         ts.callId != 0 ? 2 : 1);
        }
        return;
    }

    if (!ts.sync) {
        const char *searching[] = { "T searching" };
        _ui_printFit(layout.line2_pos, layout.line2_font, pad, searching, 1);
        return;
    }

    if (ts.dmo) {
        _ui_formatDmo(b, sizeof(b), &ts);
        snprintf(a, sizeof(a), "T %.16s", b);
        const char *channel[] = { a, b };
        _ui_printFit(layout.line2_pos, layout.line2_font, pad, channel, 2);
        return;
    }

    /* No symbol: centred, the cell text reaches the left edge (as in M17) */
    if (ts.sysinfo) {
        const char *enc = ts.airEncryption ? " enc" : "";
        snprintf(a, sizeof(a), "T %u-%u LA %u%s", ts.mcc, ts.mnc, ts.la, enc);
        snprintf(b, sizeof(b), "T %u-%u%s", ts.mcc, ts.mnc, enc);
        snprintf(c, sizeof(c), "T %u-%u", ts.mcc, ts.mnc);
        const char *cell[] = { a, b, c };
        _ui_printFit(layout.line2_pos, layout.line2_font, pad, cell, 3);
    } else {
        snprintf(a, sizeof(a), "T %u-%u CC %u", ts.mcc, ts.mnc,
                 ts.colourCode);
        snprintf(b, sizeof(b), "T %u-%u", ts.mcc, ts.mnc);
        const char *cell[] = { a, b };
        _ui_printFit(layout.line2_pos, layout.line2_font, pad, cell, 2);
    }
}

/**
 * TETRA line 1 in VFO mode, when no call is shown: the last SDS (scrolling)
 * or the demodulator quality.
 */
static void _ui_drawTetraLine1(ui_state_t *ui_state)
{
    struct tetraStatus ts;
    tetra_getStatus(&ts);
    const uint16_t pad = layout.horizontal_pad;

    if (_ui_tetraCallShown(&ts))
        return;

    long long now = getTick();
    if (ts.sdsSrc != 0 && now - ts.sdsTime < TETRA_SDS_SHOW_MS) {
        char text[96];
        char msg[14];
        snprintf(text, sizeof(text), "%lu: %s   ", (unsigned long)ts.sdsSrc,
                 ts.sds);
        scrollTextPeek(text, msg, sizeof(msg),
                       ui_state->m17_meta_text_scroll_position);
        if (now - ui_state->m17_meta_text_last_scroll_tick >= 100) {
            scrollTextAdvance(text, sizeof(msg),
                              &ui_state->m17_meta_text_scroll_position);
            ui_state->m17_meta_text_last_scroll_tick = now;
        }
        /* Wide characters: show fewer of them */
        size_t len = strlen(msg);
        while (len > 1
               && gfx_getTextWidth(layout.line1_font, msg)
                      > CONFIG_SCREEN_WIDTH - 2 * pad)
            msg[--len] = '\0';
        gfx_print(layout.line1_pos, layout.line1_font, TEXT_ALIGN_CENTER,
                  color_white, "%s", msg);
        return;
    }

    // Phase error, carrier offset, lost sample blocks, resyncs
    ui_state->m17_meta_text_scroll_position = 0;
    char a[40], b[40], c[24], d[8];
    snprintf(a, sizeof(a), "e%u%% %+dHz o%u r%u", ts.phaseErr, ts.carrierHz,
             ts.overruns, ts.resyncs);
    snprintf(b, sizeof(b), "e%u%% %+d o%u r%u", ts.phaseErr, ts.carrierHz,
             ts.overruns, ts.resyncs);
    snprintf(c, sizeof(c), "e%u%% %+dHz", ts.phaseErr, ts.carrierHz);
    snprintf(d, sizeof(d), "e%u%%", ts.phaseErr);
    const char *demod[] = { a, b, c, d };
    _ui_printFit(layout.line1_pos, layout.line1_font, pad, demod, 4);
}
#endif

/**
 * Check whether the current mode shows a call instead of the frequency.
 */
static bool _ui_callShown(void)
{
#ifdef CONFIG_M17
    rtxStatus_t status = *rtx_getStatus();
    if ((status.opMode == OPMODE_M17) && status.lsfOk)
        return true;
#endif
#ifdef CONFIG_TETRA
    if (last_state.channel.mode == OPMODE_TETRA) {
        struct tetraStatus ts;
        tetra_getStatus(&ts);
        return _ui_tetraCallShown(&ts);
    }
#endif
    return false;
}
#include "core/messages.h"

void _ui_drawMainBackground()
{
    // Print top bar line of hline_h pixel height
    gfx_drawHLine(layout.top_h, layout.hline_h, color_grey);
    // Print bottom bar line of 1 pixel height
    gfx_drawHLine(CONFIG_SCREEN_HEIGHT - layout.bottom_h - 1, layout.hline_h, color_grey);
}

void _ui_drawMainTop(ui_state_t * ui_state)
{
#ifdef CONFIG_RTC
    // Print clock on top bar
    datetime_t local_time = utcToLocalTime(last_state.time,
                                           last_state.settings.utc_timezone);
    gfx_print(layout.top_pos, layout.top_font, TEXT_ALIGN_CENTER,
              color_white, "%02d:%02d:%02d", local_time.hour,
              local_time.minute, local_time.second);
#endif
    // If the radio has no built-in battery, print input voltage
#ifdef CONFIG_BAT_NONE
    gfx_print(layout.top_pos, layout.top_font, TEXT_ALIGN_RIGHT,
              color_white,"%u.%uV", last_state.v_bat/1000, (last_state.v_bat % 1000) /100);
#else
    if(last_state.settings.showBatteryIcon) {
        // print battery icon on top bar, use 4 px padding
        uint16_t bat_width = CONFIG_SCREEN_WIDTH / 9;
        uint16_t bat_height = layout.top_h - (layout.status_v_pad * 2);
        point_t bat_pos = {CONFIG_SCREEN_WIDTH - bat_width - layout.horizontal_pad,
                        layout.status_v_pad};
        gfx_drawBattery(bat_pos, bat_width, bat_height, last_state.charge);
    } else {
        // print the battery percentage
        point_t bat_pos = {layout.top_pos.x, layout.top_pos.y - 2};
        gfx_print(bat_pos , FONT_SIZE_6PT, TEXT_ALIGN_RIGHT,
        color_white,"%d%%", last_state.charge);
    }
#endif
    point_t icon_pos = layout.top_pos;
    if (ui_state->input_locked == true)
      icon_pos = gfx_drawSymbol(icon_pos, layout.top_symbol_size,
                                TEXT_ALIGN_LEFT, color_white, SYMBOL_LOCK);
#ifdef CONFIG_MESSAGES
    if (messages_countUnread() > 0)
      gfx_drawSymbol(icon_pos, layout.top_symbol_size, TEXT_ALIGN_LEFT,
                     color_white, SYMBOL_MAIL);
#endif
}

void _ui_drawBankChannel()
{
    // Print Bank number, channel number and Channel name
    uint16_t b = (last_state.bank_enabled) ? last_state.bank : 0;
    gfx_print(layout.line1_pos, layout.line1_font, TEXT_ALIGN_CENTER,
              color_white, "%01d-%03d: %.12s",
              b, last_state.channel_index + 1, last_state.channel.name);
}

const char* _ui_getToneEnabledString(bool tone_tx_enable, bool tone_rx_enable,
        bool use_abbreviation)
{
    const char *strings[2][4] = {
        {
            currentLanguage->None,
            currentLanguage->Encode,
            currentLanguage->Decode,
            currentLanguage->Both,
        }, {
            "N",
            "T",
            "R",
            "B"
        }
    };


    uint8_t index = (tone_rx_enable << 1) | (tone_tx_enable);
    return strings[use_abbreviation][index];
}

void _ui_drawModeInfo(ui_state_t* ui_state)
{
    char bw_str[8] = { 0 };

    switch(last_state.channel.mode)
    {
        case OPMODE_FM:

            // Get Bandwidth string
            if(last_state.channel.bandwidth == BW_12_5)
                sniprintf(bw_str, 8, "NFM");
            else if(last_state.channel.bandwidth == BW_25)
                sniprintf(bw_str, 8, "FM");

            // Get encdec string
            bool tone_tx_enable = last_state.channel.fm.txToneEn;
            bool tone_rx_enable = last_state.channel.fm.rxToneEn;
            // Print Bandwidth, Tone and encdec info
            if (tone_tx_enable || tone_rx_enable)
            {
                uint16_t tone = ctcss_tone[last_state.channel.fm.txTone];
                gfx_print(layout.line2_pos, layout.line2_font, TEXT_ALIGN_CENTER,
                          color_white, "%s %d.%d %s", bw_str, (tone / 10),
                          (tone % 10), _ui_getToneEnabledString(tone_tx_enable, tone_rx_enable, true));
            }
            else
            {
                gfx_print(layout.line2_pos, layout.line2_font, TEXT_ALIGN_CENTER,
                          color_white, "%s", bw_str );
            }
            break;

        case OPMODE_DMR:
            // Print talkgroup
            gfx_print(layout.line2_pos, layout.line2_font, TEXT_ALIGN_CENTER,
                    color_white, "DMR TG%s", "");
            break;

        #ifdef CONFIG_M17
        case OPMODE_M17:
        {
            // Print M17 Destination ID on line 3 of 3
            rtxStatus_t rtxStatus = *rtx_getStatus();

            if(rtxStatus.lsfOk)
            {
                // Destination address
                gfx_drawSymbol(layout.line2_pos, layout.line2_symbol_size, TEXT_ALIGN_LEFT,
                               color_white, SYMBOL_CALL_RECEIVED);

                gfx_print(layout.line2_pos, layout.line2_font, TEXT_ALIGN_CENTER,
                          color_white, "%s", rtxStatus.M17_dst);

                // Source address
                gfx_drawSymbol(layout.line1_pos, layout.line1_symbol_size, TEXT_ALIGN_LEFT,
                               color_white, SYMBOL_CALL_MADE);

                gfx_print(layout.line1_pos, layout.line2_font, TEXT_ALIGN_CENTER,
                          color_white, "%s", rtxStatus.M17_src);

                // RF link (if present)
                if(rtxStatus.M17_link[0] != '\0')
                {
                    gfx_drawSymbol(layout.line4_pos, layout.line3_symbol_size, TEXT_ALIGN_LEFT,
                                   color_white, SYMBOL_ACCESS_POINT);

                    gfx_print(layout.line4_pos, layout.line2_font, TEXT_ALIGN_CENTER,
                              color_white, "%s", rtxStatus.M17_link);
                }

                // Meta text (if present)
                if(rtxStatus.M17_meta_text[0] != '\0')
                {
                    char msg[14];
                    
                    // Always display current position
                    scrollTextPeek(rtxStatus.M17_meta_text, msg, sizeof(msg),
                                   ui_state->m17_meta_text_scroll_position);
                    // Only advance scroll every 100ms
                    long long now = getTick();
                    if(now - ui_state->m17_meta_text_last_scroll_tick >= 100)
                    {
                        scrollTextAdvance(rtxStatus.M17_meta_text, sizeof(msg),
                                          &ui_state->m17_meta_text_scroll_position);
                        ui_state->m17_meta_text_last_scroll_tick = now;
                    }
                    gfx_print(layout.line3_pos, layout.line2_font, TEXT_ALIGN_CENTER,
                              color_white, "%s", msg);
                }
                // Reflector (if present)
                else if(rtxStatus.M17_refl[0] != '\0')
                {                    
                    gfx_drawSymbol(layout.line3_pos, layout.line4_symbol_size, TEXT_ALIGN_LEFT,
                                   color_white, SYMBOL_NETWORK);

                    gfx_print(layout.line3_pos, layout.line2_font, TEXT_ALIGN_CENTER,
                              color_white, "%s", rtxStatus.M17_refl);
                }
                
                // Reset scroll position when meta text becomes empty
                if(rtxStatus.M17_meta_text[0] == '\0')
                {
                    ui_state->m17_meta_text_scroll_position = 0;
                }
            }
            else
            {
                const char *dst = NULL;
                if(ui_state->edit_mode)
                {
                    dst = ui_state->new_callsign;
                }
                else
                {
                    if(strnlen(rtxStatus.destination_address, 10) == 0)
                        dst = currentLanguage->broadcast;
                    else
                        dst = rtxStatus.destination_address;
                }

                gfx_print(layout.line2_pos, layout.line2_font, TEXT_ALIGN_CENTER,
                          color_white, "M17 #%s", dst);
            }
            break;
        }
        #endif

        #ifdef CONFIG_TETRA
        case OPMODE_TETRA:
            (void) ui_state;
            _ui_drawTetraInfo();
            break;
        #endif
    }
}

void _ui_drawFrequency()
{
    freq_t freq = platform_getPttStatus() ? last_state.channel.tx_frequency
                                          : last_state.channel.rx_frequency;

    char freq_str[16] = {0};
    sniprintf(freq_str, sizeof(freq_str), "%03lu.%05lu",
              (freq / 1000000lu), (freq % 1000000lu) / 10);

    size_t len = strlen(freq_str);
    char main_str[16] = {0};
    char small_str[3] = {0};
    strncpy(main_str, freq_str, len - 2);
    strncpy(small_str, freq_str + len - 2, 2);

    fontSize_t small_font = FONT_SIZE_5PT;
    if (layout.line3_large_font > FONT_SIZE_6PT)
    {
        small_font = (fontSize_t)(layout.line3_large_font - 2);
    }

    uint16_t main_width = gfx_getTextWidth(layout.line3_large_font, main_str);
    uint16_t small_width = gfx_getTextWidth(small_font, small_str);
    uint16_t total_width = main_width + small_width;
    int16_t start_x = (CONFIG_SCREEN_WIDTH - total_width) / 2;

    point_t main_pos = { (uint16_t)start_x, layout.line3_large_pos.y };
    gfx_print(main_pos, layout.line3_large_font, TEXT_ALIGN_LEFT,
              color_white, "%s", main_str);

    point_t small_pos = { (uint16_t)(start_x + main_width), layout.line3_large_pos.y };
    gfx_print(small_pos, small_font, TEXT_ALIGN_LEFT,
              color_white, "%s", small_str);
}

void _ui_drawVFOMiddleInput(ui_state_t* ui_state)
{
    // Add inserted number to string, skipping "Rx: "/"Tx: " and "."
    uint8_t insert_pos = ui_state->input_position + 3;
    if(ui_state->input_position > 3) insert_pos += 1;
    char input_char = ui_state->input_number + '0';

    if(ui_state->input_set == SET_RX)
    {
        if(ui_state->input_position == 0)
        {
            gfx_print(layout.line2_pos, layout.input_font, TEXT_ALIGN_CENTER,
                      color_white, ">Rx:%03lu.%04lu",
                      (unsigned long)ui_state->new_rx_frequency/1000000,
                      (unsigned long)(ui_state->new_rx_frequency%1000000)/100);
        }
        else
        {
            // Replace Rx frequency with underscorses
            if(ui_state->input_position == 1)
                strcpy(ui_state->new_rx_freq_buf, ">Rx:___.____");
            ui_state->new_rx_freq_buf[insert_pos] = input_char;
            gfx_print(layout.line2_pos, layout.input_font, TEXT_ALIGN_CENTER,
                      color_white, ui_state->new_rx_freq_buf);
        }
        gfx_print(layout.line3_large_pos, layout.input_font, TEXT_ALIGN_CENTER,
                  color_white, " Tx:%03lu.%04lu",
                  (unsigned long)last_state.channel.tx_frequency/1000000,
                  (unsigned long)(last_state.channel.tx_frequency%1000000)/100);
    }
    else if(ui_state->input_set == SET_TX)
    {
        gfx_print(layout.line2_pos, layout.input_font, TEXT_ALIGN_CENTER,
                  color_white, " Rx:%03lu.%04lu",
                  (unsigned long)ui_state->new_rx_frequency/1000000,
                  (unsigned long)(ui_state->new_rx_frequency%1000000)/100);
        // Replace Rx frequency with underscorses
        if(ui_state->input_position == 0)
        {
            gfx_print(layout.line3_large_pos, layout.input_font, TEXT_ALIGN_CENTER,
                      color_white, ">Tx:%03lu.%04lu",
                      (unsigned long)ui_state->new_rx_frequency/1000000,
                      (unsigned long)(ui_state->new_rx_frequency%1000000)/100);
        }
        else
        {
            if(ui_state->input_position == 1)
                strcpy(ui_state->new_tx_freq_buf, ">Tx:___.____");
            ui_state->new_tx_freq_buf[insert_pos] = input_char;
            gfx_print(layout.line3_large_pos, layout.input_font, TEXT_ALIGN_CENTER,
                      color_white, ui_state->new_tx_freq_buf);
        }
    }
}

void _ui_drawMainBottom()
{
    // Squelch bar
    rssi_t   rssi = last_state.rssi;
    uint8_t  squelch = last_state.settings.sqlLevel;
    uint8_t  volume = last_state.volume;
    uint16_t meter_width = CONFIG_SCREEN_WIDTH - 2 * layout.horizontal_pad;
    uint16_t meter_height = layout.bottom_h;
    point_t meter_pos = { layout.horizontal_pad,
                          CONFIG_SCREEN_HEIGHT - meter_height - layout.bottom_pad};
    uint8_t mic_level = platform_getMicLevel();
    switch(last_state.channel.mode)
    {
        case OPMODE_FM:
            gfx_drawSmeter(meter_pos,
                           meter_width,
                           meter_height,
                           rssi,
                           squelch,
                           volume,
                           true,
                           yellow_fab413);
            break;
        case OPMODE_DMR:
            gfx_drawSmeterLevel(meter_pos,
                                meter_width,
                                meter_height,
                                rssi,
                                mic_level,
                                volume,
                                true);
            break;
        #ifdef CONFIG_M17
        case OPMODE_M17:
            gfx_drawSmeterLevel(meter_pos,
                                meter_width,
                                meter_height,
                                rssi,
                                mic_level,
                                volume,
                                true);
            break;
        #endif
        #ifdef CONFIG_TETRA
        case OPMODE_TETRA:
            gfx_drawSmeterLevel(meter_pos,
                                meter_width,
                                meter_height,
                                rssi,
                                mic_level,
                                volume,
                                true);
            break;
        #endif
    }
}

void _ui_drawMainVFO(ui_state_t* ui_state)
{
    gfx_clearScreen();
    _ui_drawMainTop(ui_state);
    _ui_drawModeInfo(ui_state);

    // Show VFO frequency unless the mode shows a call (M17 LSF, TETRA call)
    if(_ui_callShown() == false)
        _ui_drawFrequency();

    #ifdef CONFIG_TETRA
    if(last_state.channel.mode == OPMODE_TETRA)
        _ui_drawTetraLine1(ui_state);
    #endif

    _ui_drawMainBottom();
}

void _ui_drawMainVFOInput(ui_state_t* ui_state)
{
    gfx_clearScreen();
    _ui_drawMainTop(ui_state);
    _ui_drawVFOMiddleInput(ui_state);
    _ui_drawMainBottom();
}

void _ui_drawMainMEM(ui_state_t* ui_state)
{
    gfx_clearScreen();
    _ui_drawMainTop(ui_state);
    _ui_drawModeInfo(ui_state);

    // Show channel data unless the mode shows a call (M17 LSF, TETRA call)
    if(_ui_callShown() == false)
    {
        _ui_drawBankChannel();
        _ui_drawFrequency();
    }

    _ui_drawMainBottom();
}
