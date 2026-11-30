/* SPDX-License-Identifier: LGPL-3.0-or-later WITH LicenseRef-Lebenszeichen-static-linking-exception */
/*
 * Reproduces the Rust test vectors (crates/client/src/tests/reference.rs,
 * vectors()) byte for byte: the vector randomness is replayed, so every
 * envelope is sealed again here and must come out identical; every
 * plaintext is decoded and encoded again; the record and the setup are
 * parsed and re-encoded; the rule cases are run on the installed setup.
 */
#include <stdlib.h>

#include "lz/ble.h"
#include "test.h"

static size_t hex_field(const t_json *o, const char *key, uint8_t *out, size_t cap)
{
    size_t len;
    const char *s = t_json_str(t_json_get(o, key), &len);
    int n = t_unhex(out, cap, s, len);
    CHECK(n >= 0);
    return n < 0 ? 0 : (size_t)n;
}

static void check_plaintext_round_trip(const uint8_t plain[LZ_PLAINTEXT_LEN], int form_a)
{
    lz_message m;
    uint8_t again[LZ_PLAINTEXT_LEN];
    CHECK(lz_message_decode(&m, plain, LZ_PLAINTEXT_LEN) == LZ_OK);
    CHECK(lz_message_encode(&m, again) == LZ_OK);
    /* Form A carries the direction marker in the last byte. */
    CHECK_MEM(again, plain, form_a ? LZ_PLAINTEXT_LEN - 1 : LZ_PLAINTEXT_LEN);
}

static int g_channel, g_contact;

static void channel_vectors(const t_json *root, t_rng *rng, const uint8_t key[32])
{
    const t_json *list = t_json_get(root, "channel");
    size_t i;
    CHECK(t_json_len(list) >= 15);
    for (i = 0; i < t_json_len(list); i++) {
        const t_json *v = t_json_at(list, i);
        uint8_t plain[LZ_PLAINTEXT_LEN], env[LZ_ENVELOPE_LEN], mine[LZ_ENVELOPE_LEN];
        uint8_t id[16], nonce[24], opened[LZ_PLAINTEXT_LEN];
        size_t dlen;
        const char *dir = t_json_str(t_json_get(v, "direction"), &dlen);
        lz_message m;
        int type = (int)t_json_num(t_json_get(v, "type"));
        CHECK(hex_field(v, "plaintext", plain, sizeof plain) == LZ_PLAINTEXT_LEN);
        CHECK(hex_field(v, "envelope", env, sizeof env) == LZ_ENVELOPE_LEN);
        /* The identifier and then the nonce come from the vector RNG. */
        t_rng_fill(rng, id, 16);
        t_rng_fill(rng, nonce, 24);
        CHECK_MEM(plain + 1, id, 16);
        CHECK(lz_seal_plain(mine, plain, key, nonce) == LZ_OK);
        CHECK_MEM(mine, env, LZ_ENVELOPE_LEN);
        CHECK(lz_open_plain(opened, env, LZ_ENVELOPE_LEN, key) == LZ_OK);
        CHECK_MEM(opened, plain, LZ_PLAINTEXT_LEN);
        CHECK(lz_open_c(&m, env, LZ_ENVELOPE_LEN, key) == LZ_OK);
        CHECK_EQ(m.type, type);
        CHECK(lz_type_known(m.type));
        if (dlen == 2 && memcmp(dir, "up", 2) == 0) {
            CHECK(lz_type_is_up(m.type));
        } else {
            CHECK(lz_type_is_down(m.type));
        }
        CHECK_EQ(m.sent_at, 1794600000);
        check_plaintext_round_trip(plain, 0);
        /* Sealing the decoded message again gives the same envelope. */
        CHECK(lz_seal_c(mine, &m, key, nonce) == LZ_OK);
        CHECK_MEM(mine, env, LZ_ENVELOPE_LEN);
        g_channel++;
    }
}

