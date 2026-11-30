/* SPDX-License-Identifier: LGPL-3.0-or-later WITH LicenseRef-Lebenszeichen-static-linking-exception */
/*
 * Setup over BLE (wire-format.md, "Setup over BLE") with NimBLE: the GATT
 * service with RX (write) and TX (notify), advertising as
 * "Lebenszeichen XXXX", and a task that runs lz_ble (the protocol) on the
 * messages. After the setup or new WiFi it starts the satellite and reports
 * WiFi and relay to the phone, then restarts the chip without Bluetooth.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bootloader_random.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi_types.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "lz/ble.h"
#include "lz_esp.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "lz-ble";

/* 4f95136e-a776-489b-8e01-42757edbd79c and its two neighbours. */
static const ble_uuid128_t SVC = BLE_UUID128_INIT(0x9c, 0xd7, 0xdb, 0x7e, 0x75, 0x42, 0x01, 0x8e,
                                                  0x9b, 0x48, 0x76, 0xa7, 0x6e, 0x13, 0x95, 0x4f);
static const ble_uuid128_t RX = BLE_UUID128_INIT(0x9d, 0xd7, 0xdb, 0x7e, 0x75, 0x42, 0x01, 0x8e,
                                                 0x9b, 0x48, 0x76, 0xa7, 0x6e, 0x13, 0x95, 0x4f);
static const ble_uuid128_t TX = BLE_UUID128_INIT(0x9e, 0xd7, 0xdb, 0x7e, 0x75, 0x42, 0x01, 0x8e,
                                                 0x9b, 0x48, 0x76, 0xa7, 0x6e, 0x13, 0x95, 0x4f);

enum { Q_RX = 1, Q_CONNECTED, Q_DISCONNECTED, Q_PRESS, Q_STATUS };

typedef struct {
    uint8_t type;
    uint16_t len;
    uint8_t *data;
    lz_esp_status st;
} qmsg;

static QueueHandle_t s_q;
static volatile uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_tx_handle;
static uint8_t s_own_addr_type;
static char s_name[24];
static uint8_t s_reader[16];
static int s_installed;
static lz_esp_hooks s_hooks;
static lz_esp_ble_ui s_ui;

static lz_ble s_ble;
static lz_ble_reasm s_rx;
static uint8_t *s_setup;

/* ---- GATT ---- */

static int rx_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)attr;
    (void)arg;
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR || conn != s_conn) return BLE_ATT_ERR_UNLIKELY;
    uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    if (len == 0 || len > 600) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    qmsg m = {.type = Q_RX, .len = len, .data = malloc(len)};
    if (!m.data) return BLE_ATT_ERR_INSUFFICIENT_RES;
    if (ble_hs_mbuf_to_flat(ctxt->om, m.data, len, NULL) != 0 ||
        xQueueSend(s_q, &m, pdMS_TO_TICKS(100)) != pdTRUE) {
        free(m.data);
        return BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    return 0;
}

static int tx_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn;
    (void)attr;
    (void)ctxt;
    (void)arg;
    return BLE_ATT_ERR_READ_NOT_PERMITTED;
}

static const struct ble_gatt_svc_def s_services[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &SVC.u,
        .characteristics =
            (struct ble_gatt_chr_def[]){
                {.uuid = &RX.u, .access_cb = rx_access, .flags = BLE_GATT_CHR_F_WRITE},
                {.uuid = &TX.u,
                 .access_cb = tx_access,
                 .flags = BLE_GATT_CHR_F_NOTIFY,
                 .val_handle = &s_tx_handle},
                {0},
            },
    },
    {0},
};

/* ---- GAP ---- */

static void advertise(void);

