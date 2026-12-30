#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bootloader_random.h"
#include "bsp/esp-bsp.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "lvgl.h"
#include "nvs_flash.h"
#include "protocomm_ble.h"
#include "protocomm_security.h"
#include "ui.h"
#include "voice.h"
#include "widget.h"
#include "wifi_provisioning/manager.h"
#include "wifi_provisioning/scheme_ble.h"

#define NETWORK_READY BIT0
#define PROVISIONING BIT1

static EventGroupHandle_t network;
static char setup_code[17];

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (!(xEventGroupGetBits(network) & PROVISIONING)) esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(network, NETWORK_READY);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupSetBits(network, NETWORK_READY);
    }
}

static esp_err_t save_pairing_state(uint8_t paired)
{
    nvs_handle_t handle;
    esp_err_t result = nvs_open("market_demo", NVS_READWRITE, &handle);
    if (result != ESP_OK) return result;
    result = nvs_set_u8(handle, "paired", paired);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    return result;
}

static bool has_pairing_state(void)
{
    nvs_handle_t handle;
    if (nvs_open("market_demo", NVS_READONLY, &handle) != ESP_OK) return false;
    uint8_t paired = 0;
    nvs_get_u8(handle, "paired", &paired);
    nvs_close(handle);
    return paired == 1;
}

/* Holding the status bar for 3 seconds forgets the Wi-Fi pairing and restarts into setup. */
static void reset_wifi(void)
{
    if (save_pairing_state(0) == ESP_OK) esp_restart();
    ui_set_status("Could not reset Wi-Fi");
}

static void provisioning_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == PROTOCOMM_TRANSPORT_BLE_EVENT) {
        ESP_LOGI("setup", "BLE %s", id == PROTOCOMM_TRANSPORT_BLE_CONNECTED ? "connected" : "disconnected");
        return;
    }
    if (base == PROTOCOMM_SECURITY_SESSION_EVENT) {
        if (id == PROTOCOMM_SECURITY_SESSION_SETUP_OK) {
            ESP_LOGI("setup", "Secure session established");
        } else if (id == PROTOCOMM_SECURITY_SESSION_CREDENTIALS_MISMATCH) {
            ESP_LOGE("setup", "Setup code mismatch");
        } else {
            ESP_LOGE("setup", "Secure session failed (event %ld)", (long)id);
        }
        return;
    }
    switch (id) {
    case WIFI_PROV_START:
        ESP_LOGI("setup", "Provisioning started");
        break;
    case WIFI_PROV_CRED_RECV:
        ESP_LOGI("setup", "Wi-Fi credentials received");
        break;
    case WIFI_PROV_CRED_SUCCESS:
        ESP_LOGI("setup", "Wi-Fi connected; saving pairing");
        ESP_ERROR_CHECK_WITHOUT_ABORT(save_pairing_state(1));
        break;
    case WIFI_PROV_CRED_FAIL: {
        wifi_prov_sta_fail_reason_t *reason = data;
        ESP_LOGE("setup", "Wi-Fi connection failed: %s",
                 *reason == WIFI_PROV_STA_AUTH_ERROR ? "wrong password" : "network not found");
        ESP_ERROR_CHECK_WITHOUT_ABORT(wifi_prov_mgr_reset_sm_state_on_failure());
        break;
    }
    case WIFI_PROV_END:
        ESP_LOGI("setup", "Provisioning ended");
        break;
    default:
        break;
    }
}

static lv_obj_t *show_pairing_screen(const char *service_name)
{
    bsp_display_lock(0);
    lv_obj_t *screen = lv_obj_create(NULL);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_hex(0xFFFFFF), 0);
    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "Set up Wi-Fi with ESP BLE Provisioning");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 10);
    lv_obj_t *qr = lv_qrcode_create(screen);
    lv_qrcode_set_size(qr, 150);
    lv_obj_set_style_border_color(qr, lv_color_white(), 0);
    lv_obj_set_style_border_width(qr, 8, 0);
    char payload[128];
    snprintf(payload, sizeof(payload),
             "{\"ver\":\"v1\",\"name\":\"%s\",\"pop\":\"%s\",\"transport\":\"ble\"}",
             service_name, setup_code);
    lv_qrcode_update(qr, payload, strlen(payload));
    lv_obj_align(qr, LV_ALIGN_TOP_MID, 0, 33);
    lv_obj_t *details = lv_label_create(screen);
    lv_label_set_text_fmt(details, "%s\nSetup code: %s", service_name, setup_code);
    lv_obj_set_style_text_align(details, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(details, LV_ALIGN_BOTTOM_MID, 0, -6);
    lv_screen_load(screen);
    bsp_display_unlock();
    return screen;
}

