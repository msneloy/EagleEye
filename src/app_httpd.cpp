#include "app_httpd.h"

#include <atomic>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <memory>
#include <sys/time.h>

#include "camera_service.h"
#include "dashboard_html.h"
#include "device_settings.h"
#include "frame_hub.h"
#include "health.h"
#include "http_common.h"
#include "http_request.h"
#include "https_server.h"
#include "json_writer.h"
#include "lan_stream.h"
#include "mjpeg_stream.h"
#include "mqtt_service.h"
#include "net_logging.h"
#include "sd_recording.h"
#include "tls_identity.h"
#include "tls_memory.h"
#include "wifi_service.h"

#include "esp_app_desc.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/ip4_addr.h"
#include "lwip/sockets.h"

namespace
{
constexpr char TAG[] = "httpd";
constexpr char CONSOLE_USER[] = "admin";
constexpr size_t STATS_CAPACITY = 3072;
constexpr size_t METRICS_CAPACITY = 8192;
constexpr size_t MQTT_FORM_CAPACITY = 8192; // a CA certificate, percent-encoded, plus the rest
constexpr size_t CLIP_PAGE = 24;
constexpr size_t LOG_CAPACITY = 8192;
constexpr time_t UPLOAD_STALL_S = 20;
constexpr time_t EARLIEST_CLOCK = 1767225600; // 2026-01-01: before this the clock was never set
const char *web_password = nullptr;
char stream_token[33] = {};

using heap_text = std::unique_ptr<char, decltype(&free)>;

heap_text allocate_text(size_t capacity)
{
  return heap_text(static_cast<char *>(heap_caps_malloc(capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)), free);
}

std::atomic<bool> used{false};

bool authorize(httpd_req_t *request)
{
  if (!http_authorize(request, CONSOLE_USER, web_password)) return false;
  used.store(true);
  return true;
}

// For requests that change something: also refuse those another web site makes
// the user's browser send.
bool authorize_change(httpd_req_t *request)
{
  if (!authorize(request)) return false;
  char site[24] = {};
  const esp_err_t found = httpd_req_get_hdr_value_str(request, "Sec-Fetch-Site", site, sizeof(site));
  if (found == ESP_ERR_NOT_FOUND || (found == ESP_OK && fetch_site_allowed(site))) return true;
  httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Cross-site request refused");
  return false;
}

// <img> tags cannot send an Authorization header of their own, so video uses a
// random token that only an authorized /stats reply contains.
bool authorize_video(httpd_req_t *request)
{
  if (!http_require_local(request)) return false;
  char query[96] = {};
  char token[40] = {};
  if (httpd_req_get_url_query_str(request, query, sizeof(query)) == ESP_OK &&
      form_value(query, "token", token, sizeof(token)) && secure_equals(token, stream_token)) return true;
  httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Valid video session token required");
  return false;
}

esp_err_t bad_request(httpd_req_t *request, const char *reason)
{
  return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, reason);
}

esp_err_t send_json(httpd_req_t *request, const char *text, const JsonWriter &json)
{
  if (!json.ok()) return httpd_resp_send_500(request);
  httpd_resp_set_type(request, "application/json");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_send(request, text, json.length());
}

// Reads a small form body. False (with the reply already sent) if it is empty,
// too long or cut off.
bool read_form(httpd_req_t *request, char *body, size_t capacity)
{
  if (request->content_len == 0 || request->content_len >= capacity)
  {
    bad_request(request, "Form is empty or too long");
    return false;
  }
  size_t received_total = 0;
  while (received_total < request->content_len)
  {
    const int received = httpd_req_recv(request, body + received_total, request->content_len - received_total);
    if (received <= 0)
    {
      bad_request(request, "Form was interrupted");
      return false;
    }
    received_total += static_cast<size_t>(received);
  }
  body[received_total] = '\0';
  return true;
}

void format_ip(uint32_t address, char (&text)[16])
{
  ip4_addr_t ip = {};
  ip.addr = address;
  snprintf(text, sizeof(text), IPSTR, IP2STR(&ip));
}

