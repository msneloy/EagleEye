#include "http_common.h"

#include "frame_hub.h"
#include "http_request.h"
#include "wifi_service.h"

#include "lwip/sockets.h"

#include <cstring>

namespace
{
constexpr size_t AUTH_HEADER_CAPACITY = 192;
constexpr uint32_t SNAPSHOT_WAIT_MS = 2000;
}

bool http_require_local(httpd_req_t *request)
{
  sockaddr_in peer = {};
  socklen_t peer_length = sizeof(peer);
  const int socket = httpd_req_to_sockfd(request);
  if (socket >= 0 && getpeername(socket, reinterpret_cast<sockaddr *>(&peer), &peer_length) == 0 &&
      peer.sin_family == AF_INET && wifi_service_is_local_peer(peer.sin_addr.s_addr)) return true;
  httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Local network access only");
  return false;
}

bool http_authorize(httpd_req_t *request, const char *user, const char *password)
{
  if (!http_require_local(request)) return false;
  // A header too long for the buffer is an error here, so it is refused.
  char header[AUTH_HEADER_CAPACITY] = {};
  const bool authorized =
      httpd_req_get_hdr_value_str(request, "Authorization", header, sizeof(header)) == ESP_OK &&
      basic_auth_matches(header, user, password);
  memset(header, 0, sizeof(header));
  if (authorized) return true;
  httpd_resp_set_status(request, "401 Unauthorized");
  httpd_resp_set_hdr(request, "WWW-Authenticate", "Basic realm=\"EagleEye\", charset=\"UTF-8\"");
  httpd_resp_sendstr(request, "Authentication required");
  return false;
}

esp_err_t http_send_snapshot(httpd_req_t *request)
{
  // Ask for a frame newer than the current one: after an outage the last frame
  // could be old, and a snapshot must show the present.
  const hub_frame_t *current = frame_hub_acquire(0, 0);
  const uint32_t after = current == nullptr ? 0 : current->sequence;
  frame_hub_release(current);
  const hub_frame_t *frame = frame_hub_acquire(after, SNAPSHOT_WAIT_MS);
  if (frame == nullptr)
  {
    httpd_resp_set_status(request, "503 Service Unavailable");
    return httpd_resp_sendstr(request, "Camera sensor is unavailable");
  }
  httpd_resp_set_type(request, "image/jpeg");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store");
  const esp_err_t result = httpd_resp_send(request, reinterpret_cast<const char *>(frame->data), frame->length);
  frame_hub_release(frame);
  return result;
}