/* Refreshes each widget when it is due. */
static void data_task(void *arg)
{
    bool clock_started = false;
    bool clock_valid = false;
    for (;;) {
        bool online = (xEventGroupWaitBits(network, NETWORK_READY, pdFALSE, pdTRUE,
                                          pdMS_TO_TICKS(5000)) & NETWORK_READY) != 0;
        if (online && !clock_started) clock_started = esp_netif_sntp_start() == ESP_OK;
        if (online && clock_started && !clock_valid) {
            clock_valid = esp_netif_sntp_sync_wait(pdMS_TO_TICKS(7000)) == ESP_OK;
        }
        bool ready = online && clock_valid;
        const char *reason = !online ? "Waiting for Wi-Fi" : "Waiting for network time";
        int64_t now = esp_timer_get_time();
        for (int i = 0; i < widget_count; ++i) {
            widget_t *widget = &widgets[i];
            if (ready && now < widget->next_refresh_us) continue;
            widget->type->refresh(widget, ready, reason);
            if (ready) widget->next_refresh_us = esp_timer_get_time() + widget->refresh_seconds * 1000000LL;
        }
        if (!online) esp_wifi_connect();
        vTaskDelay(pdMS_TO_TICKS(ready ? 1000 : 5000));
    }
}

void app_main(void)
{
    uint32_t secret[2];
    bootloader_random_enable();
    esp_fill_random(secret, sizeof(secret));
    bootloader_random_disable();
    snprintf(setup_code, sizeof(setup_code), "%08lx%08lx",
             (unsigned long)secret[0], (unsigned long)secret[1]);

    if (bsp_display_start() == NULL) return;
    bsp_display_backlight_on();

    esp_err_t nvs = nvs_flash_init();
    if (nvs != ESP_OK) {
        ui_show_widgets(NULL, NULL);
        ui_set_status("Cannot initialize Wi-Fi storage");
        return;
    }
    network = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_FLASH));
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    wifi_prov_mgr_config_t provisioning = {
        .scheme = wifi_prov_scheme_ble,
        .scheme_event_handler = WIFI_PROV_SCHEME_BLE_EVENT_HANDLER_FREE_BTDM,
        .wifi_prov_conn_cfg = {.wifi_conn_attempts = 3},
    };
    ESP_ERROR_CHECK(wifi_prov_mgr_init(provisioning));
    bool provisioned = false;
    ESP_ERROR_CHECK(wifi_prov_mgr_is_provisioned(&provisioned));
    if (!provisioned || !has_pairing_state()) {
        xEventGroupSetBits(network, PROVISIONING);
        if (provisioned) ESP_ERROR_CHECK(wifi_prov_mgr_reset_provisioning());
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_PROV_EVENT, ESP_EVENT_ANY_ID, provisioning_event, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(PROTOCOMM_TRANSPORT_BLE_EVENT, ESP_EVENT_ANY_ID, provisioning_event, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(PROTOCOMM_SECURITY_SESSION_EVENT, ESP_EVENT_ANY_ID, provisioning_event, NULL));
        uint8_t mac[6];
        ESP_ERROR_CHECK(esp_wifi_get_mac(WIFI_IF_STA, mac));
        char service_name[12];
        snprintf(service_name, sizeof(service_name), "PROV_%02X%02X%02X", mac[3], mac[4], mac[5]);
        ESP_ERROR_CHECK(wifi_prov_mgr_start_provisioning(WIFI_PROV_SECURITY_1, setup_code, service_name, NULL));
        lv_obj_t *prior = lv_screen_active();
        lv_obj_t *pairing_screen = show_pairing_screen(service_name);
        wifi_prov_mgr_wait();
        wifi_prov_mgr_deinit();
        xEventGroupClearBits(network, PROVISIONING);
        bsp_display_lock(0);
        lv_screen_load(prior);
        lv_obj_delete(pairing_screen);
        bsp_display_unlock();
    } else {
        wifi_prov_mgr_deinit();
        ESP_ERROR_CHECK(esp_wifi_start());
    }
    memset(setup_code, 0, sizeof(setup_code));
    /* Bluetooth is released now, so Wi-Fi power saving can go: it adds latency to every voice packet. */
    esp_wifi_set_ps(WIFI_PS_NONE);
    ui_show_widgets(voice_tap, reset_wifi);

    esp_sntp_config_t time_config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    time_config.start = false;
    ESP_ERROR_CHECK(esp_netif_sntp_init(&time_config));
    if (xTaskCreate(data_task, "data", 12288, NULL, 5, NULL) != pdPASS) ui_set_status("Cannot start data task");
    voice_start();
}