esp_err_t index_handler(httpd_req_t *request)
{
  if (!authorize(request)) return ESP_OK;
  httpd_resp_set_type(request, "text/html; charset=utf-8");
  httpd_resp_set_hdr(request, "Content-Encoding", "gzip");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  httpd_resp_set_hdr(request, "Content-Security-Policy",
                     "default-src 'none'; img-src 'self' data:; style-src 'unsafe-inline'; "
                     "script-src 'unsafe-inline'; connect-src 'self'; frame-ancestors 'none'");
  return httpd_resp_send(request, reinterpret_cast<const char *>(DASHBOARD_HTML_GZ), sizeof(DASHBOARD_HTML_GZ));
}

void write_camera(JsonWriter &json)
{
  const bool ready = camera_service_is_ready();
  const frame_hub_status_t hub = frame_hub_get_status();
  const int quality = camera_service_get_jpeg_quality();
  json.boolean("camera_ready", ready)
      .integer("width", hub.width)
      .integer("height", hub.height)
      .optional("jpeg_quality", quality >= 0, quality)
      .optional("frame_interval", hub.interval_ms > 0, hub.interval_ms)
      .integer("last_frame_bytes", hub.last_bytes)
      .integer("captured", hub.captured)
      .integer("error_count", hub.errors)
      .integer("dropped", hub.dropped)
      .integer("frames", static_cast<int64_t>(mjpeg_stream_total_frames()))
      .integer("jpeg_bytes", static_cast<int64_t>(mjpeg_stream_total_bytes()));
}

void write_memory(JsonWriter &json)
{
  constexpr uint32_t INTERNAL = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
  constexpr uint32_t PSRAM = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
  json.integer("internal_free", heap_caps_get_free_size(INTERNAL))
      .integer("internal_total", heap_caps_get_total_size(INTERNAL))
      .integer("internal_min", heap_caps_get_minimum_free_size(INTERNAL))
      .integer("largest_internal", heap_caps_get_largest_free_block(INTERNAL))
      .integer("psram_free", heap_caps_get_free_size(PSRAM))
      .integer("psram_total", heap_caps_get_total_size(PSRAM))
      .integer("psram_min", heap_caps_get_minimum_free_size(PSRAM))
      .integer("largest_psram", heap_caps_get_largest_free_block(PSRAM));
}

void write_network(JsonWriter &json)
{
  wifi_ap_record_t ap = {};
  const bool connected = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
  const uint32_t address = wifi_service_get_local_ipv4();
  char ip[16];
  format_ip(address, ip);
  json.boolean("wifi_connected", connected)
      .optional("rssi_dbm", connected, ap.rssi)
      .optional("wifi_channel", connected, ap.primary)
      .string("wifi_ip", address == 0 ? nullptr : ip);
}

void write_storage(JsonWriter &json)
{
  const sd_recording_status_t sd = sd_recording_get_status();
  json.boolean("sd_mounted", sd.mounted)
      .boolean("sd_recording", sd.recording)
      .boolean("sd_failing", sd.failing)
      .integer("sd_total", static_cast<int64_t>(sd.total_bytes))
      .integer("sd_free", static_cast<int64_t>(sd.free_bytes))
      .integer("sd_clips", sd.clips)
      .string("sd_model", sd.model)
      .integer("sd_write_bps", sd.write_bytes_per_second)
      .integer("sd_latest", sd.latest_sequence)
      .integer("sd_oldest", sd.oldest_sequence)
      .integer("sd_current", sd.current_sequence)
      .integer("sd_current_s", sd.current_seconds)
      .integer("sd_current_frames", sd.current_frames)
      .optional("sd_oldest_time", sd.oldest_time != 0, sd.oldest_time)
      .optional("sd_latest_time", sd.latest_time != 0, sd.latest_time);
}

void write_streams(JsonWriter &json)
{
  static constexpr const char *KINDS[] = {"console", "lan", "playback"};
  json.boolean("lan_stream", lan_stream_is_running()).integer("lan_max", MAX_LAN_STREAMS);
  json.begin_array("clients");
  stream_client_t clients[MAX_STREAMS];
  const size_t count = mjpeg_stream_clients(clients);
  for (size_t i = 0; i < count; ++i)
  {
    char ip[16];
    format_ip(clients[i].ipv4, ip);
    json.begin_object()
        .string("kind", KINDS[static_cast<size_t>(clients[i].kind)])
        .string("ip", ip)
        .integer("s", clients[i].seconds)
        .integer("frames", clients[i].frames)
        .integer("fps_x10", clients[i].fps_x10)
        .integer("latency_ms", clients[i].latency_ms)
        .end_object();
  }
  json.end_array();
}

