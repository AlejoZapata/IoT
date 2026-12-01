#include <ctype.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "driver/uart.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"

#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"

#include "dht11.h"
#include "mqtts_client.h"

#define TAG "ENV_CTRL"

// ==============================================================================
// CONFIGURACIÓN DE PINES (GPIO)
// ==============================================================================

// Actuadores (5 Relés)
#define RELAY_1_GPIO GPIO_NUM_35 // Rele 1: Refrigeración celda peltier (DIS)
#define RELAY_2_GPIO GPIO_NUM_36 // Rele 2: Celda peltier (PEL)
#define RELAY_3_GPIO GPIO_NUM_37 // Rele 3: Calefactor (RAD)
#define RELAY_4_GPIO GPIO_NUM_38 // Rele 4: Ventilador deshumidificador (V_DES)
#define RELAY_5_GPIO GPIO_NUM_39 // Rele 5: Atomizadores ultrasónicos (HUM)

// Lógica de relés: Activos en nivel BAJO (Active LOW)
#define RELAY_ON  0
#define RELAY_OFF 1

// Sensores
#define DHT11_GPIO GPIO_NUM_40   // DHT11: Temperatura y Humedad Ambiental

// LM35 #1: Sensor Disipador Celda Peltier (T_DIS) -> ADC1 Canal 8 (GPIO 9)
#define LM35_DIS_GPIO        GPIO_NUM_9
#define LM35_DIS_ADC_UNIT    ADC_UNIT_1
#define LM35_DIS_ADC_CHANNEL ADC_CHANNEL_8

// LM35 #2: Sensor Temperatura de Producto (T_PROD) -> ADC2 Canal 0 (GPIO 11)
#define LM35_PROD_GPIO        GPIO_NUM_11
#define LM35_PROD_ADC_UNIT    ADC_UNIT_2
#define LM35_PROD_ADC_CHANNEL ADC_CHANNEL_0

// Número de muestras para promediar lectura de LM35 y atenuar ruido
#define LM35_AVG_SAMPLES 16

// Puerto UART hacia pantalla RP2040 (Pin Físico 2 del Pico / GP1 RX)
#define UART_DISPLAY_PORT    UART_NUM_1
#define UART_DISPLAY_TX_GPIO GPIO_NUM_17
#define UART_DISPLAY_RX_GPIO GPIO_NUM_18
#define UART_DISPLAY_BAUD    115200

// Puerto UART para consola de usuario (COM17 en PC)
#define UART_CLI_PORT UART_NUM_0
#define UART_CLI_BAUD 115200

// ==============================================================================
// PARÁMETROS DE CONTROL Y SEGURIDAD
// ==============================================================================

// Protección celda Peltier: Si supera 50.0 °C, se apaga de inmediato
#define PELTIER_MAX_SAFE_TEMP 50.0f
#define PELTIER_RECOVER_TEMP  45.0f // Temperatura de reanudación segura

// Bandas muertas (histéresis) para evitar conmutaciones erráticas de relés
#define TEMP_HYSTERESIS 0.5f // ±0.5 °C
#define HUM_HYSTERESIS  2.0f // ±2.0 %

// ==============================================================================
// ESTRUCTURA DE ESTADO DEL SISTEMA
// ==============================================================================

typedef struct {
    // Lecturas de sensores actuales
    float t_amb;     // DHT11: Temperatura ambiente (°C)
    float h_amb;     // DHT11: Humedad ambiente (%)
    float t_dis;     // LM35 #1: Temperatura del disipador peltier (°C)
    float t_prod;    // LM35 #2: Temperatura del producto (°C)
    bool dht_valid;
    bool lm35_dis_valid;
    bool lm35_prod_valid;

    // Consignas del usuario
    float target_temp;
    bool temp_control_enabled;

    float target_hum;
    bool hum_control_enabled;

    // Estados de actuadores (true = Encendido / ON, false = Apagado / OFF)
    bool dis_on;   // Relé 1: Refrigeración peltier
    bool pel_on;   // Relé 2: Celda peltier
    bool rad_on;   // Relé 3: Calefactor
    bool v_des_on; // Relé 4: Ventilador deshumidificador
    bool hum_on;   // Relé 5: Humidificador ultrasónico

    // Estado de protección de seguridad
    bool peltier_overheat_cutoff;
} system_state_t;

