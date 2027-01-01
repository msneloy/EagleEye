#include "wifi_service.h"

#include <atomic>
#include <cstring>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "lwip/ip4_addr.h"
#include "nvs.h"

namespace
{
constexpr char TAG[] = "wifi";
constexpr EventBits_t CONNECTED_BIT = BIT0;
constexpr TickType_t CONNECT_TIMEOUT = pdMS_TO_TICKS(30000);

EventGroupHandle_t wifi_event_group;
esp_netif_t *station_netif;
esp_netif_t *access_point_netif;
std::atomic_bool connected{false};
std::atomic_bool connection_lost{false};
std::atomic<uint32_t> reconnects{0};
std::atomic<uint32_t> station_ipv4{0};
std::atomic_bool reconnect_enabled{true};
std::atomic_bool setup_ap_active{false};
char active_ssid[32] = {};
char active_password[64] = {};
char configured_ssid[32] = {};
char configured_password[64] = {};

bool peer_in_netif_subnet(esp_netif_t *netif, uint32_t peer_addr)
{
  if (netif == nullptr) return false;
  esp_netif_ip_info_t info = {};
  if (esp_netif_get_ip_info(netif, &info) != ESP_OK || info.ip.addr == 0 || info.netmask.addr == 0)
  {
    return false;
  }
  return (peer_addr & info.netmask.addr) == (info.ip.addr & info.netmask.addr);
}

bool disable_station_wan_route()
{
  if (station_netif == nullptr || access_point_netif == nullptr) return false;

  esp_netif_ip_info_t ip_info = {};
  if (esp_netif_get_ip_info(station_netif, &ip_info) != ESP_OK ||
      ip_info.ip.addr == 0 || ip_info.netmask.addr == 0)
  {
    ESP_LOGE(TAG, "Station has no usable IPv4 configuration");
    return false;
  }

  // Keep DHCP active so the router continues to renew and list this client.
  // The inactive setup-AP interface is the default route sink; on-subnet
  // traffic still uses the station interface's connected route.
  const esp_err_t route_result = esp_netif_set_default_netif(access_point_netif);
  if (route_result != ESP_OK)
  {
    ESP_LOGE(TAG, "Could not block the station's WAN route: %s", esp_err_to_name(route_result));
    return false;
  }

  ESP_LOGI(TAG, "DHCP remains active; default WAN route is blocked; local subnet access remains available");
  return true;
}

void wifi_event_handler(void *, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
  if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED)
  {
    const auto *event = static_cast<wifi_event_sta_disconnected_t *>(event_data);
    // Every failed attempt ends up here too; only the first one lost a connection.
    if (connected.exchange(false)) connection_lost.store(true);
    station_ipv4.store(0);
    xEventGroupClearBits(wifi_event_group, CONNECTED_BIT);
    const bool should_reconnect = reconnect_enabled.load();
    ESP_LOGW(TAG, "Station disconnected (reason %d)%s",
             event->reason,
             should_reconnect ? "; reconnecting" : "");
    if (should_reconnect)
    {
      const esp_err_t dhcp_result = esp_netif_dhcpc_start(station_netif);
      if (dhcp_result != ESP_OK && dhcp_result != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED)
      {
        ESP_LOGE(TAG, "Could not restart DHCP client for local reconnection: %s",
                 esp_err_to_name(dhcp_result));
      }
      const esp_err_t result = esp_wifi_connect();
      if (result != ESP_OK)
      {
        ESP_LOGE(TAG, "Reconnect request failed: %s", esp_err_to_name(result));
      }
    }
  }
  else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP)
  {
    const auto *event = static_cast<ip_event_got_ip_t *>(event_data);
    if (!disable_station_wan_route())
    {
      connected.store(false);
      reconnect_enabled.store(false);
      ESP_LOGE(TAG, "Disconnecting station because WAN isolation could not be enforced");
      esp_wifi_disconnect();
      return;
    }
    connected.store(true);
    if (connection_lost.exchange(false)) reconnects.fetch_add(1);
    station_ipv4.store(event->ip_info.ip.addr);
    xEventGroupSetBits(wifi_event_group, CONNECTED_BIT);
    ESP_LOGI(TAG, "Connected; IP address: " IPSTR, IP2STR(&event->ip_info.ip));
    if (setup_ap_active.exchange(false))
    {
      const esp_err_t mode_result = esp_wifi_set_mode(WIFI_MODE_STA);
      ESP_LOGI(TAG, "Setup AP %s after station connection",
               mode_result == ESP_OK ? "stopped" : "could not be stopped");
    }
  }
}

