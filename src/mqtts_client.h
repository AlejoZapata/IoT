#ifndef MQTTS_CLIENT_H
#define MQTTS_CLIENT_H

#include <stdbool.h>

typedef void (*mqtts_cmd_callback_t)(char *cmd);

/**
 * @brief Initializes NVS, Wi-Fi (STA), and MQTTS client with mTLS.
 *
 * @param cmd_cb Callback invoked when a command arrives on the command topic.
 */
void mqtts_client_start(mqtts_cmd_callback_t cmd_cb);

/**
 * @brief Publishes a JSON telemetry string to the telemetry topic if connected.
 *
 * @param json_payload Null-terminated JSON string.
 * @return true if queued/published, false otherwise.
 */
bool mqtts_publish_telemetry(const char *json_payload);

/**
 * @brief Returns true if MQTTS client is currently connected to the broker.
 */
bool mqtts_is_connected(void);

#endif // MQTTS_CLIENT_H

