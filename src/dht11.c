#include "dht11.h"
#include "driver/gpio.h"
#include "esp_timer.h"
#include "rom/ets_sys.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define TAG "DHT11"

static portMUX_TYPE s_dht_mux = portMUX_INITIALIZER_UNLOCKED;

static esp_err_t wait_level(int pin, int level, int timeout_us)
{
    int64_t start = esp_timer_get_time();
    while (gpio_get_level(pin) != level) {
        if ((esp_timer_get_time() - start) > timeout_us)
            return ESP_ERR_TIMEOUT;
    }
    return ESP_OK;
}

esp_err_t dht11_init(int gpio_pin)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << gpio_pin),
        .mode = GPIO_MODE_INPUT_OUTPUT_OD,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);
    gpio_set_level(gpio_pin, 1);
    vTaskDelay(pdMS_TO_TICKS(2000));
    return ESP_OK;
}

esp_err_t dht11_read(int gpio_pin, dht11_data_t *out)
{
    uint8_t data[5] = {0};

    gpio_set_level(gpio_pin, 1);
    ets_delay_us(50);

    gpio_set_level(gpio_pin, 0);
    vTaskDelay(pdMS_TO_TICKS(20));

    taskENTER_CRITICAL(&s_dht_mux);

    gpio_set_level(gpio_pin, 1);
    ets_delay_us(30);

    if (wait_level(gpio_pin, 0, 100) != ESP_OK) {
        taskEXIT_CRITICAL(&s_dht_mux);
        return ESP_ERR_TIMEOUT;
    }
    if (wait_level(gpio_pin, 1, 100) != ESP_OK) {
        taskEXIT_CRITICAL(&s_dht_mux);
        return ESP_ERR_TIMEOUT;
    }
    if (wait_level(gpio_pin, 0, 100) != ESP_OK) {
        taskEXIT_CRITICAL(&s_dht_mux);
        return ESP_ERR_TIMEOUT;
    }

    for (int i = 0; i < 40; i++) {
        if (wait_level(gpio_pin, 1, 100) != ESP_OK) {
            taskEXIT_CRITICAL(&s_dht_mux);
            return ESP_ERR_TIMEOUT;
        }
        ets_delay_us(35);
        if (gpio_get_level(gpio_pin) == 1) {
            data[i / 8] |= (1 << (7 - (i % 8)));
            if (wait_level(gpio_pin, 0, 100) != ESP_OK) {
                taskEXIT_CRITICAL(&s_dht_mux);
                return ESP_ERR_TIMEOUT;
            }
        }
    }

    taskEXIT_CRITICAL(&s_dht_mux);

    uint8_t checksum = (uint8_t)(data[0] + data[1] + data[2] + data[3]);
    if (checksum != data[4]) {
        return ESP_ERR_INVALID_CRC;
    }

    out->humidity    = (float)data[0] + (float)data[1] * 0.1f;
    out->temperature = (float)data[2] + (float)data[3] * 0.1f;

    return ESP_OK;
}
