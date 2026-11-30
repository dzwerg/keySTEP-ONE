/* SPDX-License-Identifier: MPL-2.0 */
/* keySTEP ONE - RemoteFM1 USB integration */

#ifndef PLAT_HOST

#include "remote_proto.h"
#include "rfm1.h"
#include "rfm_draw.h"
#include "rfm_draw.c"


static uint32_t ks_rf_resets;
static uint8_t ks_rf_ready;
static uint8_t ks_rf_transport;
static uint8_t ks_rf_session;
static uint8_t ks_rf_session_transport;
static uint16_t ks_rf_keepalive;
static uint32_t ks_rf_last_rx;
static uint32_t ks_rf_last_panel;
static uint32_t ks_rf_keys;
static uint32_t ks_rf_buttons;
static int16_t ks_rf_enc[RFM_NENC];
static int32_t ks_rf_master = -1;
static uint32_t ks_rf_glo_start;
static uint8_t ks_rf_glo_held;

static uint16_t ks_rf_rowbuf[RFM_W];
static uint32_t ks_rf_frame_bytes;
static uint32_t ks_rf_frame_error;
static uint8_t ks_rf_ack_pending;
static uint8_t ks_rf_ack_transport;
static uint8_t ks_rf_ack[RFM_ACK_LEN];

#define KS_RF_STAGE_PX 960u

static uint16_t ks_rf_stage[2][KS_RF_STAGE_PX];

static struct {
    uint32_t x, y, w, n, half;
} ks_rf_rows;

static void ks_rf_rows_flush(void)
{
    if (!ks_rf_rows.n)
        return;

    lcd_sync();

    lcd_blit(
        ks_rf_rows.x,
        ks_rf_rows.y,
        ks_rf_rows.w,
        ks_rf_rows.n,
        ks_rf_stage[ks_rf_rows.half]
    );

    ks_rf_rows.half ^= 1u;
    ks_rf_rows.n = 0u;
}

static void ks_rf_row(void *ctx,
                      uint32_t x, uint32_t y,
                      uint32_t w, const uint16_t *px)
{
    uint16_t *dst;
    uint32_t i;

    (void)ctx;

    if (!ks_remote_mode || !ks_rf_session)
        return;

    if (ks_rf_rows.n &&
        (x != ks_rf_rows.x ||
         w != ks_rf_rows.w ||
         y != ks_rf_rows.y + ks_rf_rows.n ||
         (ks_rf_rows.n + 1u) * w > KS_RF_STAGE_PX))
        ks_rf_rows_flush();

    if (!ks_rf_rows.n) {
        ks_rf_rows.x = x;
        ks_rf_rows.y = y;
        ks_rf_rows.w = w;
    }

    dst = ks_rf_stage[ks_rf_rows.half]
          + ks_rf_rows.n * w;

    for (i = 0; i < w; i++)
        dst[i] = px[i];

    ks_rf_rows.n++;
}
static const rfm_draw_t ks_rf_draw = {
    .fb = 0,
    .dirty = 0,
    .ctx = 0,
    .row = ks_rf_row,
    .rowbuf = ks_rf_rowbuf
};

static const uint8_t ks_rf_btn_map[RFM_NBTN] = {
    B_OCTDN, B_OCTUP, B_FX, B_SEL,
    B_ENV, B_LFO, B_EDIT, B_GLO,
    B_HOME, B_SAVE, B_ARP, B_SEQ,
    B_PLAY, B_REC
};

static const uint8_t ks_rf_enc_map[NE] = {
    0, 1, 6, 2, 3, 4, 5
};

static void ks_rf_led_map(const uint8_t *m,
                          uint32_t *btn,
                          uint32_t *keys)
{
    uint32_t c, r;

    *btn = 0;
    *keys = 0;

    for (c = 0; c < RFM_NCOL; c++) {
        for (r = 1; r < 5u; r++) {
            int id;

            if (!(m[c] & (1u << r)))
                continue;

            id = FM1_KEYMAP[r][c];

            if (id >= 14)
                *keys |= 1u << (id - 14);
            else if (id >= 0)
                *btn |= 1u << ks_rf_btn_map[id];
            else if (c == 8u && r == 1u)
                *btn |= LED_PLAY_GREEN;
        }
    }
}