static void contact_vectors(const t_json *root, t_rng *rng)
{
    const t_json *list = t_json_get(root, "contact");
    uint8_t sat_sk[32], peer_sk[32], sat_pk[32], peer_pk[32], k_sat[32], k_peer[32];
    size_t i;
    memset(sat_sk, 0x31, 32);
    CHECK(hex_field(root, "contact_secret_key", peer_sk, 32) == 32);
    CHECK(lz_scalarmult_base(sat_pk, sat_sk) == 0);
    CHECK(lz_scalarmult_base(peer_pk, peer_sk) == 0);
    CHECK(lz_box_beforenm(k_sat, peer_pk, sat_sk) == 0);
    CHECK(lz_box_beforenm(k_peer, sat_pk, peer_sk) == 0);
    CHECK_MEM(k_sat, k_peer, 32);
    CHECK(t_json_len(list) >= 8);
    for (i = 0; i < t_json_len(list); i++) {
        const t_json *v = t_json_at(list, i);
        uint8_t plain[LZ_PLAINTEXT_LEN], env[LZ_ENVELOPE_LEN], mine[LZ_ENVELOPE_LEN];
        uint8_t id[16], nonce[24];
        size_t flen;
        const char *from = t_json_str(t_json_get(v, "from"), &flen);
        int from_contact = flen == 7 && memcmp(from, "contact", 7) == 0;
        lz_message m;
        CHECK(hex_field(v, "plaintext", plain, sizeof plain) == LZ_PLAINTEXT_LEN);
        CHECK(hex_field(v, "envelope", env, sizeof env) == LZ_ENVELOPE_LEN);
        t_rng_fill(rng, id, 16);
        t_rng_fill(rng, nonce, 24);
        CHECK_MEM(plain + 1, id, 16);
        CHECK(lz_message_decode(&m, plain, LZ_PLAINTEXT_LEN) == LZ_OK);
        CHECK_EQ(m.type, t_json_num(t_json_get(v, "type")));
        check_plaintext_round_trip(plain, 1);
        if (from_contact) {
            lz_message got;
            /* The satellite opens what the contact sealed... */
            CHECK(lz_open_a(&got, env, LZ_ENVELOPE_LEN, k_sat, sat_pk, peer_pk) == LZ_OK);
            CHECK_EQ(got.type, m.type);
            /* ...and the contact's own copy, reflected to it, does not. */
            CHECK(lz_open_a(&got, env, LZ_ENVELOPE_LEN, k_peer, peer_pk, sat_pk) == LZ_E_DECRYPT);
            CHECK(lz_seal_a(mine, &m, k_peer, peer_pk, sat_pk, nonce) == LZ_OK);
        } else {
            lz_message got;
            /* What the satellite seals, byte for byte as Rust does. */
            CHECK(lz_seal_a(mine, &m, k_sat, sat_pk, peer_pk, nonce) == LZ_OK);
            CHECK(lz_open_a(&got, env, LZ_ENVELOPE_LEN, k_peer, peer_pk, sat_pk) == LZ_OK);
            CHECK(lz_open_a(&got, env, LZ_ENVELOPE_LEN, k_sat, sat_pk, peer_pk) == LZ_E_DECRYPT);
        }
        CHECK_MEM(mine, env, LZ_ENVELOPE_LEN);
        g_contact++;
    }
}

static void record_and_setup(const t_json *root, t_world *w)
{
    uint8_t rec_bytes[LZ_RECORD_MAX_LEN + 8], again[LZ_RECORD_MAX_LEN], setup[4096];
    uint8_t mailbox[32];
    size_t rlen = hex_field(root, "satellite_contact_record", rec_bytes, sizeof rec_bytes);
    size_t slen = hex_field(root, "setup", setup, sizeof setup), off;
    lz_contact_record r;
    lz_setup_header h;
    uint8_t key[32];
    static lz_ctx ctx;
    lz_platform pf;
    const t_json *asking = t_json_get(root, "asking"), *rep = t_json_get(root, "reported");
    size_t i;

    CHECK(lz_contact_record_decode(&r, rec_bytes, rlen) == LZ_OK);
    CHECK_EQ(lz_contact_record_encode(&r, again), rlen);
    CHECK_MEM(again, rec_bytes, rlen);
    CHECK_EQ(r.name.len, 3);
    CHECK_MEM(r.name.b, "Mum", 3);
    CHECK_EQ(r.flags.reported, 1);
    CHECK_EQ(r.flags.ask_button, 1);
    CHECK_EQ(r.recent_len, 2);
    CHECK_EQ(r.open_at, 1794600000 - 50);
    CHECK_EQ(r.last_answer, 1794600000 - 7 * 3600);
    /* Every cut of the record fails, trailing bytes are ignored. */
    for (i = 0; i < rlen; i++) CHECK(lz_contact_record_decode(&r, rec_bytes, i) != LZ_OK);
    memset(rec_bytes + rlen, 0xAB, 8);
    CHECK(lz_contact_record_decode(&r, rec_bytes, rlen + 8) == LZ_OK);

    CHECK(lz_setup_header_decode(&h, setup, slen) == LZ_OK);
    CHECK(hex_field(root, "channel_key", key, 32) == 32);
    CHECK_MEM(h.key, key, 32);
    CHECK_EQ(h.contacts, 1);
    CHECK_EQ(h.settings.waiting_minutes, 15);
    CHECK_EQ(h.settings.preset_minutes, 0);
    {
        uint8_t head[LZ_SETUP_HEADER_MAX_LEN];
        size_t hl = t_setup_header(head, sizeof head, &h);
        CHECK_EQ(hl, h.entries_offset);
        CHECK_MEM(head, setup, hl);
    }
    off = h.entries_offset;
    CHECK(lz_setup_entry_next(setup, slen, &off, mailbox, &r) == LZ_OK);
    CHECK_EQ(off, slen);
    {
        uint8_t entry[32 + 2 + LZ_RECORD_MAX_LEN];
        size_t el = t_setup_entry(entry, sizeof entry, mailbox, &r);
        CHECK_MEM(entry, setup + h.entries_offset, el);
    }

    /* Installed, the rule cases of the vector hold. */
    t_platform(&pf, w);
    CHECK(lz_init(&ctx, &pf) == LZ_OK);
    CHECK(lz_install(&ctx, setup, slen) == LZ_OK);
    CHECK_EQ(ctx.ncontacts, 1);
    CHECK(t_json_len(asking) == 4);
    for (i = 0; i < t_json_len(asking); i++) {
        const t_json *c = t_json_at(asking, i);
        uint64_t now = (uint64_t)t_json_num(t_json_get(c, "now"));
        uint64_t want = (uint64_t)t_json_num(t_json_get(c, "next_request_at"));
        CHECK_EQ(lz_next_request_at(&ctx, 0, now), want);
    }
    CHECK_EQ(ctx.settings.waiting_minutes, t_json_num(t_json_get(rep, "waiting_minutes")));
    CHECK_EQ((uint64_t)t_json_num(t_json_get(rep, "request_at")) +
                 (uint64_t)ctx.settings.waiting_minutes * 60u,
             (uint64_t)t_json_num(t_json_get(rep, "due_at")));
}