esp_err_t stats_handler(httpd_req_t *request)
{
  if (!authorize(request)) return ESP_OK;
  heap_text text = allocate_text(STATS_CAPACITY);
  if (text == nullptr) return httpd_resp_send_500(request);
  static CpuSampler sampler; // only the server task gets here
  uint32_t cpu[device_health_t::CORES];
  const bool cpu_known = sampler.sample(cpu);
  uint32_t flash_size = 0;
  const bool flash_known = esp_flash_get_size(nullptr, &flash_size) == ESP_OK;
  const time_t now = time(nullptr);

  JsonWriter json(text.get(), STATS_CAPACITY);
  json.begin_object()
      .integer("uptime_s", esp_timer_get_time() / 1000000)
      .string("version", esp_app_get_description()->version)
      .string("partition", esp_ota_get_running_partition()->label)
      .optional("clock", now >= EARLIEST_CLOCK, now)
      .optional("cpu_percent", cpu_known, (cpu[0] + cpu[1]) / 2)
      .optional("cpu_core0_percent", cpu_known, cpu[0])
      .optional("cpu_core1_percent", cpu_known, cpu[1])
      .integer("temp_c", health_chip_temperature())
      .optional("flash_size", flash_known, flash_size);
  write_network(json);
  write_camera(json);
  write_memory(json);
  write_storage(json);
  write_streams(json);
  json.string("mqtt", mqtt_service_state()).string("mqtt_error", mqtt_service_error());
  json.string("stream_token", stream_token).end_object();
  return send_json(request, text.get(), json);
}

esp_err_t metrics_handler(httpd_req_t *request)
{
  if (!authorize(request)) return ESP_OK;
  if (!device_settings_get().metrics)
    return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "Prometheus metrics are switched off");
  heap_text text = allocate_text(METRICS_CAPACITY);
  if (text == nullptr) return httpd_resp_send_500(request);
  MetricsWriter metrics(text.get(), METRICS_CAPACITY);
  write_health_metrics(metrics, health_read());
  if (!metrics.ok()) return httpd_resp_send_500(request);
  httpd_resp_set_type(request, "text/plain; version=0.0.4");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_send(request, text.get(), metrics.length());
}

// For programs that have to trust this camera, such as Prometheus.
esp_err_t certificate_handler(httpd_req_t *request)
{
  if (!authorize(request)) return ESP_OK;
  httpd_resp_set_type(request, "application/x-pem-file");
  httpd_resp_set_hdr(request, "Content-Disposition", "attachment; filename=\"eagleeye.pem\"");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  return httpd_resp_sendstr(request, tls_identity_certificate());
}

esp_err_t logs_handler(httpd_req_t *request)
{
  if (!authorize(request)) return ESP_OK;
  heap_text text = allocate_text(LOG_CAPACITY);
  const size_t length = text == nullptr ? 0 : net_logging_get_recent_json(text.get(), LOG_CAPACITY);
  if (length == 0) return httpd_resp_send_500(request);
  httpd_resp_set_type(request, "application/json");
  return httpd_resp_send(request, text.get(), length);
}

esp_err_t logs_text_handler(httpd_req_t *request)
{
  if (!authorize(request)) return ESP_OK;
  heap_text text = allocate_text(LOG_CAPACITY);
  const size_t length = text == nullptr ? 0 : net_logging_get_recent(text.get(), LOG_CAPACITY);
  if (length == 0) return httpd_resp_send_500(request);
  httpd_resp_set_type(request, "text/plain");
  return httpd_resp_send(request, text.get(), length);
}

esp_err_t snapshot_handler(httpd_req_t *request)
{
  return authorize(request) ? http_send_snapshot(request) : ESP_OK;
}

esp_err_t format_handler(httpd_req_t *request)
{
  if (!authorize_change(request)) return ESP_OK;
  const esp_err_t result = sd_recording_format();
  if (result != ESP_OK)
  {
    httpd_resp_set_status(request, "503 Service Unavailable");
    return httpd_resp_sendstr(request, esp_err_to_name(result));
  }
  httpd_resp_set_type(request, "application/json");
  return httpd_resp_sendstr(request, "{\"formatted\":true}");
}