static void ks_rf_leds(const uint8_t *b, uint32_t len)
{
    uint8_t lit[RFM_NCOL];
    uint8_t mid[RFM_NCOL];
    uint8_t faint[RFM_NCOL];

    uint32_t c;
    uint32_t lb, lk, mb, mk, fb, fk;

    if (!ks_rf_session || len < RFM_LEDS_LEN)
        return;

    for (c = 0; c < RFM_NCOL; c++) {
        lit[c] = b[RFM_LEDS_LIT + c];

        if (c == 8u &&
            (b[RFM_LEDS_FLAGS] &
             RFM_LEDS_F_PLAY_GREEN))
            lit[c] |= 0x02u;

        mid[c] =
            (b[RFM_LEDS_MID + c] |
             b[RFM_LEDS_DIM + c]) & ~lit[c];

        faint[c] =
            b[RFM_LEDS_FAINT + c] &
            ~lit[c] & ~mid[c];
    }

    ks_rf_led_map(lit, &lb, &lk);
    ks_rf_led_map(mid, &mb, &mk);
    ks_rf_led_map(faint, &fb, &fk);

    mb &= ~lb;
    mk &= ~lk;

    plat_lights(lb, lk,
                (mb | fb) & ~lb,
                (mk | fk) & ~lk, 2);

    plat_lights_mid(
        mb & ((1u << NB) - 1u), mk);
}

static uint32_t ks_rf_map_buttons(uint32_t raw)
{
    uint32_t result = 0u;
    uint32_t i;

    for (i = 0; i < RFM_NBTN; i++)
        if (raw & (1u << ks_rf_btn_map[i]))
            result |= 1u << i;

    return result;
}

static void ks_rf_midi(uint32_t st, uint32_t d1, uint32_t d2)
{
    plat_midi_send(pkt3(st, d1, d2), TO_USB);
}

static uint8_t ks_rf_exit_pending;
static uint32_t ks_rf_exit_time;

static void ks_rf_release_panel(void)
{
    uint32_t i;

    for (i = 0; i < RFM_NKEYS; i++)
        if (ks_rf_keys & (1u << i))
            ks_rf_midi(
                0x80u | RFM_MIDI_KEY_CH,
                RFM_MIDI_KEY_NOTE0 + i, 0u);

    for (i = 0; i < RFM_NBTN; i++)
        if (ks_rf_buttons & (1u << i))
            ks_rf_midi(
                0x80u | RFM_MIDI_BTN_CH,
                i, 0u);

    ks_rf_keys = 0u;
    ks_rf_buttons = 0u;
}