/* ---- setup over BLE ---- */

static int ble_random(void *user, uint8_t *buf, size_t len)
{
    t_rng_fill((t_rng *)user, buf, len);
    return 0;
}

static size_t hex_of(const t_json *v, uint8_t *out, size_t cap)
{
    size_t slen;
    const char *s = t_json_str(v, &slen);
    int n = s ? t_unhex(out, cap, s, slen) : -1;
    CHECK(n >= 0);
    return n < 0 ? 0 : (size_t)n;
}

/* Feeds a message to the satellite through the reassembler, in fragments
 * of 20 bytes as a small MTU would give them. */
static int ble_feed(lz_ble *b, const uint8_t *m, size_t len, int *event)
{
    lz_ble_reasm rx;
    uint8_t frag[21];
    size_t off = 0;
    const uint8_t *msg = NULL;
    size_t mlen = 0;
    int r = 0;
    memset(&rx, 0, sizeof rx);
    while (off < len) {
        size_t n = len - off > 20 ? 20 : len - off;
        frag[0] = off + n == len ? 1 : 0;
        memcpy(frag + 1, m + off, n);
        r = lz_ble_reasm_push(&rx, frag, n + 1, &msg, &mlen);
        off += n;
    }
    CHECK_EQ(r, 1);
    if (r != 1) return -1;
    return lz_ble_receive(b, msg, mlen, event);
}

static int g_ble;

