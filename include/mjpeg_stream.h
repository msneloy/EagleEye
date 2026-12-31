#pragma once

#include "esp_err.h"
#include "esp_http_server.h"

#include <cstddef>
#include <cstdint>

enum class stream_kind_t : uint8_t
{
  console, // dashboard live view, over HTTPS
  lan,     // NVR, over the plain-HTTP port
  playback // a recorded clip, over HTTPS
};

struct stream_client_t
{
  bool active;
  stream_kind_t kind;
  uint32_t ipv4; // network byte order
  uint32_t seconds;
  uint32_t frames;
  uint32_t fps_x10;    // over the last few seconds
  uint32_t latency_ms; // from capture to handed to the network, last frame
};

constexpr size_t MAX_CONSOLE_STREAMS = 2; // live view and playback together
constexpr size_t MAX_LAN_STREAMS = 2;
constexpr size_t MAX_STREAMS = MAX_CONSOLE_STREAMS + MAX_LAN_STREAMS;

// Call once before any server starts.
esp_err_t mjpeg_stream_init();

// Answers the request from a task of its own and returns immediately, so the
// web server stays free. The caller has already authorized the request.
// Replies 503 when all streams of that kind are in use.
esp_err_t mjpeg_stream_live(httpd_req_t *request, stream_kind_t kind);
esp_err_t mjpeg_stream_clip(httpd_req_t *request, uint32_t clip_sequence);

// Ends every LAN stream and waits until their tasks are gone. While stopped,
// new ones are refused.
void mjpeg_stream_stop_lan();
void mjpeg_stream_allow_lan();

// Open streams pick up a changed frame-rate setting.
void mjpeg_stream_refresh_rate();

size_t mjpeg_stream_clients(stream_client_t (&clients)[MAX_STREAMS]);
uint64_t mjpeg_stream_total_frames();
uint64_t mjpeg_stream_total_bytes();
