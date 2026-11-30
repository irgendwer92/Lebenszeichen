/* SPDX-License-Identifier: LGPL-3.0-or-later WITH LicenseRef-Lebenszeichen-static-linking-exception */
/*
 * Lebenszeichen satellite on the ESP32-C6 SuperMini (docs/m10-satellite.md):
 * SSD1306 on I2C, answer and ask button to GND, the onboard WS2812.
 *
 * Power-on with the answer button held: a countdown; held for 10 seconds,
 * everything is erased (factory reset). Without a state the satellite
 * waits for a setup over USB serial.
 */
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#include "board.h"
#include "display.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lz_esp.h"
#include "nvs_flash.h"
#include "sdkconfig.h"
#include "ui.h"

static const char *TAG = "satellite";

#define RESET_HOLD_S 10

static void halt(const char *big, const char *small)
{
    ui_message(big, small);
    board_light(LIGHT_WARNING);
    for (;;) vTaskDelay(portMAX_DELAY);
}

/* The answer button held at power-on: released within 2 seconds, nothing;
 * between 2 and 10 seconds, setup mode (returns 1); held for 10 seconds,
 * everything is erased (factory reset). */
static int power_on_hold(void)
{
    int tenths;
    for (tenths = 0; tenths < 10 * RESET_HOLD_S; tenths++) {
        if (tenths % 10 == 0 && tenths >= 20) {
            char line[32];
            snprintf(line, sizeof(line), "Hold %d s: reset", RESET_HOLD_S - tenths / 10);
            ui_message("Release: setup", line);
            board_light(tenths / 10 % 2 ? LIGHT_SETUP : LIGHT_WARNING);
        }
        vTaskDelay(pdMS_TO_TICKS(100));
        if (!board_answer_held()) {
            board_light(LIGHT_OFF);
            return tenths >= 20;
        }
    }
    if (lz_esp_erase() != ESP_OK) halt("Reset failed", "Erase NVS by flashing");
    ESP_LOGI(TAG, "factory reset");
    ui_message("Reset", "Everything erased");
    board_light(LIGHT_SETUP);
    while (board_answer_held()) vTaskDelay(pdMS_TO_TICKS(100));
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return 0;
}

/* Setup over USB serial stays for development, next to BLE. */
static void serial_task(void *arg)
{
    (void)arg;
    if (lz_esp_setup_serial(NULL, NULL) == LZ_OK) {
        ui_message("\xE2\x9C\x93 Set up", "over USB, restarting");
        vTaskDelay(pdMS_TO_TICKS(1000));
        esp_restart();
    }
    vTaskDelete(NULL);
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        /* The partition is unusable as it is; the state in it is lost. */
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    setenv("TZ", CONFIG_SAT_TZ, 1);
    tzset();

    ESP_ERROR_CHECK(board_init());
    if (disp_init(CONFIG_SAT_PIN_SDA, CONFIG_SAT_PIN_SCL, CONFIG_SAT_OLED_ADDR) != ESP_OK)
        ESP_LOGW(TAG, "no OLED at 0x%02x", CONFIG_SAT_OLED_ADDR);

    int setup = board_answer_held() ? power_on_hold() : 0;
    int installed = lz_esp_has_state();
    lz_esp_hooks hooks;
    ui_hooks(&hooks);

    if (!installed || setup) {
        /* Setup mode: over BLE from the app; a new satellite also takes a
         * setup over USB serial (development). */
        lz_esp_ble_ui bu;
        ui_ble(&bu, installed);
        board_setup_mode = 1;
        err = lz_esp_ble_setup(installed, &hooks, &bu);
        if (err != ESP_OK) halt("Bluetooth failed", esp_err_to_name(err));
        if (!installed) xTaskCreate(serial_task, "lz-serial", 8192, NULL, 4, NULL);
        board_buttons_start(ui_wake);
        return;
    }
    ui_message("Lebenszeichen", "Connecting...");
    board_light(LIGHT_OFF);

    err = lz_esp_start(&hooks);
    if (err == ESP_ERR_INVALID_STATE)
        halt("State damaged", "Hold button 10 s at power-on");
    if (err != ESP_OK) halt("Start failed", esp_err_to_name(err));
    board_buttons_start(ui_wake);
}
