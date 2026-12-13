#pragma once

#include <atomic>
#include <cstring>

#include "esp_check.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "nvs_flash.h"

// The default station and its event handlers live for the application's lifetime.
class Audio_WiFi {
  public:
    // Returns once the station has started. DHCP completes asynchronously.
    bool begin(const char* ssid, const char* password) {
        wifi_config_t config{};
        if (!ssid || !*ssid || !password || strlen(ssid) > sizeof(config.sta.ssid) ||
            strlen(password) > sizeof(config.sta.password)) {
            ESP_LOGE(TAG, "Invalid SSID or password length");
            return false;
        }
        memcpy(config.sta.ssid, ssid, strlen(ssid));
        memcpy(config.sta.password, password, strlen(password));
        return start(config) == ESP_OK;
    }

    bool isConnected() const { return connected.load(); }

  private:
    static constexpr const char* TAG = "Audio_WiFi";
    inline static std::atomic<bool> connected{false};

    static void onEvent(void*, esp_event_base_t base, int32_t id, void* data) {
        if (base == WIFI_EVENT) {
            if (id == WIFI_EVENT_STA_STOP) connected = false;
            if (id == WIFI_EVENT_STA_DISCONNECTED) {
                connected = false;
                const auto* event = static_cast<wifi_event_sta_disconnected_t*>(data);
                ESP_LOGW(TAG, "Disconnected (reason %u), reconnecting", static_cast<unsigned>(event->reason));
            }
            if (id == WIFI_EVENT_STA_START || id == WIFI_EVENT_STA_DISCONNECTED) {
                ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_connect());
            }
        } else if (id == IP_EVENT_STA_GOT_IP) {
            const auto* event = static_cast<ip_event_got_ip_t*>(data);
            connected = true;
            ESP_LOGI(TAG, "IP address: " IPSTR, IP2STR(&event->ip_info.ip));
        } else if (id == IP_EVENT_STA_LOST_IP) {
            connected = false;
        }
    }

    static esp_err_t start(wifi_config_t& config) {
        ESP_RETURN_ON_ERROR(nvs_flash_init(), TAG, "NVS init failed");
        ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Network init failed");
        esp_err_t err = esp_event_loop_create_default();
        if (err != ESP_ERR_INVALID_STATE) ESP_RETURN_ON_ERROR(err, TAG, "Event loop init failed");

        static esp_netif_t* station = esp_netif_create_default_wifi_sta();
        if (!station) return ESP_ERR_NO_MEM;
        wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
        ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "WiFi init failed");
        ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "Storage setup failed");
        ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "Station mode failed");
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &config), TAG, "Station config failed");
        ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, onEvent, nullptr), TAG, "WiFi handler failed");
        ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, onEvent, nullptr), TAG, "IP handler failed");
        ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "WiFi start failed");
        return ESP_OK;
    }
};
