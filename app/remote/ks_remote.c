/* SPDX-License-Identifier: MPL-2.0 */
/* keySTEP ONE - RemoteFM1 USB integration */

#ifndef PLAT_HOST

#include "remote_proto.h"
#include "rfm1.h"

#define KS_RF_BODY_MAX 256u

static rf_bk_t ks_rf_parser;
static rf_tstats_t ks_rf_stats;
static uint8_t ks_rf_body[KS_RF_BODY_MAX];
static uint32_t ks_rf_seq;
static uint32_t ks_rf_resets;
static uint8_t ks_rf_ready;

static int ks_rf_send(uint32_t cmd,
                      const uint8_t *body,
                      uint32_t n)
{
    uint8_t h[RF_BK_HDR];

    if (usb_vendor_room() < RF_BK_HDR + n)
        return 0;

    rf_bk_header(h, cmd, n, ks_rf_seq);

    if (usb_vendor_send(h, RF_BK_HDR, body, n) != 1)
        return 0;

    ks_rf_seq++;
    return 1;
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

    h[25] = 0x0Bu;
    h[26] = 0;

    rf_wr32(h+31, FELUCCA_VENDOR_IN_N);
    rf_wr32(h+35, FELUCCA_VENDOR_OUT_N);
    rf_wr16(h+39, 0);
    rf_wr16(h+41, KS_RF_BODY_MAX);

    for (i = 0; i < sizeof(id)-1 && i < 8; i++)
        h[43+i] = id[i];

    rf_wr16(h+RFM_HELLO_SCREEN_W, 240);
    rf_wr16(h+RFM_HELLO_SCREEN_H, 240);
    rf_wr16(h+RFM_HELLO_CAPS, 0);

    h[RFM_HELLO_INFLIGHT] = 1;
    h[RFM_HELLO_SESSION] = 0;

    for (i = 0; i < sizeof(ver)-1 && i < 8; i++)
        h[RFM_HELLO_FWVER+i] = ver[i];

    ks_rf_send(RF_HELLO_R, h, sizeof(h));
}

static void ks_rf_message(void *ctx,
                         uint32_t cmd,
                         const uint8_t *body,
                         uint32_t len)
{
    (void)ctx;

    if (cmd == RF_HELLO && len == 0)
        ks_rf_hello();

    else if (cmd == RF_ECHO)
        ks_rf_send(RF_ECHO_R, body, len);
}

static void ks_rf_poll(void)
{
    uint8_t b[128];
    uint32_t n, k;

    if (!ks_rf_ready || ks_rf_resets != usb.resets) {
        ks_rf_parser = (rf_bk_t){0};
        ks_rf_resets = usb.resets;
        ks_rf_seq = 0;

        rf_body_init(&ks_rf_parser.b,
                     &ks_rf_stats,
                     ks_rf_body,
                     sizeof(ks_rf_body),
                     ks_rf_message,
                     0);

        ks_rf_ready = 1;
    }

    if (plat_usb_host_state() != USBH_OFF)
        return;

    if (!usb.up || !usb.config || usb.suspended)
        return;

    for (k = 0; k < 4; k++) {
        if (!usb_vendor_avail())
            break;

        n = usb_vendor_read(b, sizeof(b));

        if (!n)
            break;

        rf_bk_feed(&ks_rf_parser, b, n);
    }
}

#else

static void ks_rf_poll(void) {}

#endif