esp_err_t copy_wifi_text(uint8_t *destination,
                         size_t destination_size,
                         const char *source,
                         bool allow_empty)
{
  if (source == nullptr)
  {
    return ESP_ERR_INVALID_ARG;
  }

  const size_t length = strnlen(source, destination_size);
  if (length >= destination_size || (!allow_empty && length == 0))
  {
    return ESP_ERR_INVALID_SIZE;
  }

  memcpy(destination, source, length + 1);
  return ESP_OK;
}
}

esp_err_t wifi_service_start(const char *ssid,
                             const char *password,
                             const char *fallback_ssid,
                             const char *fallback_password,
                             const char *hostname)
{
  if (ssid == nullptr || password == nullptr || fallback_ssid == nullptr ||
      fallback_password == nullptr || hostname == nullptr)
  {
    return ESP_ERR_INVALID_ARG;
  }

  if (copy_wifi_text(reinterpret_cast<uint8_t *>(active_ssid), sizeof(active_ssid), ssid, false) != ESP_OK ||
      copy_wifi_text(reinterpret_cast<uint8_t *>(active_password), sizeof(active_password), password, true) != ESP_OK)
  {
    return ESP_ERR_INVALID_ARG;
  }
  memcpy(configured_ssid, active_ssid, sizeof(configured_ssid));
  memcpy(configured_password, active_password, sizeof(configured_password));
  bool stored_credentials_loaded = false;
  nvs_handle_t credentials_storage;
  if (nvs_open("eagle_wifi", NVS_READONLY, &credentials_storage) == ESP_OK)
  {
    size_t ssid_size = sizeof(active_ssid);
    size_t password_size = sizeof(active_password);
    const esp_err_t ssid_result = nvs_get_str(credentials_storage, "ssid", active_ssid, &ssid_size);
    const esp_err_t password_result = nvs_get_str(credentials_storage, "pass", active_password, &password_size);
    nvs_close(credentials_storage);
    stored_credentials_loaded = ssid_result == ESP_OK && password_result == ESP_OK && active_ssid[0] != '\0';
    if (!stored_credentials_loaded)
    {
      memcpy(active_ssid, configured_ssid, sizeof(active_ssid));
      memcpy(active_password, configured_password, sizeof(active_password));
    }
  }
  const bool stored_credentials_override = stored_credentials_loaded &&
      (strcmp(active_ssid, configured_ssid) != 0 || strcmp(active_password, configured_password) != 0);
  ESP_LOGI(TAG, "Using %s Wi-Fi credentials",
           stored_credentials_loaded ? "saved" : "firmware-configured");

  wifi_event_group = xEventGroupCreate();
  if (wifi_event_group == nullptr)
  {
    ESP_LOGE(TAG, "Could not create Wi-Fi event group");
    return ESP_ERR_NO_MEM;
  }

  esp_err_t result = esp_netif_init();
  if (result != ESP_OK && result != ESP_ERR_INVALID_STATE)
  {
    return result;
  }

  result = esp_event_loop_create_default();
  if (result != ESP_OK && result != ESP_ERR_INVALID_STATE)
  {
    return result;
  }

  station_netif = esp_netif_create_default_wifi_sta();
  if (station_netif == nullptr)
  {
    ESP_LOGE(TAG, "Could not create station network interface");
    return ESP_FAIL;
  }

  access_point_netif = esp_netif_create_default_wifi_ap();
  if (access_point_netif == nullptr)
  {
    ESP_LOGE(TAG, "Could not create the inactive WAN route sink");
    return ESP_FAIL;
  }

  result = esp_netif_set_default_netif(access_point_netif);
  if (result != ESP_OK)
  {
    ESP_LOGE(TAG, "Could not set the WAN route sink: %s", esp_err_to_name(result));
    return result;
  }

  result = esp_netif_set_hostname(station_netif, hostname);
  if (result != ESP_OK)
  {
    return result;
  }

  const wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
  result = esp_wifi_init(&init_config);
  if (result != ESP_OK)
  {
    return result;
  }

  result = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, nullptr);
  if (result != ESP_OK)
  {
    return result;
  }
  result = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, nullptr);
  if (result != ESP_OK)
  {
    return result;
  }

  wifi_config_t station_config = {};
  result = copy_wifi_text(station_config.sta.ssid, sizeof(station_config.sta.ssid), active_ssid, false);
  if (result != ESP_OK)
  {
    ESP_LOGE(TAG, "Home Wi-Fi SSID is invalid or too long");
    return result;
  }
  result = copy_wifi_text(station_config.sta.password, sizeof(station_config.sta.password), active_password, true);
  if (result != ESP_OK)
  {
    ESP_LOGE(TAG, "Home Wi-Fi password is too long");
    return result;
  }
  station_config.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
  station_config.sta.pmf_cfg.capable = true;
  station_config.sta.pmf_cfg.required = false;

  result = esp_wifi_set_mode(WIFI_MODE_STA);
  if (result != ESP_OK)
  {
    return result;
  }
  result = esp_wifi_set_config(WIFI_IF_STA, &station_config);
  if (result != ESP_OK)
  {
    return result;
  }
  result = esp_wifi_start();
  if (result != ESP_OK)
  {
    return result;
  }
  result = esp_wifi_connect();
  if (result != ESP_OK)
  {
    return result;
  }

  // The default power-save mode lets the radio sleep between beacons, which
  // added about 200 ms to every round trip. This camera is on mains power.
  result = esp_wifi_set_ps(WIFI_PS_NONE);
  if (result != ESP_OK) ESP_LOGW(TAG, "Could not disable Wi-Fi power save: %s", esp_err_to_name(result));

  ESP_LOGI(TAG, "Connecting to configured Wi-Fi network");
  const EventBits_t bits = xEventGroupWaitBits(wifi_event_group,
                                                CONNECTED_BIT,
                                                pdFALSE,
                                                pdTRUE,
                                                CONNECT_TIMEOUT);
  if ((bits & CONNECTED_BIT) != 0)
  {
    return ESP_OK;
  }

  if (stored_credentials_override)
  {
    ESP_LOGW(TAG, "Saved Wi-Fi credentials failed; retrying firmware-configured credentials");
    reconnect_enabled.store(false);
    result = esp_wifi_stop();
    if (result != ESP_OK)
    {
      return result;
    }
    connected.store(false);
    station_ipv4.store(0);
    xEventGroupClearBits(wifi_event_group, CONNECTED_BIT);
    memcpy(active_ssid, configured_ssid, sizeof(active_ssid));
    memcpy(active_password, configured_password, sizeof(active_password));
    wifi_config_t configured_station = {};
    result = copy_wifi_text(configured_station.sta.ssid,
                            sizeof(configured_station.sta.ssid), active_ssid, false);
    if (result != ESP_OK) return result;
    result = copy_wifi_text(configured_station.sta.password,
                            sizeof(configured_station.sta.password), active_password, true);
    if (result != ESP_OK) return result;
    configured_station.sta.threshold.authmode = WIFI_AUTH_WPA2_PSK;
    configured_station.sta.pmf_cfg.capable = true;
    configured_station.sta.pmf_cfg.required = false;
    result = esp_wifi_set_mode(WIFI_MODE_STA);
    if (result != ESP_OK) return result;
    result = esp_wifi_set_config(WIFI_IF_STA, &configured_station);
    if (result != ESP_OK) return result;
    reconnect_enabled.store(true);
    result = esp_wifi_start();
    if (result != ESP_OK) return result;
    result = esp_wifi_connect();
    if (result != ESP_OK) return result;

    const EventBits_t retry_bits = xEventGroupWaitBits(wifi_event_group,
                                                        CONNECTED_BIT,
                                                        pdFALSE,
                                                        pdTRUE,
                                                        CONNECT_TIMEOUT);
    if ((retry_bits & CONNECTED_BIT) != 0)
    {
      ESP_LOGI(TAG, "Firmware-configured credentials connected; replacing stale saved credentials");
      wifi_service_save_credentials(configured_ssid, configured_password);
      return ESP_OK;
    }
  }

  ESP_LOGW(TAG, "Station connection timed out; enabling setup access point");
  if (access_point_netif == nullptr)
  {
    ESP_LOGE(TAG, "Could not create fallback access-point interface");
    return ESP_FAIL;
  }

  result = esp_netif_set_hostname(access_point_netif, hostname);
  if (result != ESP_OK)
  {
    return result;
  }

  wifi_config_t access_point_config = {};
  result = copy_wifi_text(access_point_config.ap.ssid,
                          sizeof(access_point_config.ap.ssid),
                          fallback_ssid,
                          false);
  if (result != ESP_OK)
  {
    ESP_LOGE(TAG, "Fallback access-point SSID is invalid or too long");
    return result;
  }
  result = copy_wifi_text(access_point_config.ap.password,
                          sizeof(access_point_config.ap.password),
                          fallback_password,
                          false);
  if (result != ESP_OK)
  {
    ESP_LOGE(TAG, "Fallback access-point password is too long");
    return result;
  }
  if (strlen(fallback_password) < 8)
  {
    ESP_LOGE(TAG, "Fallback access-point password must be 8-63 characters");
    return ESP_ERR_INVALID_ARG;
  }
  access_point_config.ap.ssid_len = strlen(fallback_ssid);
  access_point_config.ap.channel = 1;
  access_point_config.ap.max_connection = 4;
  access_point_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
  access_point_config.ap.pmf_cfg.required = false;

  reconnect_enabled.store(false);
  result = esp_wifi_stop();
  if (result != ESP_OK)
  {
    return result;
  }
  result = esp_wifi_set_mode(WIFI_MODE_APSTA);
  if (result != ESP_OK)
  {
    return result;
  }
  result = esp_wifi_set_config(WIFI_IF_AP, &access_point_config);
  if (result != ESP_OK)
  {
    return result;
  }
  setup_ap_active.store(true);
  result = esp_wifi_start();
  if (result != ESP_OK)
  {
    return result;
  }
  reconnect_enabled.store(true);
  result = esp_wifi_connect();
  if (result != ESP_OK)
  {
    return result;
  }

  esp_netif_ip_info_t ip_info = {};
  result = esp_netif_get_ip_info(access_point_netif, &ip_info);
  if (result == ESP_OK)
  {
    ESP_LOGI(TAG, "Setup access point '%s' available at " IPSTR,
             fallback_ssid,
             IP2STR(&ip_info.ip));
  }
  return result;
}

