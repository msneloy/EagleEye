#include "mjpeg_stream.h"

#include "device_settings.h"
#include "frame_hub.h"
#include "frame_pacer.h"
#include "sd_recording.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#include <atomic>
#include <cstdio>
#include <cstring>

namespace
{
constexpr char TAG[] = "mjpeg";
constexpr char RESPONSE_HEADER[] =
    "HTTP/1.1 200 OK\r\n"
    "Content-Type: multipart/x-mixed-replace;boundary=frame\r\n"
    "Cache-Control: no-store\r\n"
    "Connection: close\r\n\r\n";
constexpr char PART_HEADER[] =
    "--frame\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";
constexpr uint32_t STREAM_STACK = 6144;
constexpr UBaseType_t STREAM_PRIORITY = 4;
constexpr uint32_t FRAME_WAIT_MS = 5000;
constexpr int64_t RATE_WINDOW_US = 2000000;

struct client_t
{
  stream_client_t info; // guarded by mutex
  httpd_req_t *request;
  uint32_t clip_sequence;
  int64_t started_us;
  int64_t window_us;
  uint32_t window_frames;
};

client_t clients[MAX_STREAMS];
SemaphoreHandle_t mutex = nullptr;
std::atomic<bool> lan_allowed{false};
std::atomic<uint32_t> rate_generation{0}; // goes up when the frame-rate setting changes
std::atomic<uint64_t> total_frames{0};
std::atomic<uint64_t> total_bytes{0};

bool send_all(httpd_req_t *request, const char *data, size_t length)
{
  while (length > 0)
  {
    const int sent = httpd_send(request, data, length);
    if (sent <= 0) return false;
    data += sent;
    length -= static_cast<size_t>(sent);
  }
  return true;
}

bool send_picture(client_t &client, const uint8_t *jpeg, size_t length, int64_t captured_us)
{
  char header[80];
  const int header_length = snprintf(header, sizeof(header), PART_HEADER, static_cast<unsigned>(length));
  if (!send_all(client.request, header, static_cast<size_t>(header_length)) ||
      !send_all(client.request, reinterpret_cast<const char *>(jpeg), length) ||
      !send_all(client.request, "\r\n", 2)) return false;

  const int64_t now = esp_timer_get_time();
  total_frames.fetch_add(1);
  total_bytes.fetch_add(length);
  xSemaphoreTake(mutex, portMAX_DELAY);
  ++client.info.frames;
  if (captured_us != 0) client.info.latency_ms = static_cast<uint32_t>((now - captured_us) / 1000);
  ++client.window_frames;
  if (now - client.window_us >= RATE_WINDOW_US)
  {
    client.info.fps_x10 = static_cast<uint32_t>(client.window_frames * 10000000LL / (now - client.window_us));
    client.window_us = now;
    client.window_frames = 0;
  }
  xSemaphoreGive(mutex);
  return true;
}

void run_live(client_t &client)
{
  uint32_t last_sequence = 0;
  uint32_t generation = rate_generation.load();
  FramePacer pacer(device_settings_get().stream_fps);
  while (client.info.kind != stream_kind_t::lan || lan_allowed.load())
  {
    const hub_frame_t *frame = frame_hub_acquire(last_sequence, FRAME_WAIT_MS);
    if (frame == nullptr) return; // camera gone: end the stream so the client reconnects
    if (generation != rate_generation.load())
    {
      generation = rate_generation.load();
      pacer = FramePacer(device_settings_get().stream_fps);
    }
    last_sequence = frame->sequence;
    const bool okay = !pacer.take(frame->captured_us) ||
                      send_picture(client, frame->data, frame->length, frame->captured_us);
    frame_hub_release(frame);
    if (!okay) return;
  }
}

esp_err_t send_recorded(void *context, const uint8_t *jpeg, size_t length, uint32_t time_ms)
{
  client_t &client = *static_cast<client_t *>(context);
  // Show each picture when it was taken, counted from the start of the clip.
  const int64_t early_us = client.started_us + time_ms * 1000LL - esp_timer_get_time();
  if (early_us > 0) vTaskDelay(pdMS_TO_TICKS(early_us / 1000));
  return send_picture(client, jpeg, length, 0) ? ESP_OK : ESP_FAIL;
}

// Skips pictures when playback is late, so that a minute takes a minute even
// while the board is recording and showing the live view too.
bool still_in_time(void *context, uint32_t time_ms)
{
  constexpr int64_t LATE_US = 200000;
  const client_t &client = *static_cast<client_t *>(context);
  return esp_timer_get_time() <= client.started_us + time_ms * 1000LL + LATE_US;
}

void stream_task(void *argument)
{
  client_t &client = *static_cast<client_t *>(argument);
  const int socket = httpd_req_to_sockfd(client.request);
  // Send the small part headers at once instead of holding them for more data.
  const int no_delay = 1;
  setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, &no_delay, sizeof(no_delay));