static void ble_vectors(const t_json *root)
{
    const t_json *sessions = t_json_get(root, "ble");
    static uint8_t setup_buf[LZ_BLE_SETUP_PART * LZ_BLE_MAX_PARTS], expected_setup[16384];
    size_t setup_len = hex_field(root, "setup", expected_setup, sizeof expected_setup);
    size_t i;
    CHECK(sessions != NULL && t_json_len(sessions) == 2);
    for (i = 0; sessions && i < t_json_len(sessions); i++) {
        const t_json *v = t_json_at(sessions, i);
        uint8_t seed[128], reader[16], m[LZ_BLE_MAX_MESSAGE], want[LZ_BLE_MAX_MESSAGE];
        size_t slen, n, k, wlen;
        const char *name = t_json_str(t_json_get(v, "name"), &slen);
        int installed = name && slen == 4 && memcmp(name, "wifi", 4) == 0;
        const char *code;
        t_rng rng;
        lz_platform pf;
        lz_ble b;
        int ev = -1;
        const t_json *payload;

        n = hex_of(t_json_get(v, "satellite_seed"), seed, sizeof seed);
        t_rng_init(&rng, seed, n);
        memset(&pf, 0, sizeof pf);
        pf.user = &rng;
        pf.random = ble_random;
        CHECK(hex_of(t_json_get(v, "reader"), reader, 16) == 16);
        CHECK(lz_ble_init(&b, &pf, reader, installed, installed ? NULL : setup_buf,
                          sizeof setup_buf) == LZ_OK);

        n = hex_of(t_json_get(v, "commit"), m, sizeof m);
        CHECK(ble_feed(&b, m, n, &ev) == LZ_OK);
        CHECK_EQ(ev, LZ_BLE_EV_OFFER);
        wlen = hex_of(t_json_get(v, "offer"), want, sizeof want);
        CHECK_EQ(b.out_len, wlen);
        CHECK_MEM(b.out, want, wlen);

        n = hex_of(t_json_get(v, "reveal"), m, sizeof m);
        CHECK(ble_feed(&b, m, n, &ev) == LZ_OK);
        CHECK_EQ(ev, LZ_BLE_EV_CODE);
        code = t_json_str(t_json_get(v, "code"), &slen);
        CHECK(code && slen == 6 && memcmp(b.code, code, 6) == 0);

        n = hex_of(t_json_get(v, "confirmed"), m, sizeof m);
        CHECK(ble_feed(&b, m, n, &ev) == LZ_OK);
        CHECK_EQ(ev, LZ_BLE_EV_CONFIRMED);

        CHECK(lz_ble_press(&b) == LZ_OK);
        wlen = hex_of(t_json_get(v, "pressed"), want, sizeof want);
        CHECK_EQ(b.out_len, wlen);
        CHECK_MEM(b.out, want, wlen);

        payload = t_json_get(v, "payload");
        for (k = 0; payload && k < t_json_len(payload); k++) {
            n = hex_of(t_json_at(payload, k), m, sizeof m);
            CHECK(ble_feed(&b, m, n, &ev) == LZ_OK);
        }
        if (installed) {
            CHECK_EQ(ev, LZ_BLE_EV_WIFI);
            CHECK(b.wifi_name_len == 4 && memcmp(b.wifi_name, "Home", 4) == 0);
            CHECK(b.wifi_password_len == 13 && memcmp(b.wifi_password, "correct horse", 13) == 0);
        } else {
            CHECK_EQ(ev, LZ_BLE_EV_SETUP);
            CHECK_EQ(b.setup_len, setup_len);
            CHECK_MEM(b.setup, expected_setup, setup_len);
        }

        CHECK(lz_ble_status(&b, LZ_BLE_STEP_STORED, 0) == LZ_OK);
        wlen = hex_of(t_json_get(v, "status_stored"), want, sizeof want);
        CHECK_EQ(b.out_len, wlen);
        CHECK_MEM(b.out, want, wlen);
        CHECK(lz_ble_status(&b, LZ_BLE_STEP_WIFI_FAILED, 1) == LZ_OK);
        wlen = hex_of(t_json_get(v, "status_wifi_failed"), want, sizeof want);
        CHECK_EQ(b.out_len, wlen);
        CHECK_MEM(b.out, want, wlen);
        lz_ble_wipe(&b);
        g_ble++;

        /* A reveal that does not match the commitment ends it. */
        t_rng_init(&rng, seed, n = hex_of(t_json_get(v, "satellite_seed"), seed, sizeof seed));
        CHECK(lz_ble_init(&b, &pf, reader, installed, setup_buf, sizeof setup_buf) == LZ_OK);
        n = hex_of(t_json_get(v, "commit"), m, sizeof m);
        CHECK(ble_feed(&b, m, n, &ev) == LZ_OK);
        n = hex_of(t_json_get(v, "reveal"), m, sizeof m);
        m[40] ^= 1;
        CHECK(ble_feed(&b, m, n, &ev) != LZ_OK);
        /* And nothing works after a failure. */
        CHECK(lz_ble_press(&b) != LZ_OK);
        lz_ble_wipe(&b);
    }
}

void suite_vectors(const char *path)
{
    size_t len, slen;
    char *text = t_read_file(path, &len);
    t_json *root;
    t_rng rng;
    uint8_t seed[64], key[32], mine[32];
    t_world w;
    int n;
    CHECK(text != NULL);
    if (!text) return;
    root = t_json_parse(text, len);
    CHECK(root != NULL);
    if (!root) {
        free(text);
        return;
    }
    {
        const char *s = t_json_str(t_json_get(root, "seed"), &slen);
        n = t_unhex(seed, sizeof seed, s, slen);
        CHECK(n > 0);
    }
    t_rng_init(&rng, seed, (size_t)n);
    /* The channel key is the first 32 bytes. */
    t_rng_fill(&rng, mine, 32);
    CHECK(hex_field(root, "channel_key", key, 32) == 32);
    CHECK_MEM(mine, key, 32);
    channel_vectors(root, &rng, key);
    contact_vectors(root, &rng);
    memset(&w, 0, sizeof w);
    w.now = 1794600000;
    t_rng_init(&w.rng, (const uint8_t *)"w", 1);
    record_and_setup(root, &w);
    ble_vectors(root);
    printf("vectors: %d channel, %d contact envelopes, %d BLE sessions reproduced\n", g_channel,
           g_contact, g_ble);
    t_json_free(root);
    free(text);
}
