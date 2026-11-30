/* SPDX-License-Identifier: LGPL-3.0-or-later WITH LicenseRef-Lebenszeichen-static-linking-exception */
/*
 * The ESP-IDF adapter around lz_core: one task owns the context and moves
 * bytes between it and WiFi, NTP, the relays (HTTPS and WebSocket with the
 * certificate bundle) and NVS. The application supplies the board: display,
 * light and buttons, through hooks that run in that task.
 *
 *   nvs_flash_init();
 *   if (!lz_esp_has_state()) {           // fresh or factory reset
 *       lz_esp_setup_serial(...);         // setup over USB serial
 *   }
 *   lz_esp_start(&hooks);
 *   // from button handlers, any task:
 *   lz_esp_press(); lz_esp_long_press(); lz_esp_ask(1);
 */
#ifndef LZ_ESP_H
#define LZ_ESP_H

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "lz/lz.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Connection status for the display. */
typedef struct {
    uint8_t wifi;       /* associated with an address */
    uint8_t time;       /* the clock is set (NTP) */
    uint8_t relays;     /* relays the setup uses */
    uint8_t connected;  /* of them with an open WebSocket */
    uint8_t wifi_reason; /* the last WiFi disconnect reason (wifi_err_reason_t), 0 if none */
} lz_esp_status;

/* Called in the Lebenszeichen task. ctx is valid only during the call and
 * must not be changed. */
typedef struct {
    void *user;
    void (*view)(void *user, const lz_ctx *ctx);  /* the display changed */
    void (*led)(void *user, int led);              /* LZ_LED_* */
    void (*event)(void *user, const lz_ctx *ctx, const lz_event *ev);
    void (*status)(void *user, const lz_esp_status *st);
    void (*tick)(void *user, const lz_ctx *ctx);   /* once a second */
    /* Removed on a full device or factory reset: the state is erased.
     * The adapter restarts the chip after this returns. */
    void (*erased)(void *user);
} lz_esp_hooks;

/* Whether NVS holds a state. Needs nvs_flash_init(). */
int lz_esp_has_state(void);

/* Installs a setup (wire-format.md, "Satellite setup") and stores it.
 * Before lz_esp_start. LZ_OK or the core's error. */
int lz_esp_install(const uint8_t *setup, size_t len);

/* Erases the stored state (factory reset). */
esp_err_t lz_esp_erase(void);

/* Loads the state, starts WiFi, NTP and the task. ESP_ERR_NOT_FOUND
 * without a stored state, ESP_ERR_INVALID_STATE if it does not load. */
esp_err_t lz_esp_start(const lz_esp_hooks *hooks);

/* Buttons; safe from any task, also before the task runs (dropped then). */
void lz_esp_press(void);
void lz_esp_long_press(void);
void lz_esp_ask(uint8_t button);

/* For the setup over BLE: the stored reader identifier (ESP_OK), and a new
 * WiFi stored into the state (before lz_esp_start). */
esp_err_t lz_esp_stored_reader(uint8_t reader[16]);
esp_err_t lz_esp_set_wifi(const uint8_t *name, size_t name_len, const uint8_t *password,
                          size_t password_len);
/* Called in the Lebenszeichen task after the hooks' status, for the BLE
 * setup to report progress; NULL to stop. */
void lz_esp_observe_status(void (*fn)(const lz_esp_status *st));

/* Setup over BLE (wire-format.md, "Setup over BLE"). Starts advertising and
 * returns; the session runs in its own task. A setup or new WiFi is stored
 * and lz_esp_start(hooks) is called; once the relay is reached, or the
 * setup failed, the chip restarts. ui is called from that task. */
typedef struct {
    void *user;
    void (*advertising)(void *user, const char *name); /* waiting for a phone */
    void (*connected)(void *user);                     /* a phone connected */
    void (*code)(void *user, const char *code);        /* compare, then press */
    void (*progress)(void *user, int what, int detail); /* LZ_ESP_BLE_* */
} lz_esp_ble_ui;

enum {
    LZ_ESP_BLE_PRESSED = 1,  /* the press is sent; detail: the phone confirmed too */
    LZ_ESP_BLE_CONFIRMED,    /* the phone confirmed; detail: the button was pressed too */
    LZ_ESP_BLE_RECEIVING,    /* parts of the setup arrive */
    LZ_ESP_BLE_STORED,
    LZ_ESP_BLE_WIFI,         /* WiFi connected */
    LZ_ESP_BLE_DONE,         /* relay reached; restarting */
    LZ_ESP_BLE_FAILED        /* detail: the status step that failed */
};

esp_err_t lz_esp_ble_setup(int installed, const lz_esp_hooks *hooks, const lz_esp_ble_ui *ui);
/* The button, while setup mode runs. */
void lz_esp_ble_press(void);

/* Setup over USB serial (USB-Serial-JTAG), for development until BLE:
 * reads the hex that `lz satellite add` prints and, once input pauses for
 * 300 ms, tries it as a setup; the first one the core accepts is installed
 * and stored. Logging is silenced while it waits. progress(user, bytes,
 * refused) is called as hex arrives, and with bytes 0 when input stopped
 * for 5 seconds without forming a setup (refused: the core's error for
 * what arrived, LZ_OK if nothing did); it may be NULL. Returns LZ_OK once
 * installed; blocks until then. */
int lz_esp_setup_serial(void (*progress)(void *user, size_t bytes, int refused), void *user);

#ifdef __cplusplus
}
#endif

#endif