esp_err_t ota_status_handler(httpd_req_t *request)
{
  if (!authorize(request)) return ESP_OK;
  const esp_partition_t *running = esp_ota_get_running_partition();
  const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  const esp_err_t state_result = running == nullptr ? ESP_ERR_NOT_FOUND : esp_ota_get_state_partition(running, &state);
  esp_app_desc_t other = {};
  const bool other_known = next != nullptr && esp_ota_get_partition_description(next, &other) == ESP_OK;

  char text[640];
  JsonWriter json(text, sizeof(text));
  json.begin_object()
      .string("running_partition", running ? running->label : "none")
      .integer("running_offset", running ? running->address : 0)
      .integer("running_size", running ? running->size : 0)
      .string("running_version", esp_app_get_description()->version)
      .string("next_partition", next ? next->label : "none")
      .integer("next_offset", next ? next->address : 0)
      .integer("next_size", next ? next->size : 0)
      .string("next_version", other_known ? other.version : nullptr)
      .integer("ota_state", state)
      .string("state_err", state_result == ESP_OK ? "OK" : esp_err_to_name(state_result))
      .boolean("can_rollback", state_result == ESP_OK && state == ESP_OTA_IMG_PENDING_VERIFY)
      .boolean("fallback_ready", esp_ota_check_rollback_is_possible())
      .end_object();
  return send_json(request, text, json);
}

esp_err_t recording_handler(httpd_req_t *request)
{
  if (!authorize_video(request)) return ESP_OK;
  char query[96] = {};
  char text[12] = {};
  uint32_t sequence = 0;
  if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
      !form_value(query, "seq", text, sizeof(text)) || !parse_u32(text, 1, UINT32_MAX, sequence))
    return bad_request(request, "Invalid recording sequence");
  if (!sd_recording_has_clip(sequence))
    return httpd_resp_send_err(request, HTTPD_404_NOT_FOUND, "No such recording");
  return mjpeg_stream_clip(request, sequence);
}

esp_err_t stream_handler(httpd_req_t *request)
{
  return authorize_video(request) ? mjpeg_stream_live(request, stream_kind_t::console) : ESP_OK;
}

// Newest first. ?before=N continues a listing below clip N.
esp_err_t clips_handler(httpd_req_t *request)
{
  if (!authorize(request)) return ESP_OK;
  char query[48] = {};
  char text[12] = {};
  uint32_t before = UINT32_MAX;
  if (httpd_req_get_url_query_str(request, query, sizeof(query)) == ESP_OK &&
      form_value(query, "before", text, sizeof(text)) && !parse_u32(text, 1, UINT32_MAX, before))
    return bad_request(request, "Invalid clip number");
  sd_clip_t clips[CLIP_PAGE];
  size_t count = 0;
  if (!sd_recording_list(before, clips, CLIP_PAGE, count))
    return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "The SD card cannot be read");
  constexpr size_t CAPACITY = 64 + CLIP_PAGE * 64;
  heap_text reply = allocate_text(CAPACITY);
  if (reply == nullptr) return httpd_resp_send_500(request);
  JsonWriter json(reply.get(), CAPACITY);
  json.begin_object().begin_array("clips");
  for (size_t i = 0; i < count; ++i)
  {
    json.begin_object()
        .integer("seq", clips[i].sequence)
        .integer("bytes", clips[i].bytes)
        .optional("time", clips[i].ended != 0, clips[i].ended)
        .end_object();
  }
  json.end_array().boolean("more", count == CLIP_PAGE).end_object();
  return send_json(request, reply.get(), json);
}