bool wifi_service_is_connected()
{
  return connected.load();
}

uint32_t wifi_service_reconnects() { return reconnects.load(); }

bool wifi_service_is_local_peer(uint32_t ipv4_network_order)
{
  if (connected.load() && peer_in_netif_subnet(station_netif, ipv4_network_order)) return true;
  return setup_ap_active.load() && peer_in_netif_subnet(access_point_netif, ipv4_network_order);
}

const char *wifi_service_get_password()
{
  return active_password;
}

uint32_t wifi_service_get_local_ipv4()
{
  if (connected.load())
  {
    const uint32_t cached_ip = station_ipv4.load();
    if (cached_ip != 0) return cached_ip;

    // Keep the address delivered by DHCP as a fallback if the netif's
    // runtime IP state is temporarily unavailable after WAN isolation.
    esp_netif_ip_info_t station_info = {};
    if (station_netif != nullptr && esp_netif_get_ip_info(station_netif, &station_info) == ESP_OK &&
        station_info.ip.addr != 0)
    {
      station_ipv4.store(station_info.ip.addr);
      return station_info.ip.addr;
    }
  }

  esp_netif_ip_info_t info = {};
  esp_netif_t *netif = setup_ap_active.load() ? access_point_netif : nullptr;
  if (netif == nullptr || esp_netif_get_ip_info(netif, &info) != ESP_OK) return 0;
  return info.ip.addr;
}

esp_err_t wifi_service_save_credentials(const char *ssid, const char *password)
{
  uint8_t new_ssid[32] = {};
  uint8_t new_password[64] = {};
  esp_err_t result = copy_wifi_text(new_ssid, sizeof(new_ssid), ssid, false);
  if (result != ESP_OK) return result;
  result = copy_wifi_text(new_password, sizeof(new_password), password, false);
  if (result != ESP_OK || strlen(password) < 8) return ESP_ERR_INVALID_ARG;

  nvs_handle_t storage;
  result = nvs_open("eagle_wifi", NVS_READWRITE, &storage);
  if (result != ESP_OK) return result;
  result = nvs_set_str(storage, "ssid", reinterpret_cast<const char *>(new_ssid));
  if (result == ESP_OK) result = nvs_set_str(storage, "pass", reinterpret_cast<const char *>(new_password));
  if (result == ESP_OK) result = nvs_commit(storage);
  nvs_close(storage);
  if (result == ESP_OK)
  {
    memcpy(active_ssid, new_ssid, sizeof(active_ssid));
    memcpy(active_password, new_password, sizeof(active_password));
  }
  memset(new_password, 0, sizeof(new_password));
  return result;
}
