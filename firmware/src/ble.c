/* SPDX-License-Identifier: LGPL-3.0-or-later WITH LicenseRef-Lebenszeichen-static-linking-exception */
/*
 * The satellite's side of the setup over BLE, as SatSession in
 * crates/core/src/ble.rs (the reference; the test vectors compare both).
 */
#include <stdio.h>
#include <string.h>

#include "internal.h"
#include "lz/ble.h"

enum { T_COMMIT = 0x01, T_OFFER = 0x02, T_REVEAL = 0x03, T_SEALED = 0x10 };
enum {
    I_CONFIRMED = 0x20,
    I_PRESSED = 0x21,
    I_SETUP = 0x22,
    I_WIFI = 0x23,
    I_STATUS = 0x30,
    I_ABORT = 0x31
};
enum { FROM_PHONE = 0x50, FROM_SATELLITE = 0x53 };
enum { S_WAITING = 0, S_OFFERED, S_LINKED, S_FAILED };

#define MAX_INNER 256

int lz_ble_reasm_push(lz_ble_reasm *r, const uint8_t *frag, size_t len, const uint8_t **msg,
                      size_t *msg_len)
{
    if (len < 1 || frag[0] > 1) {
        r->len = 0;
        return LZ_E_VALUE;
    }
    if (r->len + (len - 1) > LZ_BLE_MAX_MESSAGE) {
        r->len = 0;
        return LZ_E_TOO_LONG;
    }
    memcpy(r->buf + r->len, frag + 1, len - 1);
    r->len += len - 1;
    if (frag[0] == 0) return 0;
    if (r->len == 0) return LZ_E_VALUE;
    *msg = r->buf;
    *msg_len = r->len;
    r->len = 0;
    return 1;
}

static void sha_parts(uint8_t out[32], const char *label, const uint8_t *const *parts, int n)
{
    lz_sha256_state s;
    int i;
    lz_sha256_init(&s);
    lz_sha256_update(&s, (const uint8_t *)label, strlen(label));
    for (i = 0; i < n; i++) lz_sha256_update(&s, parts[i], 32);
    lz_sha256_final(&s, out);
}

int lz_ble_init(lz_ble *b, const lz_platform *pf, const uint8_t reader[16], int installed,
                uint8_t *setup_buf, size_t setup_cap)
{
    memset(b, 0, sizeof *b);
    if (!pf || !pf->random) return LZ_E_ARG;
    b->pf = *pf;
    memcpy(b->reader, reader, 16);
    b->installed = installed ? 1 : 0;
    b->setup = setup_buf;
    b->setup_cap = setup_buf ? setup_cap : 0;
    if (lz_crypto_init() != 0) return LZ_E_CRYPTO;
    /* The same order of draws as the reference: secret key, then s. */
    if (pf->random(pf->user, b->sk, 32) != 0 || pf->random(pf->user, b->s, 32) != 0 ||
        lz_scalarmult_base(b->pk, b->sk) != 0) {
        lz_ble_wipe(b);
        return LZ_E_CRYPTO;
    }
    b->state = S_WAITING;
    return LZ_OK;
}

static int fail(lz_ble *b, int err)
{
    b->state = S_FAILED;
    b->out_len = 0;
    return err;
}

static void nonce(uint8_t n[24], uint8_t direction, uint64_t count)
{
    int i;
    memset(n, 0, 24);
    n[0] = direction;
    for (i = 0; i < 8; i++) n[1 + i] = (uint8_t)(count >> (56 - 8 * i));
}

static int seal(lz_ble *b, const uint8_t *inner, size_t len)
{
    uint8_t n[24];
    if (b->state != S_LINKED || len == 0 || len > MAX_INNER) return LZ_E_STATE;
    nonce(n, FROM_SATELLITE, b->sent);
    b->out[0] = T_SEALED;
    if (lz_secretbox_easy(b->out + 1, inner, len, n, b->key) != 0) return LZ_E_CRYPTO;
    b->out_len = 1 + LZ_TAG_LEN + len;
    b->sent++;
    return LZ_OK;
}

static int on_inner(lz_ble *b, const uint8_t *in, size_t len, int *event)
{
    int ready = b->confirmed && b->pressed && !b->got_payload;
    switch (in[0]) {
    case I_CONFIRMED:
        if (len != 1 || b->confirmed) return LZ_E_VALUE;
        b->confirmed = 1;
        *event = LZ_BLE_EV_CONFIRMED;
        return LZ_OK;
    case I_SETUP: {
        uint16_t index, count;
        size_t part;
        if (!ready || b->installed || len < 6) return LZ_E_VALUE;
        index = (uint16_t)(in[1] << 8 | in[2]);
        count = (uint16_t)(in[3] << 8 | in[4]);
        part = len - 5;
        if (index != b->next_part || count == 0 || count > LZ_BLE_MAX_PARTS ||
            (index > 0 && count != b->part_count) || part > LZ_BLE_SETUP_PART) {
            return LZ_E_VALUE;
        }
        if (b->setup_len + part > b->setup_cap) return LZ_E_TOO_LONG;
        b->part_count = count;
        memcpy(b->setup + b->setup_len, in + 5, part);
        b->setup_len += part;
        b->next_part++;
        if (b->next_part < count) {
            *event = LZ_BLE_EV_PART;
        } else {
            b->got_payload = 1;
            *event = LZ_BLE_EV_SETUP;
        }
        return LZ_OK;
    }
    case I_WIFI: {
        size_t n, m;
        if (!ready || !b->installed || len < 3) return LZ_E_VALUE;
        n = in[1];
        if (n > 32 || len < 2 + n + 1) return LZ_E_VALUE;
        m = in[2 + n];
        if (m > 64 || len != 3 + n + m) return LZ_E_VALUE;
        if (!lz_utf8_valid(in + 2, n) || !lz_utf8_valid(in + 3 + n, m)) return LZ_E_UTF8;
        memcpy(b->wifi_name, in + 2, n);
        b->wifi_name_len = (uint8_t)n;
        memcpy(b->wifi_password, in + 3 + n, m);
        b->wifi_password_len = (uint8_t)m;
        b->got_payload = 1;
        *event = LZ_BLE_EV_WIFI;
        return LZ_OK;
    }
    case I_ABORT:
        if (len != 2) return LZ_E_VALUE;
        b->abort_reason = in[1];
        *event = LZ_BLE_EV_ABORT;
        return LZ_OK;
    default:
        return LZ_E_VALUE;
    }
}