esp_err_t settings_get_handler(httpd_req_t *request)
{
  if (!authorize(request)) return ESP_OK;
  const device_settings_t settings = device_settings_get();
  char password[32];
  device_settings_stream_password(password, sizeof(password));
  char text[768];
  JsonWriter json(text, sizeof(text));
  json.begin_object().begin_array("resolutions");
  size_t count = 0;
  const camera_resolution_t *resolutions = camera_service_resolutions(&count);
  for (size_t i = 0; i < count; ++i) json.string(nullptr, resolutions[i].name);
  json.end_array()
      .integer("resolution", settings.resolution)
      .integer("quality", settings.jpeg_quality)
      .integer("quality_min", MIN_JPEG_QUALITY)
      .integer("quality_max", MAX_JPEG_QUALITY)
      .integer("fps", settings.stream_fps)
      .integer("fps_min", MIN_STREAM_FPS)
      .integer("fps_max", MAX_STREAM_FPS)
      .boolean("lan", settings.lan_stream)
      .boolean("metrics", settings.metrics)
      .integer("lan_port", LAN_STREAM_PORT)
      .string("stream_user", STREAM_USER)
      .string("stream_password", password)
      .integer("led", static_cast<int>(settings.led_mode))
      .integer("led_level", settings.led_brightness)
      .end_object();
  memset(password, 0, sizeof(password));
  return send_json(request, text, json);
}

bool has_field(const char *body, const char *key)
{
  const size_t length = strlen(key);
  for (const char *found = strstr(body, key); found != nullptr; found = strstr(found + 1, key))
    if ((found == body || found[-1] == '&') && found[length] == '=') return true;
  return false;
}

// Updates value if key is present. False if it is present but not valid.
bool take_setting(const char *body, const char *key, uint32_t minimum, uint32_t maximum, uint32_t &value)
{
  char text[12];
  if (!form_value(body, key, text, sizeof(text)))
  {
    return !has_field(body, key); // absent is fine; present but undecodable is not
  }
  return parse_u32(text, minimum, maximum, value);
}

esp_err_t settings_post_handler(httpd_req_t *request)
{
  if (!authorize_change(request)) return ESP_OK;
  char body[256];
  if (!read_form(request, body, sizeof(body))) return ESP_OK;
  const device_settings_t before = device_settings_get();
  size_t resolutions = 0;
  camera_service_resolutions(&resolutions);
  uint32_t resolution = before.resolution, quality = before.jpeg_quality, fps = before.stream_fps;
  uint32_t lan = before.lan_stream, led = static_cast<uint32_t>(before.led_mode), level = before.led_brightness;
  uint32_t metrics = before.metrics;
  uint32_t new_password = 0;
  if (!take_setting(body, "resolution", 0, resolutions - 1, resolution) ||
      !take_setting(body, "quality", MIN_JPEG_QUALITY, MAX_JPEG_QUALITY, quality) ||
      !take_setting(body, "fps", MIN_STREAM_FPS, MAX_STREAM_FPS, fps) ||
      !take_setting(body, "lan", 0, 1, lan) || !take_setting(body, "metrics", 0, 1, metrics) ||
      !take_setting(body, "led", 0, 2, led) ||
      !take_setting(body, "led_level", 1, 255, level) || !take_setting(body, "new_password", 0, 1, new_password))
    return bad_request(request, "A setting is out of range");

  device_settings_t after = before;
  after.resolution = static_cast<uint8_t>(resolution);
  after.jpeg_quality = static_cast<uint8_t>(quality);
  after.stream_fps = static_cast<uint8_t>(fps);
  after.lan_stream = lan != 0;
  after.metrics = metrics != 0;
  after.led_mode = static_cast<led_mode_t>(led);
  after.led_brightness = static_cast<uint8_t>(level);
  esp_err_t result = device_settings_save(after);
  if (result == ESP_OK && new_password != 0)
  {
    result = device_settings_new_stream_password();
    // Whoever is connected used the old password.
    if (result == ESP_OK) lan_stream_set_enabled(false);
  }
  const bool camera_changed = after.resolution != before.resolution ||
      after.jpeg_quality != before.jpeg_quality || after.stream_fps != before.stream_fps;
  if (result == ESP_OK && camera_changed)
  {
    frame_hub_apply_settings();
    mjpeg_stream_refresh_rate();
  }
  if (result == ESP_OK) result = lan_stream_set_enabled(after.lan_stream);
  if (result != ESP_OK)
  {
    httpd_resp_set_status(request, "500 Internal Server Error");
    return httpd_resp_sendstr(request, esp_err_to_name(result));
  }
  return settings_get_handler(request);
}