  if (send_all(client.request, RESPONSE_HEADER, sizeof(RESPONSE_HEADER) - 1))
  {
    if (client.info.kind == stream_kind_t::playback)
      sd_recording_read_clip(client.clip_sequence, send_recorded, &client, still_in_time);
    else run_live(client);
  }

  // The response has no length, so closing the connection is what ends it. Only
  // shut the socket down here: the server then sees end-of-file and frees the
  // session itself, after this task has let go of it.
  ESP_LOGI(TAG, "Stream ended after %lu frames (stack left %u)",
           static_cast<unsigned long>(client.info.frames),
           static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
  shutdown(socket, SHUT_RDWR);
  httpd_req_async_handler_complete(client.request);
  xSemaphoreTake(mutex, portMAX_DELAY);
  client.info.active = false;
  xSemaphoreGive(mutex);
  vTaskDelete(nullptr);
}

client_t *reserve(stream_kind_t kind)
{
  const bool lan = kind == stream_kind_t::lan;
  const size_t first = lan ? MAX_CONSOLE_STREAMS : 0;
  const size_t end = lan ? MAX_STREAMS : MAX_CONSOLE_STREAMS;
  client_t *found = nullptr;
  xSemaphoreTake(mutex, portMAX_DELAY);
  for (size_t i = first; i < end && found == nullptr && (!lan || lan_allowed.load()); ++i)
  {
    if (clients[i].info.active) continue;
    found = &clients[i];
    found->info = {};
    found->info.active = true;
    found->info.kind = kind;
  }
  xSemaphoreGive(mutex);
  return found;
}

void unreserve(client_t &client)
{
  xSemaphoreTake(mutex, portMAX_DELAY);
  client.info.active = false;
  xSemaphoreGive(mutex);
}

esp_err_t busy(httpd_req_t *request, const char *reason)
{
  httpd_resp_set_status(request, "503 Service Unavailable");
  return httpd_resp_sendstr(request, reason);
}

esp_err_t start(httpd_req_t *request, stream_kind_t kind, uint32_t clip_sequence)
{
  client_t *client = reserve(kind);
  if (client == nullptr) return busy(request, "All streams are in use");

  sockaddr_in peer = {};
  socklen_t peer_length = sizeof(peer);
  getpeername(httpd_req_to_sockfd(request), reinterpret_cast<sockaddr *>(&peer), &peer_length);
  client->info.ipv4 = peer.sin_addr.s_addr;
  client->clip_sequence = clip_sequence;
  client->started_us = client->window_us = esp_timer_get_time();
  client->window_frames = 0;

  if (httpd_req_async_handler_begin(request, &client->request) != ESP_OK)
  {
    unreserve(*client);
    return busy(request, "Not enough memory for another stream");
  }
  if (xTaskCreate(stream_task, "mjpeg", STREAM_STACK, client, STREAM_PRIORITY, nullptr) != pdPASS)
  {
    busy(client->request, "Not enough memory for another stream");
    httpd_req_async_handler_complete(client->request);
    unreserve(*client);
  }
  return ESP_OK;
}
}

esp_err_t mjpeg_stream_init()
{
  mutex = xSemaphoreCreateMutex();
  return mutex == nullptr ? ESP_ERR_NO_MEM : ESP_OK;
}

esp_err_t mjpeg_stream_live(httpd_req_t *request, stream_kind_t kind)
{
  return start(request, kind, 0);
}

esp_err_t mjpeg_stream_clip(httpd_req_t *request, uint32_t clip_sequence)
{
  return start(request, stream_kind_t::playback, clip_sequence);
}

void mjpeg_stream_allow_lan() { lan_allowed.store(true); }

void mjpeg_stream_stop_lan()
{
  // Under the mutex, so that no reservation is half-way through.
  xSemaphoreTake(mutex, portMAX_DELAY);
  lan_allowed.store(false);
  xSemaphoreGive(mutex);
  stream_client_t active[MAX_STREAMS];
  while (true)
  {
    const size_t count = mjpeg_stream_clients(active);
    bool lan_left = false;
    for (size_t i = 0; i < count; ++i) lan_left = lan_left || active[i].kind == stream_kind_t::lan;
    if (!lan_left) return;
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

size_t mjpeg_stream_clients(stream_client_t (&output)[MAX_STREAMS])
{
  if (mutex == nullptr) return 0;
  size_t count = 0;
  const int64_t now = esp_timer_get_time();
  xSemaphoreTake(mutex, portMAX_DELAY);
  for (const client_t &client : clients)
  {
    if (!client.info.active) continue;
    output[count] = client.info;
    output[count].seconds = static_cast<uint32_t>((now - client.started_us) / 1000000);
    ++count;
  }
  xSemaphoreGive(mutex);
  return count;
}

void mjpeg_stream_refresh_rate() { rate_generation.fetch_add(1); }

uint64_t mjpeg_stream_total_frames() { return total_frames.load(); }
uint64_t mjpeg_stream_total_bytes() { return total_bytes.load(); }
