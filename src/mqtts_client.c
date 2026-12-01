#include "mqtts_client.h"
#include "certs_embed.h"

#include <stdio.h>
#include <string.h>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "mqtt_client.h"
#include "nvs_flash.h"

#define WIFI_SSID      "test"
#define WIFI_PASS      "windows123*"
#define MQTTS_URI      "mqtts://192.168.137.160:8883"
#define TOPIC_TELEMETRY "esp32/telemetry"
#define TOPIC_CMD       "esp32/cmd"

static const char *TAG = "MQTTS_CLIENT";

static esp_mqtt_client_handle_t s_mqtt_client = NULL;
static bool s_mqtt_connected = false;
static mqtts_cmd_callback_t s_cmd_cb = NULL;

static void mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED:
        ESP_LOGI(TAG, "MQTTS conectado al broker %s", MQTTS_URI);
        s_mqtt_connected = true;
        esp_mqtt_client_subscribe(s_mqtt_client, TOPIC_CMD, 1);
        break;
    case MQTT_EVENT_DISCONNECTED:
        ESP_LOGW(TAG, "MQTTS desconectado del broker");
        s_mqtt_connected = false;
        break;
    case MQTT_EVENT_DATA:
        if (event->topic_len > 0 && event->data_len > 0 &&
            strncmp(event->topic, TOPIC_CMD, event->topic_len) == 0) {
            char cmd_buf[128];
            int copy_len = event->data_len < (int)(sizeof(cmd_buf) - 1) ? event->data_len : (int)(sizeof(cmd_buf) - 1);
            memcpy(cmd_buf, event->data, copy_len);
            cmd_buf[copy_len] = '\0';
            ESP_LOGI(TAG, "Comando MQTTS recibido: %s", cmd_buf);
            if (s_cmd_cb) {
                s_cmd_cb(cmd_buf);
            }
        }
        break;
    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "Error en MQTTS");
        break;
    default:
        break;
    }
}

static void mqtt_app_start(void)
{
    if (s_mqtt_client != NULL) {
        return;
    }

    const esp_mqtt_client_config_t mqtt_cfg = {
        .broker = {
            .address.uri = MQTTS_URI,
            .verification.certificate = CA_CRT_PEM,
        },
        .credentials = {
            .authentication = {
                .certificate = ESP32_CRT_PEM,
                .key = ESP32_KEY_PEM,
            },
        },
    };

    s_mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
    esp_mqtt_client_register_event(s_mqtt_client, ESP_EVENT_ANY_ID, mqtt_event_handler, NULL);
    esp_mqtt_client_start(s_mqtt_client);
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        s_mqtt_connected = false;
        ESP_LOGW(TAG, "Wi-Fi desconectado, reintentando...");
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Wi-Fi conectado! IP: " IPSTR, IP2STR(&event->ip_info.ip));
        mqtt_app_start();
    }
}

void mqtts_client_start(mqtts_cmd_callback_t cmd_cb)
{
    s_cmd_cb = cmd_cb;

    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_config_t wifi_config = {
        .sta = {
            .ssid = WIFI_SSID,
            .password = WIFI_PASS,
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,
        },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
    ESP_ERROR_CHECK(esp_wifi_start());
}

bool mqtts_publish_telemetry(const char *json_payload)
{
    if (!s_mqtt_connected || s_mqtt_client == NULL || json_payload == NULL) {
        return false;
    }
    int msg_id = esp_mqtt_client_publish(s_mqtt_client, TOPIC_TELEMETRY, json_payload, 0, 0, 0);
    return msg_id >= 0;
}

bool mqtts_is_connected(void)
{
    return s_mqtt_connected;
}