esp_err_t mqtt_get_handler(httpd_req_t *request)
{
  if (!authorize(request)) return ESP_OK;
  mqtt_settings_t settings = mqtt_service_settings();
  const bool have_password = settings.password[0] != '\0';
  memset(settings.password, 0, sizeof(settings.password));
  char text[768];
  JsonWriter json(text, sizeof(text));
  json.begin_object()
      .boolean("enabled", settings.enabled)
      .string("url", settings.url)
      .string("user", settings.user)
      .boolean("password_set", have_password)
      .boolean("ca_set", mqtt_service_has_ca())
      .string("name", settings.name)
      .integer("interval", settings.interval_s)
      .integer("interval_min", MIN_MQTT_INTERVAL_S)
      .integer("interval_max", MAX_MQTT_INTERVAL_S)
      .string("state", mqtt_service_state())
      .string("error", mqtt_service_error())
      .end_object();
  return send_json(request, text, json);
}

// Updates value if key is present. False if it is present but does not fit.
bool take_text(const char *body, const char *key, char *value, size_t capacity)
{
  return !has_field(body, key) || form_value(body, key, value, capacity);
}

// What the form leaves out stays as it is. So the page can send everything
// else without knowing the password.
esp_err_t mqtt_post_handler(httpd_req_t *request)
{
  if (!authorize_change(request)) return ESP_OK;
  heap_text body = allocate_text(MQTT_FORM_CAPACITY);
  heap_text ca = allocate_text(MQTT_CA_CAPACITY);
  if (body == nullptr || ca == nullptr) return httpd_resp_send_500(request);
  if (!read_form(request, body.get(), MQTT_FORM_CAPACITY)) return ESP_OK;
  mqtt_settings_t settings = mqtt_service_settings();
  uint32_t enabled = settings.enabled;
  const bool new_ca = has_field(body.get(), "ca");
  const bool valid = take_setting(body.get(), "enabled", 0, 1, enabled) &&
                     take_setting(body.get(), "interval", MIN_MQTT_INTERVAL_S, MAX_MQTT_INTERVAL_S, settings.interval_s) &&
                     take_text(body.get(), "url", settings.url, sizeof(settings.url)) &&
                     take_text(body.get(), "user", settings.user, sizeof(settings.user)) &&
                     take_text(body.get(), "password", settings.password, sizeof(settings.password)) &&
                     take_text(body.get(), "name", settings.name, sizeof(settings.name)) &&
                     (!new_ca || form_value(body.get(), "ca", ca.get(), MQTT_CA_CAPACITY));
  memset(body.get(), 0, MQTT_FORM_CAPACITY);
  settings.enabled = enabled != 0;
  if (settings.user[0] == '\0') settings.password[0] = '\0'; // no user, no password
  const char *reason = "A setting is too long or out of range";
  const esp_err_t result = valid ? mqtt_service_save(settings, new_ca ? ca.get() : nullptr, reason) : ESP_ERR_INVALID_ARG;
  memset(settings.password, 0, sizeof(settings.password));
  if (result != ESP_OK && reason != nullptr) return bad_request(request, reason);
  if (result != ESP_OK)
  {
    httpd_resp_set_status(request, "500 Internal Server Error");
    return httpd_resp_sendstr(request, esp_err_to_name(result));
  }
  return mqtt_get_handler(request);
}

// The camera cannot reach a time server (its WAN route is blocked), so the
// dashboard hands over the browser's clock. It dates the clips.
esp_err_t time_handler(httpd_req_t *request)
{
  if (!authorize_change(request)) return ESP_OK;
  char body[32];
  char text[12];
  uint32_t epoch = 0;
  if (!read_form(request, body, sizeof(body))) return ESP_OK;
  if (!form_value(body, "epoch", text, sizeof(text)) ||
      !parse_u32(text, static_cast<uint32_t>(EARLIEST_CLOCK), UINT32_MAX, epoch))
    return bad_request(request, "Invalid time");
  const timeval now = {.tv_sec = static_cast<time_t>(epoch), .tv_usec = 0};
  settimeofday(&now, nullptr);
  return httpd_resp_sendstr(request, "OK");
}