static void ks_rf_input(void)
{
    uint32_t keys = plat_keys();
    uint32_t buttons = plat_buttons();
    uint32_t now = plat_ms();
    uint32_t ch, i;
    int32_t master, e, d;

        if (ks_rf_exit_pending) {
        if (now - ks_rf_exit_time >= 150u) {
            ks_rf_exit_pending = 0u;
            ks_rf_session = 0u;
            ks_rf_ack_pending = 0u;
            ks_rf_frame_bytes = 0u;
            ks_rf_frame_error = 0u;

            lcd_sync();

            plat_lights(0, 0, 0, 0, 0);
            plat_lights_mid(0, 0);

            knob_set(K_OPMODE, 0);

            ui.keys = keys;
            ui.btn = buttons;
        }
        return;
    }

    /* GLO long: return to keySTEP ONE. */
    if (buttons & (1u << B_GLO)) {
        if (!ks_rf_glo_held) {
            ks_rf_glo_held = 1u;
            ks_rf_glo_start = now;
        } else if (now - ks_rf_glo_start >= 1000u) {
            ks_rf_glo_held = 0u;

            ks_rf_release_panel();

            ks_rf_session = 0u;
            ks_rf_exit_pending = 1u;
            ks_rf_exit_time = now;

            return;
        }
    } else {
        ks_rf_glo_held = 0u;
    }

    if (!ks_rf_session)
        return;

    ch = keys ^ ks_rf_keys;

    for (i = 0; i < RFM_NKEYS; i++) {
        if (ch & (1u << i)) {
            uint32_t on = (keys >> i) & 1u;

            ks_rf_midi(
                (on ? 0x90u : 0x80u) | RFM_MIDI_KEY_CH,
                RFM_MIDI_KEY_NOTE0 + i,
                on ? RFM_MIDI_KEY_VEL : 0u
            );
        }
    }

    ks_rf_keys = keys;

    buttons = ks_rf_map_buttons(buttons);
    ch = buttons ^ ks_rf_buttons;

    for (i = 0; i < RFM_NBTN; i++) {
        if (ch & (1u << i)) {
            uint32_t on = (buttons >> i) & 1u;

            ks_rf_midi(
                (on ? 0x90u : 0x80u) | RFM_MIDI_BTN_CH,
                i,
                on ? RFM_MIDI_BTN_VEL : 0u
            );
        }
    }

    ks_rf_buttons = buttons;

    for (i = 0; i < RFM_NENC; i++) {
        e = plat_enc(i);
        ks_rf_enc[ks_rf_enc_map[i]] = (int16_t)(ks_rf_enc[ks_rf_enc_map[i]] + e);

        while (e) {
            d = e > 63 ? 63 : e < -63 ? -63 : e;

            ks_rf_midi(
                0xB0u | RFM_MIDI_BTN_CH,
                RFM_MIDI_ENC_CC0 + ks_rf_enc_map[i],
                (uint32_t)(64 + d)
            );

            e -= d;
        }
    }

    master = (int32_t)(plat_master() >> 2);

    if (master > 1023)
        master = 1023;

    if (ks_rf_master < 0 ||
        master - ks_rf_master >= 4 ||
        ks_rf_master - master >= 4) {

        uint32_t v14 = (uint32_t)master << 4;

        ks_rf_midi(
            0xB0u | RFM_MIDI_BTN_CH,
            RFM_MIDI_MASTER_MSB,
            v14 >> 7
        );

        ks_rf_midi(
            0xB0u | RFM_MIDI_BTN_CH,
            RFM_MIDI_MASTER_LSB,
            v14 & 127u
        );

        ks_rf_master = master;
    }
}

static int ks_rf_send(uint32_t cmd,
                      const uint8_t *body,
                      uint32_t n)
{
    uint8_t frame[160];
    uint32_t size;

    if (rf_packed_len(n) + 6u > sizeof(frame))
        return 0;

    size = rf_sx_encode(cmd, body, n, frame);

    if (plat_sysex_room() < size)
        return 0;

    return plat_sysex_send(frame, size) == 0;
}

static uint8_t ks_rf_trs[RFM_MIDI_IN_MAX];
static uint32_t ks_rf_trs_n;

static void ks_rf_trs_flush(void)
{
    if (!ks_rf_session) {
        ks_rf_trs_n = 0u;
        return;
    }

    if (!ks_rf_trs_n)
        return;

    ks_rf_transport = ks_rf_session_transport;

    if (ks_rf_send(RFM_MIDI_IN,
                   ks_rf_trs, ks_rf_trs_n))
        ks_rf_trs_n = 0u;
}

