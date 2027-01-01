#pragma once

#include "esp_err.h"

#include <cstdint>

esp_err_t wifi_service_start(const char *ssid,
                             const char *password,
                             const char *fallback_ssid,
                             const char *fallback_password,
                             const char *hostname);
bool wifi_service_is_connected();
// Times the connection came back after it was lost.
uint32_t wifi_service_reconnects();
bool wifi_service_is_local_peer(uint32_t ipv4_network_order);
const char *wifi_service_get_password();
uint32_t wifi_service_get_local_ipv4();
esp_err_t wifi_service_save_credentials(const char *ssid, const char *password);