static int gap_event(struct ble_gap_event *e, void *arg)
{
    (void)arg;
    qmsg m = {0};
    switch (e->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (e->connect.status == 0 && s_conn == BLE_HS_CONN_HANDLE_NONE) {
            s_conn = e->connect.conn_handle;
            m.type = Q_CONNECTED;
            xQueueSend(s_q, &m, 0);
        } else {
            advertise();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        if (e->disconnect.conn.conn_handle == s_conn) {
            s_conn = BLE_HS_CONN_HANDLE_NONE;
            m.type = Q_DISCONNECTED;
            xQueueSend(s_q, &m, 0);
        }
        advertise();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        if (s_conn == BLE_HS_CONN_HANDLE_NONE) advertise();
        break;
    default:
        break;
    }
    return 0;
}

static void advertise(void)
{
    struct ble_hs_adv_fields adv = {0}, rsp = {0};
    struct ble_gap_adv_params params = {0};
    adv.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    adv.uuids128 = &SVC;
    adv.num_uuids128 = 1;
    adv.uuids128_is_complete = 1;
    rsp.name = (const uint8_t *)s_name;
    rsp.name_len = (uint8_t)strlen(s_name);
    rsp.name_is_complete = 1;
    if (ble_gap_adv_set_fields(&adv) != 0 || ble_gap_adv_rsp_set_fields(&rsp) != 0) {
        ESP_LOGE(TAG, "advertising data");
        return;
    }
    params.conn_mode = BLE_GAP_CONN_MODE_UND;
    params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    int rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) ESP_LOGE(TAG, "advertising: %d", rc);
}

static void on_sync(void)
{
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &s_own_addr_type);
    advertise();
}

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

/* ---- sending ---- */

static void send_out(void)
{
    if (s_ble.out_len == 0 || s_conn == BLE_HS_CONN_HANDLE_NONE) return;
    uint16_t mtu = ble_att_mtu(s_conn);
    size_t payload = mtu > 4 ? mtu - 4 : 19;
    size_t off = 0;
    uint8_t frag[520];
    if (payload > sizeof frag - 1) payload = sizeof frag - 1;
    while (off < s_ble.out_len) {
        size_t n = s_ble.out_len - off > payload ? payload : s_ble.out_len - off;
        frag[0] = off + n == s_ble.out_len ? 1 : 0;
        memcpy(frag + 1, s_ble.out + off, n);
        for (int tries = 0; tries < 20; tries++) {
            struct os_mbuf *om = ble_hs_mbuf_from_flat(frag, (uint16_t)(n + 1));
            if (om && ble_gatts_notify_custom(s_conn, s_tx_handle, om) == 0) break;
            vTaskDelay(pdMS_TO_TICKS(20));
            if (tries == 19) ESP_LOGW(TAG, "could not send to the phone");
        }
        off += n;
    }
    s_ble.out_len = 0;
}

/* ---- the session ---- */

static int ble_random(void *user, uint8_t *buf, size_t len)
{
    (void)user;
    esp_fill_random(buf, len); /* the radio runs: a true random source */
    return 0;
}

enum { P_IDLE, P_LINKED, P_RUNNING, P_DONE };
static int s_phase;
static int64_t s_progress_at;
static uint8_t s_wifi_sent, s_relay_sent;
static int64_t s_started_at;

static void touch(void)
{
    s_progress_at = esp_timer_get_time();
}

static void progress(int what, int detail)
{
    if (s_ui.progress) s_ui.progress(s_ui.user, what, detail);
}

static void end_session(void)
{
    if (s_conn != BLE_HS_CONN_HANDLE_NONE) ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    lz_ble_wipe(&s_ble);
    memset(&s_rx, 0, sizeof s_rx);
    if (s_phase != P_RUNNING && s_phase != P_DONE) s_phase = P_IDLE;
}

/* The phone leaves once it has the last status; until then it may still be
 * on its way (WiFi takes radio time from Bluetooth). */
