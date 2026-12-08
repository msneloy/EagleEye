#ifndef NET_LOGGING_H
#define NET_LOGGING_H

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize network logging to send ESP_LOG output via UDP
 * 
 * @param target_ip   Target IP address (e.g., "192.168.1.100")
 * @param target_port Target UDP port (e.g., 514 for syslog)
 * @return esp_err_t  ESP_OK on success
 */
esp_err_t net_logging_init(const char *target_ip, uint16_t target_port);

/**
 * @brief Stop network logging
 */
void net_logging_deinit(void);

/**
 * @brief Check if network logging is active
 * @return true if active
 */
bool net_logging_is_active(void);

/**
 * @brief Get recent log entries for web UI
 * @param buffer Output buffer to fill with logs
 * @param buffer_size Size of output buffer
 * @return Number of bytes written
 */
size_t net_logging_get_recent(char *buffer, size_t buffer_size);

/**
 * @brief Get recent log entries as JSON array for web UI
 * @param buffer Output buffer to fill with JSON
 * @param buffer_size Size of output buffer
 * @return Number of bytes written
 */
size_t net_logging_get_recent_json(char *buffer, size_t buffer_size);

#ifdef __cplusplus
}
#endif

#endif // NET_LOGGING_H