static system_state_t g_state = {
    .t_amb = 25.0f,
    .h_amb = 50.0f,
    .t_dis = 30.0f,
    .t_prod = 20.0f,
    .dht_valid = false,
    .lm35_dis_valid = false,
    .lm35_prod_valid = false,
    .target_temp = 25.0f,
    .temp_control_enabled = false,
    .target_hum = 50.0f,
    .hum_control_enabled = false,
    .dis_on = false,
    .pel_on = false,
    .rad_on = false,
    .v_des_on = false,
    .hum_on = false,
    .peltier_overheat_cutoff = false,
};

static SemaphoreHandle_t g_state_mutex = NULL;

// Handles ADC
static adc_oneshot_unit_handle_t s_adc1_handle = NULL;
static adc_oneshot_unit_handle_t s_adc2_handle = NULL;
static adc_cali_handle_t s_adc1_cali_handle = NULL;
static adc_cali_handle_t s_adc2_cali_handle = NULL;

// ==============================================================================
// FUNCIONES AUXILIARES: ADC Y LM35
// ==============================================================================

static bool adc_calibration_init(adc_unit_t unit, adc_channel_t channel, adc_atten_t atten, adc_cali_handle_t *out_handle)
{
    esp_err_t ret = ESP_FAIL;
    bool calibrated = false;

#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t cali_config = {
        .unit_id = unit,
        .chan = channel,
        .atten = atten,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ret = adc_cali_create_scheme_curve_fitting(&cali_config, out_handle);
    if (ret == ESP_OK) {
        calibrated = true;
    }
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED
    adc_cali_line_fitting_config_t cali_config = {
        .unit_id = unit,
        .atten = atten,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ret = adc_cali_create_scheme_line_fitting(&cali_config, out_handle);
    if (ret == ESP_OK) {
        calibrated = true;
    }
#endif

    if (!calibrated) {
        ESP_LOGW(TAG, "Calibración eFuse no disponible para ADC unit %d canal %d. Usando estimación de voltaje.", unit + 1, channel);
    }
    return calibrated;
}

static void init_adc_sensors(void)
{
    // 1. Configurar ADC1 para LM35 Disipador (GPIO 9, Canal 8)
    adc_oneshot_unit_init_cfg_t init_config1 = {
        .unit_id = LM35_DIS_ADC_UNIT,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_config1, &s_adc1_handle));

    adc_oneshot_chan_cfg_t chan_config1 = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(s_adc1_handle, LM35_DIS_ADC_CHANNEL, &chan_config1));
    adc_calibration_init(LM35_DIS_ADC_UNIT, LM35_DIS_ADC_CHANNEL, ADC_ATTEN_DB_12, &s_adc1_cali_handle);

    // 2. Configurar ADC2 para LM35 Producto (GPIO 11, Canal 0)
    adc_oneshot_unit_init_cfg_t init_config2 = {
        .unit_id = LM35_PROD_ADC_UNIT,
    };
    ESP_ERROR_CHECK(adc_oneshot_new_unit(&init_config2, &s_adc2_handle));

    adc_oneshot_chan_cfg_t chan_config2 = {
        .atten = ADC_ATTEN_DB_12,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    ESP_ERROR_CHECK(adc_oneshot_config_channel(s_adc2_handle, LM35_PROD_ADC_CHANNEL, &chan_config2));
    adc_calibration_init(LM35_PROD_ADC_UNIT, LM35_PROD_ADC_CHANNEL, ADC_ATTEN_DB_12, &s_adc2_cali_handle);

    ESP_LOGI(TAG, "Sensores ADC LM35 inicializados correctamente.");
}

static float read_lm35_temperature(adc_oneshot_unit_handle_t handle, adc_cali_handle_t cali_handle, adc_channel_t channel, bool *out_valid)
{
    int total_mv = 0;
    int valid_samples = 0;

    for (int i = 0; i < LM35_AVG_SAMPLES; i++) {
        int raw = 0;
        esp_err_t err = adc_oneshot_read(handle, channel, &raw);
        if (err == ESP_OK) {
            int voltage_mv = 0;
            if (cali_handle != NULL) {
                if (adc_cali_raw_to_voltage(cali_handle, raw, &voltage_mv) == ESP_OK) {
                    total_mv += voltage_mv;
                    valid_samples++;
                }
            } else {
                // Cálculo aproximado: Rango ~0 a 3100 mV en 12 bits (4095)
                voltage_mv = (int)((float)raw * 3100.0f / 4095.0f);
                total_mv += voltage_mv;
                valid_samples++;
            }
        }
        esp_rom_delay_us(500);
    }

    if (valid_samples == 0) {
        if (out_valid) *out_valid = false;
        return 0.0f;
    }

    if (out_valid) *out_valid = true;
    float avg_mv = (float)total_mv / valid_samples;
    // El sensor LM35 entrega exactamente 10 mV por cada grado Celsius (ej. 250 mV = 25.0 °C)
    float temp_c = avg_mv / 10.0f;
    return temp_c;
}