static void wait_for_phone_to_leave(int max_ms)
{
    for (int t = 0; t < max_ms && s_conn != BLE_HS_CONN_HANDLE_NONE; t += 100) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static void fail_and_restart(uint8_t step, int8_t detail)
{
    ESP_LOGW(TAG, "setup failed at step 0x%02x (%d)", step, detail);
    if (lz_ble_status(&s_ble, step, detail) == LZ_OK) send_out();
    progress(LZ_ESP_BLE_FAILED, step);
    s_phase = P_DONE;
    vTaskDelay(pdMS_TO_TICKS(3000));
    wait_for_phone_to_leave(10000);
    /* A new satellite that did not come up starts over; the phone removes
     * its registration. An installed one keeps its state (the WiFi stays
     * as given; setup mode again to correct it). */
    if (!s_installed) lz_esp_erase();
    esp_restart();
}

static void observe(const lz_esp_status *st)
{
    qmsg m = {.type = Q_STATUS, .st = *st};
    xQueueSend(s_q, &m, 0);
}

static void start_satellite(void)
{
    if (lz_ble_status(&s_ble, LZ_BLE_STEP_STORED, 0) == LZ_OK) send_out();
    progress(LZ_ESP_BLE_STORED, 0);
    lz_esp_observe_status(observe);
    s_started_at = esp_timer_get_time();
    if (lz_esp_start(&s_hooks) != ESP_OK) fail_and_restart(LZ_BLE_STEP_SETUP_REFUSED, LZ_E_STATE);
    s_phase = P_RUNNING;
}

static void on_status(const lz_esp_status *st)
{
    if (s_phase != P_RUNNING) return;
    touch();
    if (st->wifi && !s_wifi_sent) {
        s_wifi_sent = 1;
        if (lz_ble_status(&s_ble, LZ_BLE_STEP_WIFI_CONNECTED, 0) == LZ_OK) send_out();
        progress(LZ_ESP_BLE_WIFI, 0);
    }
    if (st->connected > 0 && !s_relay_sent) {
        s_relay_sent = 1;
        if (lz_ble_status(&s_ble, LZ_BLE_STEP_RELAY_REACHED, 0) == LZ_OK) send_out();
        progress(LZ_ESP_BLE_DONE, 0);
        s_phase = P_DONE;
        vTaskDelay(pdMS_TO_TICKS(1500));
        wait_for_phone_to_leave(10000);
        ESP_LOGI(TAG, "set up; restarting without Bluetooth");
        esp_restart();
    }
    if (!st->wifi && st->wifi_reason) {
        int8_t why = 0;
        switch (st->wifi_reason) {
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
            why = 1;
            break;
        case WIFI_REASON_NO_AP_FOUND:
            why = 2;
            break;
        default:
            why = 0;
            break;
        }
        /* Give WiFi 30 seconds and a few tries before calling it failed. */
        if (esp_timer_get_time() - s_started_at > 30 * 1000000LL) {
            fail_and_restart(LZ_BLE_STEP_WIFI_FAILED, why);
        }
    }
}

static void on_message(const uint8_t *msg, size_t len)
{
    int ev, r = lz_ble_receive(&s_ble, msg, len, &ev);
    if (r != LZ_OK) {
        ESP_LOGW(TAG, "session ended: %d", r);
        end_session();
        return;
    }
    touch();
    send_out();
    switch (ev) {
    case LZ_BLE_EV_CODE:
        s_phase = P_LINKED;
        if (s_ui.code) s_ui.code(s_ui.user, s_ble.code);
        break;
    case LZ_BLE_EV_CONFIRMED:
        progress(LZ_ESP_BLE_CONFIRMED, s_ble.pressed);
        break;
    case LZ_BLE_EV_PART:
        progress(LZ_ESP_BLE_RECEIVING, (int)s_ble.next_part * 100 / (s_ble.part_count ? s_ble.part_count : 1));
        break;
    case LZ_BLE_EV_SETUP: {
        int rc = lz_esp_install(s_ble.setup, s_ble.setup_len);
        lz_wipe(s_ble.setup, s_ble.setup_len);
        if (rc != LZ_OK) {
            if (lz_ble_status(&s_ble, LZ_BLE_STEP_SETUP_REFUSED, (int8_t)rc) == LZ_OK) send_out();
            progress(LZ_ESP_BLE_FAILED, LZ_BLE_STEP_SETUP_REFUSED);
            end_session();
            break;
        }
        start_satellite();
        break;
    }
    case LZ_BLE_EV_WIFI:
        if (lz_esp_set_wifi(s_ble.wifi_name, s_ble.wifi_name_len, s_ble.wifi_password,
                            s_ble.wifi_password_len) != ESP_OK) {
            if (lz_ble_status(&s_ble, LZ_BLE_STEP_SETUP_REFUSED, LZ_E_ARG) == LZ_OK) send_out();
            progress(LZ_ESP_BLE_FAILED, LZ_BLE_STEP_SETUP_REFUSED);
            end_session();
            break;
        }
        lz_wipe(s_ble.wifi_password, sizeof s_ble.wifi_password);
        start_satellite();
        break;
    case LZ_BLE_EV_ABORT:
        end_session();
        break;
    default:
        break;
    }
}

static void session_task(void *arg)
{
    (void)arg;
    lz_platform pf = {NULL, NULL, ble_random};
    for (;;) {
        qmsg m;
        if (xQueueReceive(s_q, &m, pdMS_TO_TICKS(1000)) == pdTRUE) {
            switch (m.type) {
            case Q_CONNECTED:
                if (s_phase == P_RUNNING || s_phase == P_DONE) {
                    end_session();
                    break;
                }
                if (lz_ble_init(&s_ble, &pf, s_reader, s_installed, s_setup,
                                s_installed ? 0 : LZ_BLE_SETUP_PART * LZ_BLE_MAX_PARTS) != LZ_OK) {
                    end_session();
                    break;
                }
                memset(&s_rx, 0, sizeof s_rx);
                touch();
                if (s_ui.connected) s_ui.connected(s_ui.user);
                break;
            case Q_DISCONNECTED:
                if (s_phase == P_RUNNING) {
                    /* The phone left after the setup arrived: carry on. */
                    break;
                }
                lz_ble_wipe(&s_ble);
                s_phase = P_IDLE;
                if (s_ui.advertising) s_ui.advertising(s_ui.user, s_name);
                break;
            case Q_RX: {
                const uint8_t *msg;
                size_t mlen;
                int r = lz_ble_reasm_push(&s_rx, m.data, m.len, &msg, &mlen);
                if (r == 1) on_message(msg, mlen);
                else if (r < 0) end_session();
                lz_wipe(m.data, m.len);
                free(m.data);
                break;
            }
            case Q_PRESS:
                if (s_phase == P_LINKED && !s_ble.pressed && lz_ble_press(&s_ble) == LZ_OK) {
                    send_out();
                    touch();
                    progress(LZ_ESP_BLE_PRESSED, s_ble.confirmed);
                }
                break;
            case Q_STATUS:
                on_status(&m.st);
                break;
            default:
                break;
            }
        }
        /* No progress for two minutes: give up this phone. */
        if (s_conn != BLE_HS_CONN_HANDLE_NONE && s_phase != P_DONE &&
            esp_timer_get_time() - s_progress_at > LZ_BLE_TIMEOUT_SECS * 1000000LL) {
            if (s_phase == P_RUNNING) {
                fail_and_restart(s_wifi_sent ? LZ_BLE_STEP_RELAY_NOT_REACHED
                                             : LZ_BLE_STEP_WIFI_FAILED,
                                 0);
            }
            if (lz_ble_abort(&s_ble, LZ_BLE_ABORT_TIMEOUT) == LZ_OK) send_out();
            end_session();
        }
    }
}

void lz_esp_ble_press(void)
{
    qmsg m = {.type = Q_PRESS};
    if (s_q) xQueueSend(s_q, &m, 0);
}

esp_err_t lz_esp_ble_setup(int installed, const lz_esp_hooks *hooks, const lz_esp_ble_ui *ui)
{
    if (s_q) return ESP_ERR_INVALID_STATE;
    s_installed = installed;
    s_hooks = *hooks;
    s_ui = *ui;
    if (installed) {
        esp_err_t err = lz_esp_stored_reader(s_reader);
        if (err != ESP_OK) return err;
    } else {
        /* The satellite draws its own reader identifier (decision 14). */
        bootloader_random_enable();
        esp_fill_random(s_reader, sizeof s_reader);
        bootloader_random_disable();
        s_setup = malloc(LZ_BLE_SETUP_PART * LZ_BLE_MAX_PARTS);
        if (!s_setup) return ESP_ERR_NO_MEM;
    }
    snprintf(s_name, sizeof s_name, "Lebenszeichen %02X%02X", s_reader[0], s_reader[1]);
    s_q = xQueueCreate(16, sizeof(qmsg));
    if (!s_q) return ESP_ERR_NO_MEM;

    esp_err_t err = nimble_port_init();
    if (err != ESP_OK) return err;
    ble_hs_cfg.sync_cb = on_sync;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    if (ble_gatts_count_cfg(s_services) != 0 || ble_gatts_add_svcs(s_services) != 0) {
        return ESP_FAIL;
    }
    ble_svc_gap_device_name_set(s_name);
    if (xTaskCreate(session_task, "lz-ble", 8192, NULL, 5, NULL) != pdPASS) return ESP_ERR_NO_MEM;
    nimble_port_freertos_init(host_task);
    if (s_ui.advertising) s_ui.advertising(s_ui.user, s_name);
    ESP_LOGI(TAG, "setup over BLE as %s", s_name);
    return ESP_OK;
}