static void ks_rf_trs_poll(void)
{
    uint32_t pkt, st, n, i, k;
    int port;

    ks_rf_trs_flush();

    for (k = 0; k < 64u; k++) {

        uint32_t f = plat_lock();
        int have = plat_midi_in(&pkt, &port);
        plat_unlock(f);

        if (!have)
            break;

        if (port != PORT_TRS || !ks_rf_session)
            continue;

        st = (pkt >> 8) & 0xFFu;

        if ((st & 0xF0u) == 0xA0u ||
            (st & 0xF0u) == 0xD0u)
            continue;

        if (st == 0xF8u || st == 0xFAu ||
            st == 0xFBu || st == 0xFCu)
            n = 1u;
        else if (st >= 0x80u && st < 0xF0u)
            n = (st & 0xE0u) == 0xC0u ? 2u : 3u;
        else
            continue;

        if (ks_rf_trs_n + n > RFM_MIDI_IN_MAX)
            ks_rf_trs_flush();

        if (ks_rf_trs_n + n > RFM_MIDI_IN_MAX)
            continue;

        for (i = 0; i < n; i++)
            ks_rf_trs[ks_rf_trs_n++] =
                (uint8_t)((pkt >> (8u * (i + 1u))) &
                         (i ? 0x7Fu : 0xFFu));
    }

    ks_rf_trs_flush();
}

static void ks_rf_hello(void)
{
    uint8_t h[RFM_HELLO_LEN] = {0};
    static const char name[] = "RemoteFM1";
    static const char ver[] = "0.6-dev";
    static const char id[] = FELUCCA_ID;
    uint32_t i;

    for (i = 0; i < sizeof(name)-1; i++)
        h[i] = name[i];

    h[16] = RF_PROTO;

    for (i = 0; i < sizeof(ver)-1 && i < 8; i++)
        h[17+i] = ver[i];

    h[25] = RFM_TR_USB | RFM_TR_SX_HEARD;
    h[26] = 0;

    rf_wr32(h+31, 0u);
    rf_wr32(h+35, 0u);
    rf_wr16(h+29, SXQ);
    rf_wr16(h+39, 128u);
    rf_wr16(h+41, 0u);

    for (i = 0; i < sizeof(id)-1 && i < 8; i++)
        h[43+i] = id[i];

    rf_wr16(h+RFM_HELLO_SCREEN_W, 240);
    rf_wr16(h+RFM_HELLO_SCREEN_H, 240);
    rf_wr16(h+RFM_HELLO_CAPS, RFM_CAP_RLE | RFM_CAP_PAL | RFM_CAP_PLAY_GREEN | RFM_CAP_MIDI_IN);

    h[RFM_HELLO_INFLIGHT] = 1;
    h[RFM_HELLO_SESSION] = ks_rf_session;

    for (i = 0; i < sizeof(ver)-1 && i < 8; i++)
        h[RFM_HELLO_FWVER+i] = ver[i];

    ks_rf_send(RF_HELLO_R, h, sizeof(h));
}

static void ks_rf_panel(void)
{
    uint8_t b[RFM_PANEL_LEN] = {0};

    uint32_t i;

    for (i = 0; i < RFM_NENC; i++)
        rf_wr16(b + RFM_PANEL_ENC + 2u*i,
                (uint16_t)ks_rf_enc[i]);

    rf_wr16(b + RFM_PANEL_MASTER,
            ks_rf_master < 0 ? 0u : (uint32_t)ks_rf_master);

    rf_wr32(b + RFM_PANEL_KEYS, plat_keys());
    rf_wr16(b + RFM_PANEL_BUTTONS, ks_rf_map_buttons(plat_buttons()));

    b[RFM_PANEL_FLAGS] =
        ks_rf_session ? RFM_PANEL_F_SESSION : 0u;

    ks_rf_send(RFM_PANEL_R, b, sizeof(b));
    ks_rf_last_panel = plat_ms();
}