// ==============================================================================
// FUNCIONES DE CONTROL DE RELÉS
// ==============================================================================

static void init_relays(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << RELAY_1_GPIO) |
                        (1ULL << RELAY_2_GPIO) |
                        (1ULL << RELAY_3_GPIO) |
                        (1ULL << RELAY_4_GPIO) |
                        (1ULL << RELAY_5_GPIO),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);

    // Todos los relés apagados al inicio
    gpio_set_level(RELAY_1_GPIO, RELAY_OFF);
    gpio_set_level(RELAY_2_GPIO, RELAY_OFF);
    gpio_set_level(RELAY_3_GPIO, RELAY_OFF);
    gpio_set_level(RELAY_4_GPIO, RELAY_OFF);
    gpio_set_level(RELAY_5_GPIO, RELAY_OFF);

    ESP_LOGI(TAG, "5 Relés inicializados en estado APAGADO (Active LOW).");
}

static void apply_relay_states(const system_state_t *st)
{
    gpio_set_level(RELAY_1_GPIO, st->dis_on   ? RELAY_ON : RELAY_OFF);
    gpio_set_level(RELAY_2_GPIO, st->pel_on   ? RELAY_ON : RELAY_OFF);
    gpio_set_level(RELAY_3_GPIO, st->rad_on   ? RELAY_ON : RELAY_OFF);
    gpio_set_level(RELAY_4_GPIO, st->v_des_on ? RELAY_ON : RELAY_OFF);
    gpio_set_level(RELAY_5_GPIO, st->hum_on   ? RELAY_ON : RELAY_OFF);
}

// ==============================================================================
// COMUNICACIÓN UART
// ==============================================================================