// Receives the image into the other OTA slot. On failure, reason says why.
esp_err_t receive_firmware(httpd_req_t *request, const esp_partition_t *partition, const char *&reason)
{
  esp_ota_handle_t handle = 0;
  reason = "Could not begin firmware update";
  esp_err_t result = esp_ota_begin(partition, OTA_WITH_SEQUENTIAL_WRITES, &handle);
  if (result != ESP_OK) return result;
  uint8_t buffer[4096];
  size_t remaining = request->content_len;
  while (remaining > 0)
  {
    const int received = httpd_req_recv(request, reinterpret_cast<char *>(buffer),
                                        remaining < sizeof(buffer) ? remaining : sizeof(buffer));
    reason = "Firmware upload interrupted";
    result = received > 0 ? ESP_OK : ESP_FAIL;
    if (result == ESP_OK)
    {
      reason = "Firmware write failed";
      result = esp_ota_write(handle, buffer, static_cast<size_t>(received));
    }
    if (result != ESP_OK)
    {
      esp_ota_abort(handle);
      return result;
    }
    remaining -= static_cast<size_t>(received);
  }
  reason = "Firmware validation failed";
  result = esp_ota_end(handle);
  return result == ESP_OK ? esp_ota_set_boot_partition(partition) : result;
}

esp_err_t update_handler(httpd_req_t *request)
{
  if (!authorize_change(request)) return ESP_OK;
  const esp_partition_t *partition = esp_ota_get_next_update_partition(nullptr);
  if (partition == nullptr || request->content_len == 0 || request->content_len > partition->size)
    return bad_request(request, "Firmware size is invalid");
  if (app_httpd_update_on_trial())
    return bad_request(request, "The last update is still on trial; try again in a minute");
  // Wi-Fi can stall for longer than the usual 5 seconds. Wait it out instead of
  // giving up on the upload.
  const timeval patience = {.tv_sec = UPLOAD_STALL_S, .tv_usec = 0};
  setsockopt(httpd_req_to_sockfd(request), SOL_SOCKET, SO_RCVTIMEO, &patience, sizeof(patience));
  const char *reason = "Camera did not stop";
  esp_err_t result = frame_hub_suspend();
  if (result == ESP_OK) result = receive_firmware(request, partition, reason);
  if (result != ESP_OK)
  {
    ESP_LOGE(TAG, "%s: %s", reason, esp_err_to_name(result));
    frame_hub_resume();
    bad_request(request, reason);
    return ESP_FAIL; // closes the connection: the rest of the file may still be in it
  }
  httpd_resp_sendstr(request, "Firmware accepted; rebooting");
  vTaskDelay(pdMS_TO_TICKS(500));
  esp_restart();
  return ESP_OK;
}

esp_err_t credentials_handler(httpd_req_t *request)
{
  if (!authorize_change(request)) return ESP_OK;
  char body[256];
  if (!read_form(request, body, sizeof(body))) return ESP_OK;
  char ssid[32] = {};
  char password[64] = {};
  const bool valid = form_value(body, "ssid", ssid, sizeof(ssid)) &&
                     form_value(body, "password", password, sizeof(password));
  memset(body, 0, sizeof(body));
  esp_err_t result = valid ? wifi_service_save_credentials(ssid, password) : ESP_ERR_INVALID_ARG;
  memset(password, 0, sizeof(password));
  if (!valid) return bad_request(request, "SSID or password is invalid");
  if (result == ESP_OK) result = tls_identity_forget();
  if (result != ESP_OK)
  {
    httpd_resp_set_status(request, "400 Bad Request");
    return httpd_resp_sendstr(request, esp_err_to_name(result));
  }
  httpd_resp_sendstr(request, "Credentials saved; restarting");
  vTaskDelay(pdMS_TO_TICKS(500));
  esp_restart();
  return ESP_OK;
}
}

bool app_httpd_was_used() { return used.load(); }

bool app_httpd_update_on_trial()
{
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
         state == ESP_OTA_IMG_PENDING_VERIFY;
}

