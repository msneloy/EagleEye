#include "lan_stream.h"

#include "device_settings.h"
#include "http_common.h"
#include "mjpeg_stream.h"

#include "esp_http_server.h"
#include "esp_log.h"

#include <atomic>

namespace
{
constexpr char TAG[] = "lan_stream";
httpd_handle_t server = nullptr; // changed only by the console's server task, and at boot
std::atomic<bool> running{false};

bool authorize(httpd_req_t *request)
{
  char password[32];
  device_settings_stream_password(password, sizeof(password));
  return http_authorize(request, STREAM_USER, password);
}

esp_err_t stream_handler(httpd_req_t *request)
{
  return authorize(request) ? mjpeg_stream_live(request, stream_kind_t::lan) : ESP_OK;
}

esp_err_t snapshot_handler(httpd_req_t *request)
{
  return authorize(request) ? http_send_snapshot(request) : ESP_OK;
}
}

esp_err_t lan_stream_set_enabled(bool enabled)
{
  if (enabled == (server != nullptr)) return ESP_OK;
  if (!enabled)
  {
    running.store(false);
    mjpeg_stream_stop_lan();
    const esp_err_t result = httpd_stop(server);
    server = nullptr;
    ESP_LOGI(TAG, "LAN stream port closed");
    return result;
  }

  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = LAN_STREAM_PORT;
  config.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT + 3;
  config.max_open_sockets = MAX_LAN_STREAMS + 2; // streams, plus snapshots
  config.max_uri_handlers = 2;
  config.lru_purge_enable = true;
  esp_err_t result = httpd_start(&server, &config);
  if (result != ESP_OK)
  {
    server = nullptr;
    ESP_LOGE(TAG, "Could not open the LAN stream port: %s", esp_err_to_name(result));
    return result;
  }
  const httpd_uri_t stream = {.uri = "/stream", .method = HTTP_GET, .handler = stream_handler, .user_ctx = nullptr};
  const httpd_uri_t snapshot = {.uri = "/snapshot.jpg", .method = HTTP_GET, .handler = snapshot_handler, .user_ctx = nullptr};
  result = httpd_register_uri_handler(server, &stream);
  if (result == ESP_OK) result = httpd_register_uri_handler(server, &snapshot);
  if (result != ESP_OK)
  {
    httpd_stop(server);
    server = nullptr;
    return result;
  }
  mjpeg_stream_allow_lan();
  running.store(true);
  ESP_LOGW(TAG, "LAN stream open on http port %u (not encrypted)", LAN_STREAM_PORT);
  return ESP_OK;
}

bool lan_stream_is_running() { return running.load(); }