static void init_uart_ports(void)
{
    // UART1: Hacia pantalla RP2040 (Pin Físico 2 / GP1 RX)
    uart_config_t uart_display_cfg = {
        .baud_rate = UART_DISPLAY_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_param_config(UART_DISPLAY_PORT, &uart_display_cfg));
    ESP_ERROR_CHECK(uart_set_pin(UART_DISPLAY_PORT, UART_DISPLAY_TX_GPIO, UART_DISPLAY_RX_GPIO, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    ESP_ERROR_CHECK(uart_driver_install(UART_DISPLAY_PORT, 1024, 1024, 0, NULL, 0));

    // UART0: Consola de usuario / PC (COM17)
    uart_config_t uart_cli_cfg = {
        .baud_rate = UART_CLI_BAUD,
        .data_bits = UART_DATA_8_BITS,
        .parity    = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    ESP_ERROR_CHECK(uart_param_config(UART_CLI_PORT, &uart_cli_cfg));
    ESP_ERROR_CHECK(uart_driver_install(UART_CLI_PORT, 1024, 0, 0, NULL, 0));

    ESP_LOGI(TAG, "UARTs configurados. UART1 TX: GPIO %d a %d baudios.", UART_DISPLAY_TX_GPIO, UART_DISPLAY_BAUD);
}

// ==============================================================================
// TAREA 1: LECTURA DE SENSORES
// ==============================================================================

static void sensors_task(void *pvParameters)
{
    ESP_LOGI(TAG, "Iniciando tarea de sensores (DHT11 en GPIO %d, LM35s en GPIO 9 y 11)...", DHT11_GPIO);
    dht11_init(DHT11_GPIO);

    dht11_data_t dht_data;

    while (1) {
        // 1. Lectura de DHT11 (Temperatura y Humedad Ambiente)
        esp_err_t dht_err = dht11_read(DHT11_GPIO, &dht_data);

        // 2. Lectura de LM35 Disipador y Producto
        bool dis_valid = false;
        bool prod_valid = false;
        float t_dis_val  = read_lm35_temperature(s_adc1_handle, s_adc1_cali_handle, LM35_DIS_ADC_CHANNEL, &dis_valid);
        float t_prod_val = read_lm35_temperature(s_adc2_handle, s_adc2_cali_handle, LM35_PROD_ADC_CHANNEL, &prod_valid);

        // 3. Actualizar estado compartido protegido por mutex
        if (xSemaphoreTake(g_state_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (dht_err == ESP_OK) {
                g_state.t_amb = dht_data.temperature;
                g_state.h_amb = dht_data.humidity;
                g_state.dht_valid = true;
            } else {
                g_state.dht_valid = false;
            }

            if (dis_valid) {
                g_state.t_dis = t_dis_val;
                g_state.lm35_dis_valid = true;
            }

            if (prod_valid) {
                g_state.t_prod = t_prod_val;
                g_state.lm35_prod_valid = true;
            }

            // ==================================================================
            // VERIFICACIÓN INMEDIATA DE SEGURIDAD (PROTECCIÓN DE CELDA PELTIER)
            // Si la temperatura del disipador de la peltier supera los 50°C en
            // cualquier momento, la celda se debe apagar de manera instantánea.
            // ==================================================================
            if (g_state.t_dis >= PELTIER_MAX_SAFE_TEMP) {
                if (!g_state.peltier_overheat_cutoff) {
                    ESP_LOGE(TAG, "¡ALERTA CRÍTICA DE SEGURIDAD! T_DIS = %.1f °C superó los 50.0 °C. "
                                  "Apagando celda Peltier y forzando ventilación de disipador.", g_state.t_dis);
                }
                g_state.peltier_overheat_cutoff = true;
                g_state.pel_on = false; // Celda Peltier APAGADA INMEDIATAMENTE
                g_state.dis_on = true;  // Forzar refrigeración activa del disipador
                apply_relay_states(&g_state);
            } else if (g_state.peltier_overheat_cutoff && g_state.t_dis <= PELTIER_RECOVER_TEMP) {
                // Recuperación tras disiparse el calor
                g_state.peltier_overheat_cutoff = false;
                ESP_LOGI(TAG, "Seguridad Peltier restablecida: T_DIS = %.1f °C descendió por debajo de %.1f °C.",
                         g_state.t_dis, PELTIER_RECOVER_TEMP);
            }

            xSemaphoreGive(g_state_mutex);
        }

        // El sensor DHT11 requiere al menos 1.5 - 2 segundos entre lecturas consecutivas
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

// ==============================================================================
// TAREA 2: LÓGICA DE CONTROL AMBIENTAL
// ==============================================================================

static void control_task(void *pvParameters)
{
    ESP_LOGI(TAG, "Iniciando tarea de control ambiental...");

    while (1) {
        if (xSemaphoreTake(g_state_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {

            // ------------------------------------------------------------------
            // 1. CONTROL DE TEMPERATURA
            // Actuadores: Rele 1 (DIS), Rele 2 (PEL), Rele 3 (RAD)
            // ------------------------------------------------------------------
            if (g_state.temp_control_enabled) {
                float temp_error = g_state.t_amb - g_state.target_temp;

                if (temp_error > TEMP_HYSTERESIS) {
                    // Temperatura ambiente mayor a la deseada -> REFRIGERAR
                    g_state.rad_on = false; // Apagar calefactor

                    if (!g_state.peltier_overheat_cutoff) {
                        // Si el disipador está seguro (<50°C), encender refrigeración y celda peltier
                        g_state.dis_on = true; // Rele 1: Refrigeración peltier
                        g_state.pel_on = true; // Rele 2: Celda peltier
                    } else {
                        // Disipador sobrecalentado: Celda apagada, disipador encendido para enfriar
                        g_state.pel_on = false;
                        g_state.dis_on = true;
                    }
                } else if (temp_error < -TEMP_HYSTERESIS) {
                    // Temperatura ambiente menor a la deseada -> CALEFACCIONAR
                    g_state.pel_on = false; // Apagar celda peltier
                    g_state.rad_on = true;  // Encender calefactor

                    // El disipador puede apagarse si ya está frío y no está sobrecalentado
                    if (g_state.t_dis < 40.0f && !g_state.peltier_overheat_cutoff) {
                        g_state.dis_on = false;
                    }
                } else {
                    // Dentro del rango de consigna (banda muerta alcanzada)
                    g_state.pel_on = false;
                    g_state.rad_on = false;
                    if (g_state.t_dis < 40.0f && !g_state.peltier_overheat_cutoff) {
                        g_state.dis_on = false;
                    }
                }
            } else {
                // Control de temperatura no activo
                g_state.pel_on = false;
                g_state.rad_on = false;
                if (g_state.t_dis < 40.0f && !g_state.peltier_overheat_cutoff) {
                    g_state.dis_on = false;
                }
            }

            // ------------------------------------------------------------------
            // 2. CONTROL DE HUMEDAD
            // Actuadores: Rele 4 (V_DES), Rele 5 (HUM)
            // ------------------------------------------------------------------
            if (g_state.hum_control_enabled) {
                float hum_error = g_state.h_amb - g_state.target_hum;

                if (hum_error > HUM_HYSTERESIS) {
                    // Humedad ambiente mayor a la deseada -> DESHUMIDIFICAR
                    g_state.v_des_on = true;  // Rele 4: Ventilador deshumidificador ON
                    g_state.hum_on   = false; // Rele 5: Atomizadores ultrasónicos OFF
                } else if (hum_error < -HUM_HYSTERESIS) {
                    // Humedad ambiente menor a la deseada -> HUMIDIFICAR
                    g_state.v_des_on = false; // Rele 4: Ventilador deshumidificador OFF
                    g_state.hum_on   = true;  // Rele 5: Atomizadores ultrasónicos ON
                } else {
                    // Dentro de la banda muerta
                    g_state.v_des_on = false;
                    g_state.hum_on   = false;
                }
            } else {
                // Control de humedad no activo
                g_state.v_des_on = false;
                g_state.hum_on   = false;
            }

            // ------------------------------------------------------------------
            // 3. SEGURIDAD SUPREMA: APLICACIÓN INCONDICIONAL
            // ------------------------------------------------------------------
            if (g_state.peltier_overheat_cutoff) {
                g_state.pel_on = false; // Celda peltier forzada a apagado
                g_state.dis_on = true;  // Refrigeración activa para salvar la celda
            }

            // Actualizar salidas físicas a los relés
            apply_relay_states(&g_state);

            xSemaphoreGive(g_state_mutex);
        }

        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

// ==============================================================================
// TAREA 3: ENVÍO DE TRAMAS UART AL RP2040 (Comand.md / Display)
// ==============================================================================

static void display_task(void *pvParameters)
{
    ESP_LOGI(TAG, "Iniciando tarea de visualización (Envío a RP2040 por UART1 a 115200)...");
    char tx_buffer[160];

    while (1) {
        system_state_t snap;
        if (xSemaphoreTake(g_state_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            snap = g_state;
            xSemaphoreGive(g_state_mutex);

            // Formatear trama compatible exactamente con Comand.md y el intérprete del RP2040:
            // T_AMB, H_AMB, T_PROD, T_DIS, DIS, PEL, RAD, V_DES, HUM
            int len = snprintf(tx_buffer, sizeof(tx_buffer),
                "T_AMB=%.1f, H_AMB=%.1f, T_PROD=%.1f, T_DIS=%.1f, DIS=%s, PEL=%s, RAD=%s, V_DES=%s, HUM=%s\r\n",
                snap.t_amb,
                snap.h_amb,
                snap.t_prod,
                snap.t_dis,
                snap.dis_on   ? "ON" : "OFF",
                snap.pel_on   ? "ON" : "OFF",
                snap.rad_on   ? "ON" : "OFF",
                snap.v_des_on ? "ON" : "OFF",
                snap.hum_on   ? "ON" : "OFF"
            );

            if (len > 0) {
                uart_write_bytes(UART_DISPLAY_PORT, tx_buffer, len);
            }
        }

        // Enviar actualización a la pantalla cada 1 segundo
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// ==============================================================================
// PARSER Y COMANDOS DE CONSOLA DE USUARIO (COM17)
// ==============================================================================

static void print_system_status(void)
{
    system_state_t s;
    if (xSemaphoreTake(g_state_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s = g_state;
        xSemaphoreGive(g_state_mutex);

        printf("\r\n+================== ESTADO DEL SISTEMA AMBIENTAL ==================+\r\n");
        printf("| VARIABLES MEDIDAS:\r\n");
        printf("|   - Temp. Ambiente (DHT11) : %5.1f °C  [%s]\r\n", s.t_amb, s.dht_valid ? "OK" : "TIMEOUT");
        printf("|   - Hum. Ambiente  (DHT11) : %5.1f %%   [%s]\r\n", s.h_amb, s.dht_valid ? "OK" : "TIMEOUT");
        printf("|   - Temp. Producto (LM35#2): %5.1f °C  [%s]\r\n", s.t_prod, s.lm35_prod_valid ? "OK" : "ERROR");
        printf("|   - Temp. Disipador(LM35#1): %5.1f °C  [%s]\r\n", s.t_dis, s.lm35_dis_valid ? "OK" : "ERROR");
        printf("+------------------------------------------------------------------+\r\n");
        printf("| CONSIGNAS DE CONTROL:\r\n");
        if (s.temp_control_enabled) {
            printf("|   - Temperatura Objetivo   : %5.1f °C  [CONTROL ACTIVO]\r\n", s.target_temp);
        } else {
            printf("|   - Temperatura Objetivo   : --.- °C  [INACTIVO]\r\n");
        }
        if (s.hum_control_enabled) {
            printf("|   - Humedad Objetivo       : %5.1f %%   [CONTROL ACTIVO]\r\n", s.target_hum);
        } else {
            printf("|   - Humedad Objetivo       : --.- %%   [INACTIVO]\r\n");
        }
        printf("+------------------------------------------------------------------+\r\n");
        printf("| ESTADO DE ACTUADORES (RELÉS):\r\n");
        printf("|   - Relé 1 [DIS]   Refrig. Peltier     : %s\r\n", s.dis_on   ? "ENCENDIDO [ON] " : "APAGADO   [OFF]");
        printf("|   - Relé 2 [PEL]   Celda Peltier       : %s\r\n", s.pel_on   ? "ENCENDIDO [ON] " : "APAGADO   [OFF]");
        printf("|   - Relé 3 [RAD]   Calefactor          : %s\r\n", s.rad_on   ? "ENCENDIDO [ON] " : "APAGADO   [OFF]");
        printf("|   - Relé 4 [V_DES] Ventilador Deshum.  : %s\r\n", s.v_des_on ? "ENCENDIDO [ON] " : "APAGADO   [OFF]");
        printf("|   - Relé 5 [HUM]   Humidificadores     : %s\r\n", s.hum_on   ? "ENCENDIDO [ON] " : "APAGADO   [OFF]");
        printf("+------------------------------------------------------------------+\r\n");
        printf("| SEGURIDAD DISIPADOR PELTIER (Máx 50°C): %s\r\n",
               s.peltier_overheat_cutoff ? "¡¡ALERTA!! SOBRETEMPERATURA (>50°C)" : "NORMAL (SEGURO)");
        printf("+==================================================================+\r\n\r\n");
    }
}

static void print_help(void)
{
    printf("\r\n+----------------------- AYUDA DE COMANDOS ------------------------+\r\n");
    printf("| Ingrese valores de consigna siguiendo estos formatos:            |\r\n");
    printf("|   H:25, T:35  -> Ajusta Humedad a 25%% y Temperatura a 35°C       |\r\n");
    printf("|   T:35, H:25  -> Ajusta Temperatura a 35°C y Humedad a 25%%       |\r\n");
    printf("|   T:28        -> Ajusta solo Temperatura a 28°C                  |\r\n");
    printf("|   H:60        -> Ajusta solo Humedad a 60%%                       |\r\n");
    printf("|   STATUS      -> Muestra el estado completo de sensores y relés   |\r\n");
    printf("|   STOP        -> Apaga todos los actuadores y detiene el control |\r\n");
    printf("|   HELP        -> Muestra este menú                               |\r\n");
    printf("+------------------------------------------------------------------+\r\n\r\n");
}

static void process_user_input_line(char *line)
{
    // Eliminar espacios iniciales y finales
    while (*line == ' ' || *line == '\t') line++;
    int len = strlen(line);
    while (len > 0 && (line[len - 1] == ' ' || line[len - 1] == '\r' || line[len - 1] == '\n' || line[len - 1] == '\t')) {
        line[len - 1] = '\0';
        len--;
    }

    if (len == 0) return;

    // Convertir comando a mayúsculas para comparar palabras clave
    char upper[64];
    int copy_len = len < 63 ? len : 63;
    for (int i = 0; i < copy_len; i++) {
        upper[i] = toupper((unsigned char)line[i]);
    }
    upper[copy_len] = '\0';

    if (strcmp(upper, "STATUS") == 0 || strcmp(upper, "ESTADO") == 0) {
        print_system_status();
        return;
    }
    if (strcmp(upper, "HELP") == 0 || strcmp(upper, "AYUDA") == 0 || strcmp(upper, "?") == 0) {
        print_help();
        return;
    }
    if (strcmp(upper, "STOP") == 0 || strcmp(upper, "PARAR") == 0) {
        if (xSemaphoreTake(g_state_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            g_state.temp_control_enabled = false;
            g_state.hum_control_enabled = false;
            g_state.dis_on = false;
            g_state.pel_on = false;
            g_state.rad_on = false;
            g_state.v_des_on = false;
            g_state.hum_on = false;
            apply_relay_states(&g_state);
            xSemaphoreGive(g_state_mutex);
        }
        printf("\r\n[CONTROL]: Sistema DETENIDO por usuario. Todos los relés apagados.\r\n\r\n");
        return;
    }

    // Parseo de los formatos: H:25, T:35 | T:35, H:25 | T:35 | H:25
    bool found_temp = false;
    bool found_hum = false;
    float new_temp = 0.0f;
    float new_hum = 0.0f;

    const char *p = line;
    while (*p != '\0') {
        if ((*p == 'T' || *p == 't') && *(p + 1) == ':') {
            p += 2;
            while (*p == ' ') p++;
            char *endptr;
            float val = strtof(p, &endptr);
            if (endptr != p) {
                new_temp = val;
                found_temp = true;
                p = endptr;
                continue;
            }
        } else if ((*p == 'H' || *p == 'h') && *(p + 1) == ':') {
            p += 2;
            while (*p == ' ') p++;
            char *endptr;
            float val = strtof(p, &endptr);
            if (endptr != p) {
                new_hum = val;
                found_hum = true;
                p = endptr;
                continue;
            }
        }
        p++;
    }

    if (!found_temp && !found_hum) {
        printf("\r\n[ERROR]: Formato no reconocido: \"%s\".\r\n", line);
        printf("Ejemplo de formato: H:25, T:35  o  T:35  o  H:25 (Escribe 'HELP' para ver opciones)\r\n\r\n");
        return;
    }

    // Validar rangos físicos lógicos
    if (found_temp && (new_temp < -10.0f || new_temp > 60.0f)) {
        printf("\r\n[ADVERTENCIA]: Temperatura objetivo fuera de rango razonable (-10 a 60 °C): %.1f °C. Descartada.\r\n\r\n", new_temp);
        found_temp = false;
    }

    if (found_hum && (new_hum < 5.0f || new_hum > 95.0f)) {
        printf("\r\n[ADVERTENCIA]: Humedad objetivo fuera de rango razonable (5 a 95 %%): %.1f %%. Descartada.\r\n\r\n", new_hum);
        found_hum = false;
    }

    // Aplicar consignas al estado del sistema
    if (found_temp || found_hum) {
        if (xSemaphoreTake(g_state_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (found_temp) {
                g_state.target_temp = new_temp;
                g_state.temp_control_enabled = true;
            }
            if (found_hum) {
                g_state.target_hum = new_hum;
                g_state.hum_control_enabled = true;
            }
            xSemaphoreGive(g_state_mutex);
        }

        printf("\r\n>>> [OK] Consignas actualizadas con éxito:\r\n");
        if (found_temp) {
            printf("    * Temperatura Objetivo: %.1f °C  [CONTROL TEMPERATURA ACTIVADO]\r\n", new_temp);
        }
        if (found_hum) {
            printf("    * Humedad Objetivo    : %.1f %%   [CONTROL HUMEDAD ACTIVADO]\r\n", new_hum);
        }
        printf("\r\n");
    }
}

// ==============================================================================
// TAREA 4: INTERACCIÓN DE USUARIO POR SERIAL (COM17)
// ==============================================================================

static void cli_task(void *pvParameters)
{
    printf("\r\n");
    printf("===============================================================\r\n");
    printf("   SISTEMA DE CONTROL AMBIENTAL ESP32-S3 WROOM N16R8 (FreeRTOS)\r\n");
    printf("===============================================================\r\n");
    printf("Ingrese consignas con formato: H:25, T:35  o  T:35  o  H:25\r\n");
    printf("Comandos disponibles: STATUS, STOP, HELP\r\n");
    printf("Visualización TFT: Tramas automáticas emitidas por UART1 (GP17).\r\n");
    printf("---------------------------------------------------------------\r\n\r\n");

    char line_buf[128];
    int line_idx = 0;
    uint8_t ch = 0;

    while (1) {
        int read_len = uart_read_bytes(UART_CLI_PORT, &ch, 1, pdMS_TO_TICKS(50));
        if (read_len > 0) {
            // Eco en terminal
            uart_write_bytes(UART_CLI_PORT, (const char *)&ch, 1);

            if (ch == '\r' || ch == '\n') {
                uart_write_bytes(UART_CLI_PORT, "\r\n", 2);
                line_buf[line_idx] = '\0';
                if (line_idx > 0) {
                    process_user_input_line(line_buf);
                    line_idx = 0;
                }
            } else if (ch == '\b' || ch == 127) { // Backspace
                if (line_idx > 0) {
                    line_idx--;
                    uart_write_bytes(UART_CLI_PORT, " \b", 2);
                }
            } else if (line_idx < sizeof(line_buf) - 1) {
                line_buf[line_idx++] = (char)ch;
            }
        }
    }
}

// ==============================================================================
// APP_MAIN
// ==============================================================================

static void mqtts_telemetry_task(void *pvParameters)
{
    char json_buf[384];
    while (1) {
        if (mqtts_is_connected()) {
            system_state_t s;
            xSemaphoreTake(g_state_mutex, portMAX_DELAY);
            s = g_state;
            xSemaphoreGive(g_state_mutex);

            snprintf(json_buf, sizeof(json_buf),
                     "{\"t_amb\":%.2f,\"h_amb\":%.2f,\"t_dis\":%.2f,\"t_prod\":%.2f,"
                     "\"dht_ok\":%s,\"dis_ok\":%s,\"prod_ok\":%s,"
                     "\"target_temp\":%.2f,\"temp_ctrl\":%s,"
                     "\"target_hum\":%.2f,\"hum_ctrl\":%s,"
                     "\"relays\":{\"dis\":%s,\"pel\":%s,\"rad\":%s,\"v_des\":%s,\"hum\":%s},"
                     "\"overheat\":%s}",
                     s.t_amb, s.h_amb, s.t_dis, s.t_prod,
                     s.dht_valid ? "true" : "false",
                     s.lm35_dis_valid ? "true" : "false",
                     s.lm35_prod_valid ? "true" : "false",
                     s.target_temp, s.temp_control_enabled ? "true" : "false",
                     s.target_hum, s.hum_control_enabled ? "true" : "false",
                     s.dis_on ? "true" : "false",
                     s.pel_on ? "true" : "false",
                     s.rad_on ? "true" : "false",
                     s.v_des_on ? "true" : "false",
                     s.hum_on ? "true" : "false",
                     s.peltier_overheat_cutoff ? "true" : "false");

            mqtts_publish_telemetry(json_buf);
        }
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
}

void app_main(void)
{
    ESP_LOGI(TAG, "Iniciando Sistema de Control Ambiental ESP32-S3...");

    // 1. Crear mutex de estado
    g_state_mutex = xSemaphoreCreateMutex();
    assert(g_state_mutex != NULL);

    // 2. Inicializar periféricos
    init_relays();
    init_adc_sensors();
    init_uart_ports();

    // 3. Crear tareas FreeRTOS
    // Tarea de lectura periódica de sensores (DHT11, LM35s)
    xTaskCreatePinnedToCore(sensors_task, "sensors_task", 4096, NULL, 5, NULL, 1);

    // Tarea de lazo de control ambiental
    xTaskCreatePinnedToCore(control_task, "control_task", 4096, NULL, 4, NULL, 1);

    // Tarea de transmisión hacia la pantalla RP2040 (UART1)
    xTaskCreatePinnedToCore(display_task, "display_task", 4096, NULL, 3, NULL, 0);

    // Tarea de consola e interacción de usuario (UART0 / COM17)
    xTaskCreatePinnedToCore(cli_task, "cli_task", 4096, NULL, 3, NULL, 0);

    // 4. Iniciar Wi-Fi + Cliente MQTTS (mTLS hacia Raspberry Pi 4) y telemetría
    mqtts_client_start(process_user_input_line);
    xTaskCreatePinnedToCore(mqtts_telemetry_task, "mqtts_telem", 4096, NULL, 3, NULL, 0);

    ESP_LOGI(TAG, "Todas las tareas de FreeRTOS han sido iniciadas exitosamente.");
}