esp_err_t app_httpd_start(const char *password)
{
  if (password == nullptr || strlen(password) == 0 || strlen(password) > 63)
  {
    ESP_LOGE(TAG, "Web password must be the configured Wi-Fi password (1-63 bytes)");
    return ESP_ERR_INVALID_ARG;
  }
  web_password = password;
  uint8_t token_bytes[sizeof(stream_token) / 2] = {};
  esp_fill_random(token_bytes, sizeof(token_bytes));
  for (size_t i = 0; i < sizeof(token_bytes); ++i)
    snprintf(stream_token + i * 2, sizeof(stream_token) - i * 2, "%02x", token_bytes[i]);

  const unsigned char *certificate = nullptr;
  const unsigned char *private_key = nullptr;
  size_t certificate_length = 0;
  size_t private_key_length = 0;
  ESP_ERROR_CHECK_WITHOUT_ABORT(tls_memory_start()); // without it TLS works, only slower
  esp_err_t result = tls_identity_load(&certificate, &certificate_length, &private_key, &private_key_length);
  if (result != ESP_OK) return result;
  result = mjpeg_stream_init();
  if (result != ESP_OK) return result;

  httpd_config_t web_config = HTTPD_DEFAULT_CONFIG();
  web_config.server_port = 443;
  web_config.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT + 2;
  web_config.max_uri_handlers = 24;
  web_config.max_open_sockets = MAX_CONSOLE_STREAMS + 3;
  web_config.lru_purge_enable = true; // idle keep-alive connections make way for new ones
  web_config.stack_size = 12288;
  httpd_handle_t web_server = nullptr;
  result = https_server_start(&web_server, web_config, certificate, certificate_length, private_key,
                              private_key_length);
  if (result != ESP_OK)
  {
    ESP_LOGE(TAG, "Could not start HTTPS server: %s", esp_err_to_name(result));
    return result;
  }

  const httpd_uri_t web_routes[] = {
      {.uri = "/", .method = HTTP_GET, .handler = index_handler, .user_ctx = nullptr},
      {.uri = "/stats", .method = HTTP_GET, .handler = stats_handler, .user_ctx = nullptr},
      {.uri = "/metrics", .method = HTTP_GET, .handler = metrics_handler, .user_ctx = nullptr},
      {.uri = "/certificate.pem", .method = HTTP_GET, .handler = certificate_handler, .user_ctx = nullptr},
      {.uri = "/capture", .method = HTTP_GET, .handler = snapshot_handler, .user_ctx = nullptr},
      {.uri = "/snapshot.jpg", .method = HTTP_GET, .handler = snapshot_handler, .user_ctx = nullptr},
      {.uri = "/settings", .method = HTTP_GET, .handler = settings_get_handler, .user_ctx = nullptr},
      {.uri = "/settings", .method = HTTP_POST, .handler = settings_post_handler, .user_ctx = nullptr},
      {.uri = "/mqtt", .method = HTTP_GET, .handler = mqtt_get_handler, .user_ctx = nullptr},
      {.uri = "/mqtt", .method = HTTP_POST, .handler = mqtt_post_handler, .user_ctx = nullptr},
      {.uri = "/time", .method = HTTP_POST, .handler = time_handler, .user_ctx = nullptr},
      {.uri = "/clips", .method = HTTP_GET, .handler = clips_handler, .user_ctx = nullptr},
      {.uri = "/format", .method = HTTP_POST, .handler = format_handler, .user_ctx = nullptr},
      {.uri = "/update", .method = HTTP_PUT, .handler = update_handler, .user_ctx = nullptr},
      {.uri = "/credentials", .method = HTTP_POST, .handler = credentials_handler, .user_ctx = nullptr},
      {.uri = "/logs", .method = HTTP_GET, .handler = logs_handler, .user_ctx = nullptr},
      {.uri = "/logs.txt", .method = HTTP_GET, .handler = logs_text_handler, .user_ctx = nullptr},
      {.uri = "/ota-status", .method = HTTP_GET, .handler = ota_status_handler, .user_ctx = nullptr},
      {.uri = "/stream", .method = HTTP_GET, .handler = stream_handler, .user_ctx = nullptr},
      {.uri = "/recording", .method = HTTP_GET, .handler = recording_handler, .user_ctx = nullptr},
  };
  for (const httpd_uri_t &route : web_routes)
  {
    result = httpd_register_uri_handler(web_server, &route);
    if (result != ESP_OK)
    {
      ESP_LOGE(TAG, "Could not register HTTPS route %s: %s", route.uri, esp_err_to_name(result));
      httpd_stop(web_server);
      return result;
    }
  }

  ESP_LOGI(TAG, "HTTPS console, camera stream, and recordings on :443");
  // A closed LAN port must not keep the console, and so OTA, from working.
  if (device_settings_get().lan_stream) lan_stream_set_enabled(true);
  return ESP_OK;
}
