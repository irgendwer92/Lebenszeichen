/* SPDX-License-Identifier: LGPL-3.0-or-later WITH LicenseRef-Lebenszeichen-static-linking-exception */
/*
 * The satellite's side of the setup over BLE (wire-format.md, "Setup over
 * BLE"), without Bluetooth: the adapter moves fragments between the GATT
 * characteristics and these functions.
 *
 *   lz_ble_init(&b, &platform, reader, installed, setup_buf, cap);
 *   on every RX write:   r = lz_ble_reasm_push(&rx, data, len, &msg, &mlen);
 *                        if (r == 1) lz_ble_receive(&b, msg, mlen, &event);
 *   on a button press while the code is shown: lz_ble_press(&b);
 *   after each call:     if (b.out_len) send b.out as fragments, b.out_len = 0
 *   events: LZ_BLE_EV_CODE (show b.code), LZ_BLE_EV_SETUP (b.setup,
 *   b.setup_len: lz_install), LZ_BLE_EV_WIFI (b.wifi_name, b.wifi_password),
 *   then lz_ble_status() for each step.
 *
 * Any error ends the session: the adapter disconnects and starts over.
 */
#ifndef LZ_BLE_H
#define LZ_BLE_H

#include <stddef.h>
#include <stdint.h>

#include "lz/lz.h"

#ifdef __cplusplus
extern "C" {
#endif

#define LZ_BLE_SERVICE_UUID "4f95136e-a776-489b-8e01-42757edbd79c"
#define LZ_BLE_RX_UUID "4f95136e-a776-489b-8e01-42757edbd79d"
#define LZ_BLE_TX_UUID "4f95136e-a776-489b-8e01-42757edbd79e"

#define LZ_BLE_MAX_MESSAGE 512
#define LZ_BLE_SETUP_PART 200
#define LZ_BLE_MAX_PARTS 80
#define LZ_BLE_TIMEOUT_SECS 120

enum {
    LZ_BLE_STEP_STORED = 0x01,
    LZ_BLE_STEP_WIFI_CONNECTED = 0x02,
    LZ_BLE_STEP_RELAY_REACHED = 0x03,
    LZ_BLE_STEP_SETUP_REFUSED = 0x81,
    LZ_BLE_STEP_WIFI_FAILED = 0x82,
    LZ_BLE_STEP_RELAY_NOT_REACHED = 0x83
};

enum { LZ_BLE_ABORT_CANCELLED = 1, LZ_BLE_ABORT_PROTOCOL = 2, LZ_BLE_ABORT_TIMEOUT = 3 };

enum {
    LZ_BLE_EV_NONE = 0,
    LZ_BLE_EV_OFFER,     /* the offer is in out: send it */
    LZ_BLE_EV_CODE,      /* show code; wait for the press */
    LZ_BLE_EV_CONFIRMED, /* the person confirmed on the phone */
    LZ_BLE_EV_PART,      /* a part of the setup arrived */
    LZ_BLE_EV_SETUP,     /* install setup/setup_len */
    LZ_BLE_EV_WIFI,      /* store wifi_name/wifi_password */
    LZ_BLE_EV_ABORT      /* the phone gave up: reason in abort_reason */
};

/* Puts fragments together. */
typedef struct {
    uint8_t buf[LZ_BLE_MAX_MESSAGE];
    size_t len;
} lz_ble_reasm;

/* 1 with msg/msg_len set when a message is complete, 0 for more, an error
 * otherwise. msg stays valid until the next push. */
int lz_ble_reasm_push(lz_ble_reasm *r, const uint8_t *frag, size_t len, const uint8_t **msg,
                      size_t *msg_len);

typedef struct {
    int state;
    lz_platform pf;
    uint8_t sk[32], pk[32], s[32];
    uint8_t reader[16];
    uint8_t installed;
    uint8_t commit[32];
    uint8_t key[32];
    uint64_t sent, received;
    uint8_t confirmed, pressed, got_payload;
    uint16_t next_part, part_count;
    uint8_t *setup;
    size_t setup_cap, setup_len;
    char code[7];
    uint8_t wifi_name_len, wifi_password_len;
    uint8_t wifi_name[32], wifi_password[64];
    uint8_t abort_reason;
    /* The message to send after a call, if out_len > 0. */
    uint8_t out[LZ_BLE_MAX_MESSAGE];
    size_t out_len;
} lz_ble;

/* setup_buf holds the setup as its parts arrive (LZ_BLE_SETUP_PART *
 * LZ_BLE_MAX_PARTS at most; smaller refuses larger setups); it may be NULL
 * for an installed satellite. Draws the session keys. */
int lz_ble_init(lz_ble *b, const lz_platform *pf, const uint8_t reader[16], int installed,
                uint8_t *setup_buf, size_t setup_cap);
/* A whole message from the phone; event says what it was. */
int lz_ble_receive(lz_ble *b, const uint8_t *msg, size_t len, int *event);
/* The person pressed the button while the code was shown. */
int lz_ble_press(lz_ble *b);
int lz_ble_status(lz_ble *b, uint8_t step, int8_t detail);
int lz_ble_abort(lz_ble *b, uint8_t reason);
/* Wipes keys and buffers. */
void lz_ble_wipe(lz_ble *b);

#ifdef __cplusplus
}
#endif

#endif