static void ks_rf_message(void *ctx,
                         uint32_t cmd,
                         const uint8_t *body,
                         uint32_t len)
{
    (void)ctx;

    if (!ks_remote_mode || ks_rf_exit_pending) return;

    ks_rf_last_rx = plat_ms();

    if (cmd == RFM_SESSION && len >= 1u) {
        ks_rf_session = body[0] != 0u;
        ks_rf_ack_pending = 0u;
        ks_rf_frame_bytes = 0u;
        ks_rf_frame_error = 0u;
        ks_rf_keys = 0u;
        ks_rf_buttons = 0u;
        ks_rf_master = -1;
        ks_rf_session_transport = ks_rf_transport;

        ks_rf_keepalive = len >= 3u ?
            (uint16_t)(body[1] | ((uint16_t)body[2] << 8)) : 0u;

        ks_rf_send(RFM_ACK, body, 0u);

        if (ks_rf_session)
            ks_rf_panel();

        return;
    }

    if (cmd == RFM_LEDS) {
        ks_rf_leds(body, len);
        return;
    }

    if (cmd == RFM_TILES && ks_rf_session) {
        rfm_draw_res_t r;
        uint32_t start = plat_ms();

        rfm_draw_tiles(&ks_rf_draw, body, len, &r);
        ks_rf_rows_flush();
        lcd_sync();

        ks_rf_frame_bytes += len;

        if (r.err)
            ks_rf_frame_error = 1u;

        if (r.err != RFM_DRAW_E_HDR &&
            (r.flags & RFM_TILES_F_END)) {

            uint8_t ack[RFM_ACK_LEN] = {0};

            rf_wr16(ack, r.frame);

            ack[2] = ks_rf_frame_error ?
                RFM_ACK_DECODE_ERR : 0u;

            rf_wr32(ack + 3,
                    (plat_ms() - start) * 1000u);

            rf_wr32(ack + 7, ks_rf_frame_bytes);

            if (!ks_rf_send(RFM_FRAME_ACK,
                            ack, sizeof(ack))) {
                uint32_t i;

                for (i = 0; i < RFM_ACK_LEN; i++)
                    ks_rf_ack[i] = ack[i];

                ks_rf_ack_transport = ks_rf_transport;
                ks_rf_ack_pending = 1u;
            }

            ks_rf_frame_bytes = 0u;
            ks_rf_frame_error = 0u;
        }

        return;
    }

    if (cmd == RFM_PANEL_REQ) {
        ks_rf_panel();
        return;
    }

    if (cmd == RF_HELLO)
        ks_rf_hello();

    else if (cmd == RF_ECHO)
        ks_rf_send(RF_ECHO_R, body, len);
}

static void ks_rf_poll(void)
{

    if (!ks_remote_mode)
        ks_rf_session = 0u;

    if (ks_rf_session && ks_rf_keepalive &&
        plat_ms() - ks_rf_last_rx >= ks_rf_keepalive)
        ks_rf_session = 0u;

    if (!ks_rf_ready || ks_rf_resets != usb.resets) {
        ks_rf_session = 0u;
        ks_rf_resets = usb.resets;



        ks_rf_ready = 1;
    }

    if (plat_usb_host_state() != USBH_OFF)
        return;

    if (!usb.up || !usb.config || usb.suspended)
        return;

    if (ks_rf_session && ks_rf_ack_pending) {
        ks_rf_transport = ks_rf_ack_transport;

        if (ks_rf_send(RFM_FRAME_ACK,
                       ks_rf_ack, sizeof(ks_rf_ack)))
            ks_rf_ack_pending = 0u;

        if (ks_rf_ack_pending)
            return;
    }

    if (ks_rf_session &&
        plat_ms() - ks_rf_last_panel >= 500u) {
        ks_rf_transport = ks_rf_session_transport;
        ks_rf_panel();
    }


}

static int ks_rf_sysex(const uint8_t *p, uint32_t n)
{
    static uint8_t body[4096];
    uint32_t len;

    if (n < 4u || p[0] != RF_SX_ID0 ||
        p[1] != RF_SX_ID1 || p[2] != RF_SX_ID2)
        return 0;

    if (plat_usb_host_state() != USBH_OFF)
        return 1;

    if (n - 4u > rf_packed_len(sizeof(body)))
        return 1;

    len = rf_unpack7(p + 4u, n - 4u, body);

    ks_rf_transport = RF_T_SX;
    ks_rf_message(0, p[3], body, len);

    return 1;
}

#else

static int ks_rf_sysex(const uint8_t *p, uint32_t n)
{
    (void)p;
    (void)n;
    return 0;
}

static void ks_rf_poll(void) {}

#endif