int lz_ble_receive(lz_ble *b, const uint8_t *msg, size_t len, int *event)
{
    *event = LZ_BLE_EV_NONE;
    b->out_len = 0;
    if (len == 0 || len > LZ_BLE_MAX_MESSAGE) return fail(b, LZ_E_VALUE);
    switch (b->state) {
    case S_WAITING:
        if (len != 33 || msg[0] != T_COMMIT) return fail(b, LZ_E_VALUE);
        memcpy(b->commit, msg + 1, 32);
        b->out[0] = T_OFFER;
        memcpy(b->out + 1, b->pk, 32);
        memcpy(b->out + 33, b->s, 32);
        memcpy(b->out + 65, b->reader, 16);
        b->out[81] = b->installed;
        b->out_len = 82;
        b->state = S_OFFERED;
        *event = LZ_BLE_EV_OFFER;
        return LZ_OK;
    case S_OFFERED: {
        uint8_t check[32], shared[32], h[32];
        const uint8_t *phone_key = msg + 1, *p = msg + 33;
        const uint8_t *parts[5];
        uint32_t number;
        if (len != 65 || msg[0] != T_REVEAL) return fail(b, LZ_E_VALUE);
        parts[0] = phone_key;
        parts[1] = p;
        sha_parts(check, "lebenszeichen-ble-v1-commit", parts, 2);
        if (!lz_ct_equal(check, b->commit, 32)) return fail(b, LZ_E_DECRYPT);
        if (lz_scalarmult(shared, b->sk, phone_key) != 0) return fail(b, LZ_E_DECRYPT);
        parts[0] = phone_key;
        parts[1] = b->pk;
        parts[2] = p;
        parts[3] = b->s;
        sha_parts(h, "lebenszeichen-ble-v1-code", parts, 4);
        number = (uint32_t)h[0] << 24 | (uint32_t)h[1] << 16 | (uint32_t)h[2] << 8 | h[3];
        snprintf(b->code, sizeof b->code, "%06lu", (unsigned long)(number % 1000000u));
        parts[0] = shared;
        parts[1] = phone_key;
        parts[2] = b->pk;
        parts[3] = p;
        parts[4] = b->s;
        sha_parts(b->key, "lebenszeichen-ble-v1-key", parts, 5);
        lz_wipe(shared, sizeof shared);
        lz_wipe(b->sk, sizeof b->sk);
        b->state = S_LINKED;
        *event = LZ_BLE_EV_CODE;
        return LZ_OK;
    }
    case S_LINKED: {
        uint8_t n[24], inner[MAX_INNER];
        size_t ilen;
        int r;
        if (len < 1 + LZ_TAG_LEN + 1 || msg[0] != T_SEALED) return fail(b, LZ_E_VALUE);
        ilen = len - 1 - LZ_TAG_LEN;
        if (ilen > MAX_INNER) return fail(b, LZ_E_TOO_LONG);
        nonce(n, FROM_PHONE, b->received);
        if (lz_secretbox_open_easy(inner, msg + 1, len - 1, n, b->key) != 0) {
            return fail(b, LZ_E_DECRYPT);
        }
        b->received++;
        r = on_inner(b, inner, ilen, event);
        lz_wipe(inner, sizeof inner);
        if (r != LZ_OK) return fail(b, r);
        return LZ_OK;
    }
    default:
        return LZ_E_STATE;
    }
}

int lz_ble_press(lz_ble *b)
{
    static const uint8_t pressed[1] = {I_PRESSED};
    int r;
    b->out_len = 0;
    if (b->pressed) return LZ_E_STATE;
    r = seal(b, pressed, 1);
    if (r == LZ_OK) b->pressed = 1;
    return r;
}

int lz_ble_status(lz_ble *b, uint8_t step, int8_t detail)
{
    uint8_t m[3];
    m[0] = I_STATUS;
    m[1] = step;
    m[2] = (uint8_t)detail;
    b->out_len = 0;
    return seal(b, m, 3);
}

int lz_ble_abort(lz_ble *b, uint8_t reason)
{
    uint8_t m[2];
    m[0] = I_ABORT;
    m[1] = reason;
    b->out_len = 0;
    return seal(b, m, 2);
}

void lz_ble_wipe(lz_ble *b)
{
    if (b->setup && b->setup_cap) lz_wipe(b->setup, b->setup_cap);
    lz_wipe(b, sizeof *b);
}
