#include "app_httpd.h"

#include <atomic>
#include <cstdio>
#include <cstdint>
#include <cstring>

#include "camera_service.h"
#include "esp_https_server.h"
#include "esp_ota_ops.h"
#include "tls_identity.h"
#include "sd_recording.h"
#include "wifi_service.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/base64.h"
#include "lwip/sockets.h"
#include "lwip/ip4_addr.h"
#include "net_logging.h"

// The original ESP32 exposes this ROM read, but ESP-IDF has no supported
// temperature-sensor driver for this target. Its result is a rough die trend.
extern "C" uint8_t temprature_sens_read(void);

namespace
{
constexpr char TAG[] = "httpd";
constexpr char STREAM_CONTENT_TYPE[] = "multipart/x-mixed-replace;boundary=frame";
constexpr char STREAM_BOUNDARY[] = "\r\n--frame\r\n";
constexpr char STREAM_PART[] = "Content-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";
constexpr size_t MAX_TASKS_FOR_STATS = 32;
constexpr size_t AUTH_HEADER_CAPACITY = 192;
constexpr size_t AUTH_CREDENTIAL_CAPACITY = 128;
const char *web_password = nullptr;
char stream_token[33] = {};

std::atomic<uint64_t> streamed_frames{0};
std::atomic<uint64_t> streamed_jpeg_bytes{0};
std::atomic<uint32_t> last_frame_bytes{0};
std::atomic<uint32_t> last_frame_interval_ms{0};
std::atomic<uint32_t> camera_error_count{0};

bool request_is_local(httpd_req_t *request)
{
  sockaddr_in peer = {};
  socklen_t peer_length = sizeof(peer);
  const int socket = httpd_req_to_sockfd(request);
  return socket >= 0 && getpeername(socket, reinterpret_cast<sockaddr *>(&peer), &peer_length) == 0 &&
         peer.sin_family == AF_INET && wifi_service_is_local_peer(peer.sin_addr.s_addr);
}

bool authorize_request(httpd_req_t *request)
{
  if (!request_is_local(request))
  {
    httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Local network access only");
    return false;
  }

  char header[AUTH_HEADER_CAPACITY] = {};
  char credentials[AUTH_CREDENTIAL_CAPACITY] = {};
  unsigned char encoded[AUTH_HEADER_CAPACITY] = {};
  size_t encoded_length = 0;
  const int printed = snprintf(credentials, sizeof(credentials), "admin:%s",
                               web_password == nullptr ? "" : web_password);
  bool authorized = false;
  if (printed > 0 && static_cast<size_t>(printed) < sizeof(credentials) &&
      httpd_req_get_hdr_value_str(request, "Authorization", header, sizeof(header)) == ESP_OK &&
      mbedtls_base64_encode(encoded, sizeof(encoded), &encoded_length,
                            reinterpret_cast<const unsigned char *>(credentials),
                            static_cast<size_t>(printed)) == 0 &&
      strncmp(header, "Basic ", 6) == 0)
  {
    const size_t supplied_length = strlen(header + 6);
    unsigned diff = static_cast<unsigned>(supplied_length ^ encoded_length);
    for (size_t i = 0; i < encoded_length; ++i)
    {
      diff |= static_cast<unsigned>(encoded[i] ^
          static_cast<unsigned char>(i < supplied_length ? header[i + 6] : 0));
    }
    authorized = diff == 0;
  }
  memset(credentials, 0, sizeof(credentials));
  memset(encoded, 0, sizeof(encoded));
  if (!authorized)
  {
    httpd_resp_set_status(request, "401 Unauthorized");
    httpd_resp_set_hdr(request, "WWW-Authenticate", "Basic realm=\"EagleEye\", charset=\"UTF-8\"");
    httpd_resp_send(request, "Authentication required", HTTPD_RESP_USE_STRLEN);
    return false;
  }
  return true;
}

bool authorize_video_request(httpd_req_t *request)
{
  if (!request_is_local(request))
  {
    httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Local network access only");
    return false;
  }
  char query[64] = {};
  char token[40] = {};
  if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "token", token, sizeof(token)) != ESP_OK)
  {
    httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Video session token required");
    return false;
  }
  unsigned diff = static_cast<unsigned>(strlen(token) ^ strlen(stream_token));
  for (size_t i = 0; i < sizeof(stream_token) - 1; ++i)
  {
    diff |= static_cast<unsigned>(static_cast<unsigned char>(token[i]) ^
        static_cast<unsigned char>(stream_token[i]));
  }
  if (diff != 0)
  {
    httpd_resp_send_err(request, HTTPD_403_FORBIDDEN, "Video session token invalid");
    return false;
  }
  return true;
}

int hex_digit(char value)
{
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  return -1;
}

bool decode_form_value(const char *encoded, char *decoded, size_t capacity)
{
  size_t output = 0;
  const size_t encoded_length = strlen(encoded);
  for (size_t i = 0; i < encoded_length; ++i)
  {
    char value = encoded[i];
    if (value == '+') value = ' ';
    else if (value == '%')
    {
      if (i + 2 >= encoded_length) return false;
      const int high = hex_digit(encoded[i + 1]);
      const int low = hex_digit(encoded[i + 2]);
      if (high < 0 || low < 0) return false;
      value = static_cast<char>((high << 4) | low);
      i += 2;
      if (value == '\0') return false;
    }
    if (output + 1 >= capacity) return false;
    decoded[output++] = value;
  }
  decoded[output] = '\0';
  return true;
}

esp_err_t index_handler(httpd_req_t *request)
{
  if (!authorize_request(request)) return ESP_OK;
  static constexpr char page[] =
      "<!doctype html><html><head><meta name='viewport' content='width=device-width,initial-scale=1'>"
      "<title>EagleEye // Flight Deck</title><style>"
      ":root{color-scheme:dark;--bg:#05090e;--panel:#0a131c;--panel2:#0d1a25;--line:#213541;"
      "--cyan:#57e4ef;--lime:#b7f36b;--amber:#ffbd59;--red:#ff6f68;--muted:#8295a1;--white:#eaf2f5;"
      "--u:clamp(4px,0.8vw,8px);--u2:calc(var(--u)*2);--u3:calc(var(--u)*3);--u4:calc(var(--u)*4);"
      "--fs-base:clamp(11px,1.2vw,14px);--fs-sm:clamp(8px,0.8vw,10px);--fs-xs:clamp(7px,0.65vw,9px);"
      "--fs-lg:clamp(16px,2vw,24px);--fs-xl:clamp(18px,2.2vw,28px);--fs-tele:clamp(10px,1.1vw,13px);"
      "--dial-size:clamp(70px,12vw,130px);--bar-h:clamp(4px,0.6vh,8px);--radius:calc(var(--u)*0.5);"
      "--gap:var(--u);--pad:var(--u);}"
      "*{box-sizing:border-box}html,body{margin:0;min-height:100%;background:var(--bg);font:var(--fs-base) 'Courier New',monospace;letter-spacing:.02em;color:var(--white)}"
      "#app{min-height:100vh;min-height:100dvh;width:100%;"
      "background-image:linear-gradient(#14212a55 1px,transparent 1px),linear-gradient(90deg,#14212a55 1px,transparent 1px),radial-gradient(ellipse at 50% -20%,#18303a 0,transparent 55%);"
      "background-size:32px 32px,32px 32px,auto;}"
      ".dashboard{width:100%;max-width:1920px;height:100vh;height:100dvh;margin:0 auto;display:grid;grid-template-rows:auto minmax(0,1fr);gap:var(--gap);padding:var(--pad);box-sizing:border-box;}"
      ".header{display:flex;align-items:center;justify-content:space-between;gap:var(--u2);padding:calc(var(--u)*0.35) var(--u);border-bottom:1px solid var(--line);background:linear-gradient(180deg,#0a131cee,transparent);}"
      ".brand{color:var(--cyan);font-size:var(--fs-xs);letter-spacing:.2em;white-space:nowrap}"
      ".title{font-size:var(--fs-lg);font-weight:700;letter-spacing:.1em;margin:0;white-space:nowrap}"
      ".telemetry-meta{display:flex;align-items:center;gap:var(--u2);font-size:var(--fs-xs);color:var(--muted);letter-spacing:.08em;white-space:nowrap}.telemetry-meta b{color:var(--white);font-weight:600}.telemetry-meta .telemetry-tag{color:var(--cyan)}"
      ".online{display:flex;align-items:center;gap:calc(var(--u)*0.75);border:1px solid #31513c;color:var(--lime);padding:calc(var(--u)*0.45) var(--u);font-size:var(--fs-sm);letter-spacing:.12em;background:#0c1a16;white-space:nowrap}.online[data-state='disconnected']{border-color:#653633;color:var(--red);background:#1a0d0c}.online[data-state='disconnected'] .led{background:var(--red);box-shadow:0 0 calc(var(--u)*1.5) var(--red)}.online[data-state='connecting']{border-color:#66502e;color:var(--amber);background:#1a160d}.online[data-state='connecting'] .led{background:var(--amber);box-shadow:0 0 calc(var(--u)*1.5) var(--amber)}"
      ".led{width:calc(var(--u)*0.75);height:calc(var(--u)*0.75);border-radius:50%;background:var(--lime);box-shadow:0 0 calc(var(--u)*1.5) var(--lime)}"
      ".body{display:grid;grid-template-columns:minmax(0,1fr) minmax(320px,36%);gap:var(--gap);min-height:0;overflow:hidden;}"
      ".panel{background:linear-gradient(145deg,#0c1721f5,#08111af5);border:1px solid var(--line);display:flex;flex-direction:column;min-width:0;overflow:hidden;}"
      ".panel:before{content:'';position:absolute;left:-1px;top:-1px;width:calc(var(--u)*3.5);height:2px;background:var(--cyan)}"
      ".phead{display:flex;align-items:center;justify-content:space-between;gap:var(--u);border-bottom:1px solid var(--line);padding:calc(var(--u)*0.75) var(--u);color:var(--muted);font-size:var(--fs-xs);letter-spacing:.12em;flex-shrink:0}"
      ".tag{color:var(--cyan)}"
      ".feed{flex:1;display:flex;flex-direction:column;overflow:hidden;min-height:0;padding:var(--u)}"
      ".viewport{flex:1;display:grid;place-items:center;overflow:hidden;background:#020508;border:1px solid #22343e;position:relative;min-height:0}"
      ".viewport:after{content:'';pointer-events:none;position:absolute;inset:0;background:linear-gradient(transparent 49.8%,#a2d4de12 50%,transparent 50.2%);background-size:100% 6px;opacity:.24}"
      ".viewport img{display:block;width:100%;height:100%;object-fit:contain;transition:transform .35s ease}.viewport img[hidden]{display:none}"
      ".feed-fallback{position:absolute;inset:0;display:grid;place-items:center;color:var(--muted);font-size:var(--fs-sm);letter-spacing:.1em;text-align:center;pointer-events:none}"
      ".feed-fallback[hidden]{display:none}"
      ".feedfoot{display:flex;justify-content:space-between;align-items:center;gap:var(--u);padding-top:calc(var(--u)*0.75);flex-shrink:0}"
      ".controls{display:flex;gap:calc(var(--u)*0.75)}.cam-action{display:flex;margin-top:auto;padding-top:var(--u)}.cam-action>*{width:100%;justify-content:center}.big.uptime-value{display:flex;flex-direction:column;justify-content:center;gap:calc(var(--u)*0.5);font-size:clamp(12px,1vw,14px);line-height:1.1;letter-spacing:0;white-space:normal}"
      "button,.action{background:#101e28;border:1px solid #38505c;color:var(--white);padding:calc(var(--u)*0.75) var(--u);font:var(--fs-sm) inherit;font-family:inherit;letter-spacing:.08em;text-decoration:none;cursor:pointer;display:inline-flex;align-items:center;gap:calc(var(--u)*0.75);white-space:nowrap}"
      "button:hover,.action:hover{border-color:var(--cyan);color:var(--cyan)}"
      ".rec{color:var(--red);font-size:var(--fs-sm);letter-spacing:.1em}"
      ".rec i{display:inline-block;width:calc(var(--u)*0.6);height:calc(var(--u)*0.6);border-radius:50%;background:var(--red);margin-right:calc(var(--u)*0.5);box-shadow:0 0 calc(var(--u)) var(--red)}"
      ".telemetry{flex:1;display:grid;grid-template-rows:auto minmax(0,1fr);gap:var(--u);padding:var(--u);min-height:0;height:100%}"
      ".telemetry-head{display:flex;align-items:center;justify-content:space-between;gap:var(--u);padding:calc(var(--u)*0.5) 0;border-bottom:1px solid var(--line);flex-shrink:0}"
      ".telemetry-tag{color:var(--cyan);font-size:var(--fs-sm);letter-spacing:.12em}"
      ".telemetry-grid{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));grid-auto-rows:clamp(64px,7.1vh,70px);gap:calc(var(--u)*0.6);height:100%;min-height:0;overflow-y:auto;align-content:start;align-items:stretch;}"
      ".tile{background:var(--panel2);border:1px solid #1b303c;padding:calc(var(--u)*0.7);min-width:0;display:flex;flex-direction:column;flex:1;min-height:0}"
      ".tile.compact{padding:calc(var(--u)*0.75);flex:1;min-height:0}"
      ".tile.memory{grid-row:span 2}.sd-card{justify-content:space-between;gap:var(--u2);padding:var(--u2)}.sd-head{display:flex;justify-content:space-between;align-items:center;gap:var(--u)}.sd-head .caption{margin:0;font-size:var(--fs-sm)}.sd-status{font-size:var(--fs-sm);font-weight:700;letter-spacing:.08em;color:var(--amber);text-align:right}.sd-status[data-state='ready']{color:var(--lime)}.sd-status[data-state='recording']{color:var(--red)}.sd-details{font-size:var(--fs-sm);line-height:1.5;color:var(--white);white-space:pre-line;min-height:calc(var(--fs-sm)*3)}.sd-card>.bar{margin:0;height:calc(var(--bar-h)*1.25)}.sd-actions{display:flex;gap:var(--u);margin-top:auto}.sd-actions>*{flex:1;min-width:0;justify-content:center;padding:var(--u) calc(var(--u)*0.5);font-size:var(--fs-sm)}"
      ".caption{font-size:var(--fs-tele);color:var(--muted);letter-spacing:.1em;text-transform:uppercase;margin-bottom:calc(var(--u)*0.25)}"
      ".big{font-size:clamp(17px,1.7vw,23px);font-weight:700;letter-spacing:.01em;white-space:nowrap;line-height:1.15}"
      ".unit{font-size:var(--fs-sm);color:var(--muted);font-weight:400}"
      ".smallval{font-size:var(--fs-sm);color:var(--muted);margin-top:calc(var(--u)*0.25);white-space:nowrap}"
      ".cpubox{grid-row:span 2;display:flex;flex-direction:column;align-items:stretch;justify-content:space-between;text-align:left;gap:calc(var(--u)*0.5)}.cpuhead,.coreline,.cpu-total{display:flex;align-items:center;justify-content:space-between;gap:var(--u)}.cpuhead .caption{margin:0}.core-stack{display:grid;gap:calc(var(--u)*0.75)}.coreline{font-size:var(--fs-sm);color:var(--muted);letter-spacing:.08em}.coreline strong,.cpu-total strong{font-size:var(--fs-lg);color:var(--white);font-weight:700;font-variant-numeric:tabular-nums}.cpu-total{border-top:1px solid var(--line);padding-top:calc(var(--u)*0.5);font-size:var(--fs-xs);color:var(--muted);letter-spacing:.1em;text-transform:uppercase}.core-stack .bar{margin-top:calc(var(--u)*0.35)}"
      ".dial{--p:0deg;width:var(--dial-size);height:var(--dial-size);border-radius:50%;background:conic-gradient(var(--cyan) var(--p),#20313a var(--p));display:grid;place-items:center;position:relative;box-shadow:0 0 calc(var(--u)*3) #57e4ef17}"
      ".dial:before{content:'';position:absolute;inset:calc(var(--u)*0.9);border-radius:50%;background:#0b1720;border:1px solid #293d48}"
      ".dialnum{font-size:calc(var(--dial-size)*0.22);font-weight:bold;color:var(--cyan);z-index:1}"
      ".diallabel{font-size:calc(var(--fs-xs)*0.8);color:var(--muted);letter-spacing:.1em;margin-top:calc(var(--u)*0.25)}"
      ".bar{height:var(--bar-h);background:#1b2b35;margin-top:calc(var(--u)*0.75);overflow:hidden;border-radius:calc(var(--u)*0.25)}"
      ".bar i{height:100%;display:block;width:0;background:var(--cyan);transition:width .45s ease;box-shadow:0 0 calc(var(--u)*1.2) #57e4ef66;border-radius:calc(var(--u)*0.25)}"
      ".bar.amber i{background:var(--amber);box-shadow:0 0 calc(var(--u)*1.2) #ffbd5966}"
      ".bar.lime i{background:var(--lime);box-shadow:0 0 calc(var(--u)*1.2) #b7f36b66}"
      ".memrow{display:flex;flex-direction:column;gap:calc(var(--u)*0.75)}"
      ".memtop{display:flex;justify-content:space-between;gap:calc(var(--u)*0.75);font-size:var(--fs-sm)}"
      ".memtop span:first-child{color:var(--muted)}"
      ".memtop span:last-child{color:var(--white);font-variant-numeric:tabular-nums}"
      ".memlow{font-size:var(--fs-xs);color:#6f828e}"
      ".footer{display:grid;grid-template-columns:repeat(4,minmax(0,1fr));gap:calc(var(--u)*0.6);padding-top:calc(var(--u)*0.6);border-top:1px solid var(--line);flex-shrink:0}"
      ".readout{background:#09121a;border:1px solid var(--line);padding:calc(var(--u)*0.75) var(--u);display:flex;flex-direction:column;align-items:center;gap:calc(var(--u)*0.25)}"
      ".readout .caption{font-size:var(--fs-xs);margin-bottom:calc(var(--u)*0.15)}"
  ".readout .big{font-size:var(--fs-sm)}"
      "@media (max-width:1100px){.body{grid-template-columns:minmax(0,1fr) minmax(280px,38%)}}"
      "@media (max-width:760px){html,body{overflow-x:hidden}.dashboard{padding:calc(var(--u)*0.75);gap:calc(var(--u)*0.75)}.header{padding:calc(var(--u)*0.5) var(--u)}.title{font-size:calc(var(--fs-lg)*0.8)}.telemetry-meta{gap:calc(var(--u)*0.75);font-size:var(--fs-xs)}.body{grid-template-columns:minmax(0,1fr);grid-template-rows:minmax(38vh,48vh) auto;overflow:visible;min-height:0}.telemetry-grid{height:auto;overflow:visible;grid-auto-rows:minmax(78px,auto)}.panel{min-height:0}.dial{width:calc(var(--dial-size)*0.8);height:calc(var(--dial-size)*0.8)}.dialnum{font-size:calc(var(--dial-size)*0.2)}.footer{grid-template-columns:repeat(2,minmax(0,1fr))}.footer .readout{min-width:0}.big{overflow:hidden;text-overflow:ellipsis}}"
      "</style></head><body><div id='app'><div class='dashboard'><header class='header'><div><div class='brand'>EAGLEEYE // FLIGHT DECK</div><h1 class='title'>CAMERA SYSTEM / 01</h1></div><div class='online' id='online' data-state='connecting'><i class='led'></i><span id='status'>CONNECTING</span></div></header><div class='body'><section class='panel'><div class='phead'><span>OPTICAL FEED <span class='tag'>// LIVE</span></span><span>QVGA &nbsp;·&nbsp; MJPEG</span></div><div class='feed'><div class='viewport'><img id='stream' hidden alt='Live camera feed'><div id='feedFallback' class='feed-fallback'>CONNECTING TO CAMERA</div></div></div></section><section class='panel'><div class='telemetry-head'><span>SYSTEM TELEMETRY</span><span class='telemetry-meta'><span>LINK <b id='channelTop'>CH --</b></span><span>UPTIME <b id='uptimeTop'>000y 000d 00:00:00</b></span><span class='telemetry-tag'>1 Hz</span></span></div><div class='telemetry-grid'><div class='tile cpubox'><div class='cpuhead'><span class='caption'>CPU UTILIZATION</span><span class='smallval'>2 CORES</span></div><div class='core-stack'><div><div class='coreline'><span>CORE 0</span><strong id='cpu0'>--%</strong></div><div class='bar'><i id='cpu0bar'></i></div></div><div><div class='coreline'><span>CORE 1</span><strong id='cpu1'>--%</strong></div><div class='bar lime'><i id='cpu1bar'></i></div></div></div><div class='cpu-total'><span>AVERAGE LOAD</span><strong id='cpu'>--%</strong></div></div><div class='tile compact'><div class='caption'>FRAME RATE</div><div class='big' id='fps'>--<span class='unit'> FPS</span></div><div class='bar'><i id='fpsbar'></i></div></div><div class='tile compact'><div class='caption'>PAYLOAD RATE</div><div class='big' id='bw'>--<span class='unit'> /s</span></div></div><div class='tile compact'><div class='caption'>WIFI SIGNAL <span id='channel'>CH --</span></div><div class='big' id='rssi'>--<span class='unit'> dBm</span></div><div class='bar lime'><i id='wifibar'></i></div><div class='smallval' id='wifiip'>--</div></div><div class='tile compact'><div class='caption'>DIE TEMPERATURE</div><div class='big' id='temp'>--<span class='unit'> °C</span></div><div class='bar amber'><i id='tempbar'></i></div></div><div class='tile memory'><div class='caption'>MEMORY RESERVES</div><div class='memrow'><div class='memtop'><span>INTERNAL RAM</span><span id='iram'>--</span></div><div class='bar'><i id='irambar'></i></div><div class='memlow' id='iramlow'>LOW WATERMARK --</div></div><div class='memrow'><div class='memtop'><span>PSRAM</span><span id='psram'>--</span></div><div class='bar lime'><i id='psrambar'></i></div><div class='memlow' id='psramlow'>LOW WATERMARK --</div></div></div><div class='tile memory sd-card'><div class='sd-head'><span class='caption'>MICROSD LOOP RECORDER</span><span class='sd-status' id='sdstatus' data-state='checking'>CHECKING</span></div><div class='bar lime'><i id='sdbar'></i></div><div class='sd-details' id='sdspace'>-- FREE · -- CLIPS</div><div class='sd-actions'><a class='action' id='latestclip' href='#' style='opacity:.45'>PLAY LATEST</a><button id='formatSd' type='button'>FORMAT SD</button></div></div><div class='tile compact'><div class='caption'>FREE HEAP</div><div class='big' id='freeheap'>--</div></div><div class='tile compact'><div class='caption'>FLASH SIZE</div><div class='big' id='flashsize'>--</div></div><div class='tile compact'><div class='caption'>CAMERA TEMP</div><div class='big' id='camtemp'>--<span class='unit'> °C</span></div><div class='bar'><i id='camtempbar'></i></div></div><div class='tile compact'><div class='caption'>JPEG QUALITY</div><div class='big' id='jpegq'>--</div><div class='bar'><i id='jpegqbar'></i></div></div><div class='tile compact'><div class='caption'>FRAME INTERVAL</div><div class='big' id='frameint'>--<span class='unit'> ms</span></div></div><div class='tile compact'><div class='caption'>CAMERA ERRORS</div><div class='big' id='errcount' style='color:var(--red)'>--</div></div><div class='tile compact'><div class='caption'>FRAMES STREAMED</div><div class='big' id='frames'>--</div></div><div class='tile compact'><div class='caption'>LAST JPEG</div><div class='big' id='frame'>--</div></div><div class='tile compact'><div class='caption'>LARGEST BLOCK</div><div class='big' id='largest'>--</div></div><div class='tile compact'><div class='caption'>DEVICE UPTIME</div><div class='big uptime-value'><span id='uptimeDate'>000y 00mo 00d</span><span id='uptimeTime'>00h 00m 00s</span></div></div><div class='tile compact camera-controls'><div class='caption'>CAMERA ROTATION</div><div class='cam-action'><button id='rotate' type='button'>⟳ ROTATE <span id='angle'>0°</span></button></div></div><div class='tile compact camera-controls'><div class='caption'>CAMERA CAPTURE</div><div class='cam-action'><a class='action' id='capture' href='/capture'>◎ CAPTURE</a></div></div></div></section></div></div>"
      "<script>const statPort='443';let previous=null,previousAt=0,rotation=0,streamRetry=null,cameraReady=false;const $=s=>document.querySelector(s);let videoToken='';const streamEl=$('#stream'),feedFallback=$('#feedFallback');streamEl.onload=()=>{streamEl.hidden=false;feedFallback.hidden=true;if(streamRetry){clearTimeout(streamRetry);streamRetry=null}};streamEl.onerror=()=>{streamEl.hidden=true;feedFallback.hidden=false;feedFallback.textContent=cameraReady?'CAMERA STREAM RECONNECTING':'CAMERA SENSOR OFFLINE · CHECK CAMERA CONNECTION';if(cameraReady&&videoToken&&!streamRetry)streamRetry=setTimeout(()=>{streamRetry=null;streamEl.src='/stream?token='+encodeURIComponent(videoToken)+'&retry='+Date.now()},2000)};const fmt=n=>!Number.isFinite(n)?'--':n<1024?n.toFixed(0)+' B':n<1048576?(n/1024).toFixed(1)+' KB':(n/1048576).toFixed(2)+' MB';const bar=(id,p)=>{const e=$(id);if(e)e.style.width=Math.max(0,Math.min(100,p||0))+'%'};$('#rotate').addEventListener('click',()=>{rotation=(rotation+90)%360;$('#angle').textContent=rotation+'°';$('#stream').style.transform='rotate('+rotation+'deg) scale('+(rotation%180?.75:1)+')'});$('#formatSd').addEventListener('click',async()=>{if(!confirm('Format the SD card? All recordings and other card files will be erased.'))return;$('#formatSd').disabled=true;try{const r=await fetch('/format',{method:'POST'});if(!r.ok)throw Error();alert('SD card formatted.')}catch(e){alert('Could not format the SD card. Check card status and try again.')}finally{$('#formatSd').disabled=false}});$('#otaButton')?.addEventListener('click',async()=>{const file=$('#otaFile')?.files[0];if(!file){alert('Choose a firmware .bin file first.');return}if(!confirm('Install '+file.name+' and restart the camera?'))return;$('#otaButton').disabled=true;try{const r=await fetch('/update',{method:'PUT',body:file,headers:{'Content-Type':'application/octet-stream'}});if(!r.ok)throw Error(await r.text());alert('Firmware accepted. The camera is restarting.')}catch(e){alert('Update failed: '+e.message)}finally{$('#otaButton').disabled=false}});$('#saveWifi')?.addEventListener('click',async()=>{const ssid=$('#wifiSsid')?.value,pass=$('#wifiPassword')?.value;if(!ssid||pass.length<8){alert('Enter a network name and a password with at least 8 characters.');return}if(!confirm('Save these Wi-Fi credentials and restart?'))return;$('#saveWifi').disabled=true;try{const body=new URLSearchParams({ssid:ssid,password:pass});const r=await fetch('/credentials',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body});if(!r.ok)throw Error(await r.text());alert('Credentials saved. The camera is restarting and will reconnect.')}catch(e){alert('Could not save credentials: '+e.message)}finally{$('#saveWifi').disabled=false}});function uptimeParts(n){const y=Math.floor(n/31536000),mo=Math.floor(n%31536000/2592000),d=Math.floor(n%2592000/86400),h=Math.floor(n%86400/3600),m=Math.floor(n%3600/60),s=Math.floor(n%60);return{date:String(y).padStart(3,'0')+'y '+String(mo).padStart(2,'0')+'mo '+String(d).padStart(2,'0')+'d',time:String(h).padStart(2,'0')+'h '+String(m).padStart(2,'0')+'m '+String(s).padStart(2,'0')+'s'}}function uptime(n){const p=uptimeParts(n);return p.date+' '+p.time}function setUptime(n){const p=uptimeParts(n);$('#uptimeDate').textContent=p.date;$('#uptimeTime').textContent=p.time}function populateUI(s){const set=(id,v)=>{const e=$(id);if(e)e.textContent=v};const cpuText=v=>v===null?'--':v+'%';set('#cpu',cpuText(s.cpu_percent));set('#cpu0',cpuText(s.cpu_core0_percent));bar('#cpu0bar',s.cpu_core0_percent);set('#cpu1',cpuText(s.cpu_core1_percent));bar('#cpu1bar',s.cpu_core1_percent);if(s.rssi_dbm===null){set('#rssi','NO LINK');bar('#wifibar',0)}else{set('#rssi',s.rssi_dbm+' dBm');bar('#wifibar',(s.rssi_dbm+100)/60*100)}const ch=s.wifi_channel===null?'--':s.wifi_channel;set('#channel','CH '+ch);set('#channelTop','CH '+ch);if(s.temp_c===null){set('#temp','--')}else{set('#temp',s.temp_c+' °C');bar('#tempbar',(s.temp_c-20)/60*100)}set('#iram',fmt(s.internal_free)+' FREE');set('#iramlow','LOW WATERMARK '+fmt(s.internal_min));bar('#irambar',s.internal_total?s.internal_free/s.internal_total*100:0);set('#psram',fmt(s.psram_free)+' FREE');set('#psramlow','LOW WATERMARK '+fmt(s.psram_min));bar('#psrambar',s.psram_total?s.psram_free/s.psram_total*100:0);set('#frames',Number(s.frames).toLocaleString());set('#frame',fmt(s.last_frame_bytes));set('#largest',fmt(s.largest_internal));const streamEl=$('#stream');cameraReady=!!s.camera_ready;if(!cameraReady){if(streamRetry){clearTimeout(streamRetry);streamRetry=null}streamEl.hidden=true;streamEl.removeAttribute('src');feedFallback.hidden=false;feedFallback.textContent='CAMERA SENSOR OFFLINE · CHECK CAMERA CONNECTION'}else{streamEl.hidden=false;feedFallback.textContent='CONNECTING TO CAMERA';if(videoToken!==s.stream_token||!streamEl.getAttribute('src')){videoToken=s.stream_token;streamEl.src='/stream?token='+encodeURIComponent(videoToken)}}const sdLabel=$('#recordingLabel');set('#sdstatus',s.sd_recording?'RECORDING':(s.sd_mounted?'CARD READY':'CARD OFFLINE'));const sdStatus=$('#sdstatus');if(sdStatus)sdStatus.dataset.state=s.sd_recording?'recording':(s.sd_mounted?'ready':'offline');if(sdLabel)sdLabel.innerHTML='<i></i>'+(s.sd_recording?'SD / REC':(s.sd_mounted?'SD / READY':'SD / INIT'));const sdUsed=s.sd_total?100-(s.sd_free/s.sd_total*100):0;bar('#sdbar',sdUsed);set('#sdspace',s.sd_mounted?((s.sd_model||'MICROSD')+'\n'+fmt(s.sd_free)+' FREE OF '+fmt(s.sd_total)+'\n'+fmt(s.sd_write_bps)+'/s WRITE · '+Number(s.sd_clips).toLocaleString()+' CLIPS'):'CARD NOT MOUNTED\nINSERT A CARD, THEN FORMAT TO INITIALIZE');const latest=$('#latestclip');if(latest){latest.href=s.sd_clips?('/recording?seq='+s.sd_latest+'&token='+encodeURIComponent(s.stream_token)):'#';latest.style.opacity=s.sd_clips?'1':'.45'}setUptime(s.uptime_s);set('#uptimeTop',uptime(s.uptime_s));set('#freeheap',fmt(s.internal_free));set('#flashsize',fmt(s.flash_size));set('#wifiip',s.wifi_ip||'--');if(s.cam_temp_c===null){set('#camtemp','--');bar('#camtempbar',0)}else{set('#camtemp',s.cam_temp_c+' °C');bar('#camtempbar',(s.cam_temp_c-20)/60*100)}if(s.jpeg_quality===null){set('#jpegq','--');bar('#jpegqbar',0)}else{set('#jpegq',s.jpeg_quality+' / 63');bar('#jpegqbar',(63-s.jpeg_quality)/63*100)}if(s.frame_interval===null){set('#frameint','--')}else{set('#frameint',s.frame_interval+' ms')}if(s.error_count===null){set('#errcount','--')}else{set('#errcount',s.error_count);$('#errcount').style.color=s.error_count>0?'var(--red)':'var(--lime)'}setLinkState(!!s.wifi_connected)}let updating=false;function setLinkState(connected){const badge=$('#online');const state=connected?'connected':'disconnected';badge.dataset.state=state;$('#status').textContent=connected?'CONNECTED':'DISCONNECTED'}async function update(){if(updating)return;updating=true;const controller=new AbortController(),timeout=setTimeout(()=>controller.abort(),2500);try{const r=await fetch('/stats',{cache:'no-store',signal:controller.signal});if(!r.ok)throw Error('stats unavailable');const s=await r.json(),now=performance.now();if(previous){const dt=(now-previousAt)/1000;const fps=Math.max(0,(s.frames-previous.frames)/dt);const rate=Math.max(0,(s.jpeg_bytes-previous.jpeg_bytes)/dt);$('#fps').innerHTML=fps.toFixed(1)+'<span class=unit> FPS</span>';$('#bw').innerHTML=fmt(rate)+'<span class=unit> /s</span>';bar('#fpsbar',fps*2)}previous=s;previousAt=now;populateUI(s);}catch(e){setLinkState(false)}finally{clearTimeout(timeout);updating=false}}update();setInterval(update,1000)</script></body></html>";
  httpd_resp_set_type(request, "text/html; charset=utf-8");
  httpd_resp_set_hdr(request, "Cache-Control", "no-store, no-cache, must-revalidate");
  httpd_resp_set_hdr(request, "Pragma", "no-cache");
  return httpd_resp_send(request, page, HTTPD_RESP_USE_STRLEN);
}

esp_err_t stats_handler(httpd_req_t *request)
{
  if (!authorize_request(request)) return ESP_OK;
  uint32_t cpu_percent = UINT32_MAX;
  uint32_t cpu_core_percent[configNUMBER_OF_CORES];
  for (size_t core = 0; core < configNUMBER_OF_CORES; ++core)
  {
    cpu_core_percent[core] = UINT32_MAX;
  }
#if CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS
  static configRUN_TIME_COUNTER_TYPE previous_total = 0;
  static configRUN_TIME_COUNTER_TYPE previous_idle[configNUMBER_OF_CORES] = {};
  static bool have_cpu_sample = false;
  TaskStatus_t task_status[MAX_TASKS_FOR_STATS] = {};
  configRUN_TIME_COUNTER_TYPE total_runtime = 0;
  const UBaseType_t task_count = uxTaskGetSystemState(task_status,
                                                      MAX_TASKS_FOR_STATS,
                                                      &total_runtime);
  configRUN_TIME_COUNTER_TYPE idle_runtime[configNUMBER_OF_CORES] = {};
  for (UBaseType_t i = 0; i < task_count; ++i)
  {
    if (strncmp(task_status[i].pcTaskName, "IDLE", 4) == 0 &&
        task_status[i].pcTaskName[4] >= '0' && task_status[i].pcTaskName[4] < '0' + configNUMBER_OF_CORES)
    {
      const size_t core = task_status[i].pcTaskName[4] - '0';
      idle_runtime[core] = task_status[i].ulRunTimeCounter;
    }
  }
  if (have_cpu_sample)
  {
    const configRUN_TIME_COUNTER_TYPE total_delta = total_runtime - previous_total;
    if (total_delta > 0)
    {
      uint64_t busy_percent_sum = 0;
      for (size_t core = 0; core < configNUMBER_OF_CORES; ++core)
      {
        const uint64_t idle_delta = static_cast<uint64_t>(idle_runtime[core] - previous_idle[core]);
        const uint64_t busy_delta = idle_delta >= total_delta ? 0 : total_delta - idle_delta;
        cpu_core_percent[core] = static_cast<uint32_t>((busy_delta * 100U) / total_delta);
        busy_percent_sum += cpu_core_percent[core];
      }
      cpu_percent = static_cast<uint32_t>(busy_percent_sum / configNUMBER_OF_CORES);
    }
  }
  previous_total = total_runtime;
  for (size_t core = 0; core < configNUMBER_OF_CORES; ++core)
  {
    previous_idle[core] = idle_runtime[core];
  }
  have_cpu_sample = true;
#endif

  wifi_ap_record_t ap_info = {};
  const bool wifi_connected = esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK;
  const bool camera_ready = camera_service_is_ready();
  const uint32_t internal_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const uint32_t internal_total = heap_caps_get_total_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const uint32_t internal_min = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const uint32_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  const uint32_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  const uint32_t psram_min = heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  const uint32_t largest_internal = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  const uint64_t frames = streamed_frames.load();
  const uint64_t jpeg_bytes = streamed_jpeg_bytes.load();
  const int32_t temperature_f = temprature_sens_read();
  const int32_t temperature_c = ((temperature_f - 32) * 5 + 4) / 9;
  const int jpeg_quality = camera_service_get_jpeg_quality();
  const uint32_t frame_interval_ms = last_frame_interval_ms.load();
  uint32_t flash_size_bytes = 0;
  const bool flash_size_available = esp_flash_get_size(nullptr, &flash_size_bytes) == ESP_OK;
  char wifi_ip_json[24] = "null";
  char flash_size_text[16] = "null";
  char jpeg_quality_text[16] = "null";
  char frame_interval_text[16] = "null";
  if (flash_size_available)
  {
    snprintf(flash_size_text, sizeof(flash_size_text), "%lu",
             static_cast<unsigned long>(flash_size_bytes));
  }
  if (jpeg_quality >= 0)
  {
    snprintf(jpeg_quality_text, sizeof(jpeg_quality_text), "%d", jpeg_quality);
  }
  if (frame_interval_ms > 0)
  {
    snprintf(frame_interval_text, sizeof(frame_interval_text), "%lu",
             static_cast<unsigned long>(frame_interval_ms));
  }
  const uint32_t wifi_ip = wifi_connected ? wifi_service_get_local_ipv4() : 0;
  if (wifi_ip != 0)
  {
    ip4_addr_t ip = {};
    ip.addr = wifi_ip;
    snprintf(wifi_ip_json, sizeof(wifi_ip_json), "\"" IPSTR "\"", IP2STR(&ip));
  }
  const sd_recording_status_t sd = sd_recording_get_status();

  char rssi_text[16];
  char channel_text[16];
  char cpu_text[16];
  char cpu_core0_text[16] = "null";
  char cpu_core1_text[16] = "null";
  if (wifi_connected)
  {
    snprintf(rssi_text, sizeof(rssi_text), "%d", ap_info.rssi);
    snprintf(channel_text, sizeof(channel_text), "%u", ap_info.primary);
  }
  else
  {
    strcpy(rssi_text, "null");
    strcpy(channel_text, "null");
  }
  if (cpu_percent != UINT32_MAX)
  {
    snprintf(cpu_text, sizeof(cpu_text), "%lu", static_cast<unsigned long>(cpu_percent));
  }
  else
  {
    strcpy(cpu_text, "null");
  }
  if (configNUMBER_OF_CORES > 0 && cpu_core_percent[0] != UINT32_MAX)
  {
    snprintf(cpu_core0_text, sizeof(cpu_core0_text), "%lu",
             static_cast<unsigned long>(cpu_core_percent[0]));
  }
  if (configNUMBER_OF_CORES > 1 && cpu_core_percent[1] != UINT32_MAX)
  {
    snprintf(cpu_core1_text, sizeof(cpu_core1_text), "%lu",
             static_cast<unsigned long>(cpu_core_percent[1]));
  }

  char response[1024];
  const int length = snprintf(response,
                              sizeof(response),
                              "{\"uptime_s\":%lld,\"wifi_connected\":%s,\"camera_ready\":%s,\"rssi_dbm\":%s,\"wifi_channel\":%s,"
                              "\"wifi_ip\":%s,\"flash_size\":%s,\"cam_temp_c\":%ld,\"jpeg_quality\":%s,"
                              "\"frame_interval\":%s,\"error_count\":%lu,"
                              "\"cpu_percent\":%s,\"cpu_core0_percent\":%s,\"cpu_core1_percent\":%s,"
                              "\"temp_c\":%ld,\"internal_free\":%lu,\"internal_total\":%lu,"
                              "\"internal_min\":%lu,\"psram_free\":%lu,\"psram_total\":%lu,\"psram_min\":%lu,"
                              "\"largest_internal\":%lu,"
                              "\"frames\":%llu,\"jpeg_bytes\":%llu,\"last_frame_bytes\":%lu,"
                              "\"sd_mounted\":%s,\"sd_recording\":%s,\"sd_total\":%llu,"
                              "\"sd_free\":%llu,\"sd_clips\":%lu,\"sd_model\":\"%s\","
                              "\"sd_write_bps\":%lu,\"sd_latest\":%lu,\"stream_token\":\"%s\"}",
                              static_cast<long long>(esp_timer_get_time() / 1000000),
                              wifi_connected ? "true" : "false",
                              camera_ready ? "true" : "false",
                              rssi_text,
                              channel_text,
                              wifi_ip_json,
                              flash_size_text,
                              static_cast<long>(temperature_c),
                              jpeg_quality_text,
                              frame_interval_text,
                              static_cast<unsigned long>(camera_error_count.load()),
                              cpu_text,
                              cpu_core0_text,
                              cpu_core1_text,
                              static_cast<long>(temperature_c),
                              static_cast<unsigned long>(internal_free),
                              static_cast<unsigned long>(internal_total),
                              static_cast<unsigned long>(internal_min),
                              static_cast<unsigned long>(psram_free),
                              static_cast<unsigned long>(psram_total),
                              static_cast<unsigned long>(psram_min),
                              static_cast<unsigned long>(largest_internal),
                              static_cast<unsigned long long>(frames),
                              static_cast<unsigned long long>(jpeg_bytes),
                              static_cast<unsigned long>(last_frame_bytes.load()),
                              sd.mounted ? "true" : "false",
                              sd.recording ? "true" : "false",
                              static_cast<unsigned long long>(sd.total_bytes),
                              static_cast<unsigned long long>(sd.free_bytes),
                              static_cast<unsigned long>(sd.clips),
                              sd.model,
                              static_cast<unsigned long>(sd.write_bytes_per_second),
                              static_cast<unsigned long>(sd.latest_sequence),
                              stream_token);
  if (length < 0 || static_cast<size_t>(length) >= sizeof(response))
  {
    return httpd_resp_send_500(request);
  }
  httpd_resp_set_type(request, "application/json");
  return httpd_resp_send(request, response, length);
}

esp_err_t logs_handler(httpd_req_t *request)
{
  if (!authorize_request(request)) return ESP_OK;
  char response[8192];
  size_t len = net_logging_get_recent_json(response, sizeof(response));
  if (len == 0) {
    return httpd_resp_send_500(request);
  }
  httpd_resp_set_type(request, "application/json");
  return httpd_resp_send(request, response, len);
}

esp_err_t logs_text_handler(httpd_req_t *request)
{
  if (!authorize_request(request)) return ESP_OK;
  char response[8192];
  size_t len = net_logging_get_recent(response, sizeof(response));
  if (len == 0) {
    return httpd_resp_send_500(request);
  }
  httpd_resp_set_type(request, "text/plain");
  return httpd_resp_send(request, response, len);
}

esp_err_t send_camera_unavailable(httpd_req_t *request)
{
  httpd_resp_set_status(request, "503 Service Unavailable");
  httpd_resp_set_type(request, "text/plain; charset=utf-8");
  return httpd_resp_sendstr(request, "Camera sensor is unavailable");
}

esp_err_t capture_handler(httpd_req_t *request)
{
  if (!authorize_request(request)) return ESP_OK;
  if (!camera_service_is_ready()) return send_camera_unavailable(request);
  camera_fb_t *frame = camera_service_get_frame();
  if (frame == nullptr)
  {
    camera_error_count.fetch_add(1);
    ESP_LOGE(TAG, "Camera returned no frame for capture");
    return httpd_resp_send_500(request);
  }

  esp_err_t result;
  if (frame->format == PIXFORMAT_JPEG)
  {
    httpd_resp_set_type(request, "image/jpeg");
    result = httpd_resp_send(request, reinterpret_cast<const char *>(frame->buf), frame->len);
  }
  else
  {
    camera_error_count.fetch_add(1);
    ESP_LOGE(TAG, "Capture endpoint requires JPEG camera frames");
    result = httpd_resp_send_err(request,
                                 HTTPD_500_INTERNAL_SERVER_ERROR,
                                 "JPEG frame unavailable");
  }
  camera_service_return_frame(frame);
  return result;
}

esp_err_t format_handler(httpd_req_t *request)
{
  if (!authorize_request(request)) return ESP_OK;
  const esp_err_t result = sd_recording_format();
  if (result != ESP_OK)
  {
    httpd_resp_set_status(request, "503 Service Unavailable");
    httpd_resp_sendstr(request, esp_err_to_name(result));
    return ESP_OK;
  }
  httpd_resp_set_type(request, "application/json");
  return httpd_resp_sendstr(request, "{\"formatted\":true}");
}

esp_err_t ota_status_handler(httpd_req_t *request)
{
  if (!authorize_request(request)) return ESP_OK;
  
  const esp_partition_t *running = esp_ota_get_running_partition();
  const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
  esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
  esp_err_t state_err = running != nullptr
      ? esp_ota_get_state_partition(running, &ota_state)
      : ESP_ERR_NOT_FOUND;
  
  char response[512];
  int len = snprintf(response, sizeof(response),
      "{"
      "\"running_partition\":\"%s\","
      "\"running_offset\":%lu,"
      "\"running_size\":%lu,"
      "\"next_partition\":\"%s\","
      "\"next_offset\":%lu,"
      "\"next_size\":%lu,"
      "\"ota_state\":%lu,"
      "\"state_err\":\"%s\","
      "\"can_rollback\":%s"
      "}",
      running ? running->label : "none",
      running ? (unsigned long)running->address : 0,
      running ? (unsigned long)running->size : 0,
      next ? next->label : "none",
      next ? (unsigned long)next->address : 0,
      next ? (unsigned long)next->size : 0,
      static_cast<unsigned long>(ota_state),
      state_err == ESP_OK ? "OK" : esp_err_to_name(state_err),
      (state_err == ESP_OK && ota_state == ESP_OTA_IMG_PENDING_VERIFY) ? "true" : "false"
  );
  
  httpd_resp_set_type(request, "application/json");
  return httpd_resp_send(request, response, len);
}

esp_err_t send_recorded_frame(void *context, const uint8_t *jpeg, size_t length)
{
  auto *request = static_cast<httpd_req_t *>(context);
  char part_header[64];
  const int header_length = snprintf(part_header, sizeof(part_header), STREAM_PART,
                                     static_cast<unsigned>(length));
  if (header_length <= 0 || static_cast<size_t>(header_length) >= sizeof(part_header)) return ESP_FAIL;
  esp_err_t result = httpd_resp_send_chunk(request, STREAM_BOUNDARY, sizeof(STREAM_BOUNDARY) - 1);
  if (result == ESP_OK) result = httpd_resp_send_chunk(request, part_header, header_length);
  if (result == ESP_OK) result = httpd_resp_send_chunk(request, reinterpret_cast<const char *>(jpeg), length);
  vTaskDelay(pdMS_TO_TICKS(1000 / 10));
  return result;
}

esp_err_t recording_handler(httpd_req_t *request)
{
  if (!authorize_video_request(request)) return ESP_OK;
  char query[64] = {};
  char sequence_text[12] = {};
  if (httpd_req_get_url_query_str(request, query, sizeof(query)) != ESP_OK ||
      httpd_query_key_value(query, "seq", sequence_text, sizeof(sequence_text)) != ESP_OK)
  {
    return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Missing recording sequence");
  }
  char *end = nullptr;
  const unsigned long parsed = strtoul(sequence_text, &end, 10);
  if (end == sequence_text || *end != '\0' || parsed == 0 || parsed > UINT32_MAX)
  {
    return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Invalid recording sequence");
  }
  esp_err_t result = httpd_resp_set_type(request, STREAM_CONTENT_TYPE);
  if (result == ESP_OK)
  {
    result = sd_recording_read_clip(static_cast<uint32_t>(parsed), send_recorded_frame, request);
  }
  httpd_resp_send_chunk(request, nullptr, 0);
  return result;
}

esp_err_t update_handler(httpd_req_t *request)
{
  if (!authorize_request(request)) return ESP_OK;
  const esp_partition_t *partition = esp_ota_get_next_update_partition(nullptr);
  if (partition == nullptr || request->content_len == 0 ||
      static_cast<size_t>(request->content_len) > partition->size)
  {
    return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Firmware size is invalid");
  }
  esp_ota_handle_t handle = 0;
  esp_err_t result = esp_ota_begin(partition, OTA_WITH_SEQUENTIAL_WRITES, &handle);
  if (result != ESP_OK) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR,
                                                   "Could not begin firmware update");
  uint8_t buffer[4096];
  size_t remaining = request->content_len;
  while (remaining > 0)
  {
    const size_t chunk_size = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
    const int received = httpd_req_recv(request, reinterpret_cast<char *>(buffer), chunk_size);
    if (received <= 0)
    {
      esp_ota_abort(handle);
      return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Firmware upload interrupted");
    }
    result = esp_ota_write(handle, buffer, received);
    if (result != ESP_OK)
    {
      esp_ota_abort(handle);
      return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Firmware write failed");
    }
    remaining -= static_cast<size_t>(received);
  }
  result = esp_ota_end(handle);
  if (result == ESP_OK) result = esp_ota_set_boot_partition(partition);
  if (result != ESP_OK)
  {
    return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Firmware validation failed");
  }
  httpd_resp_sendstr(request, "Firmware accepted; rebooting");
  vTaskDelay(pdMS_TO_TICKS(500));
  esp_restart();
  return ESP_OK;
}

esp_err_t credentials_handler(httpd_req_t *request)
{
  if (!authorize_request(request)) return ESP_OK;
  if (request->content_len <= 0 || request->content_len >= 256)
  {
    return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Credential form is invalid");
  }
  char body[256] = {};
  size_t received_total = 0;
  while (received_total < static_cast<size_t>(request->content_len))
  {
    const int received = httpd_req_recv(request, body + received_total,
        static_cast<size_t>(request->content_len) - received_total);
    if (received <= 0) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Credential form was interrupted");
    received_total += static_cast<size_t>(received);
  }
  char encoded_ssid[96] = {};
  char encoded_password[192] = {};
  char ssid[32] = {};
  char password[64] = {};
  if (httpd_query_key_value(body, "ssid", encoded_ssid, sizeof(encoded_ssid)) != ESP_OK ||
      httpd_query_key_value(body, "password", encoded_password, sizeof(encoded_password)) != ESP_OK ||
      !decode_form_value(encoded_ssid, ssid, sizeof(ssid)) ||
      !decode_form_value(encoded_password, password, sizeof(password)))
  {
    memset(password, 0, sizeof(password));
    return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "SSID or password is invalid");
  }
  esp_err_t result = wifi_service_save_credentials(ssid, password);
  memset(password, 0, sizeof(password));
  if (result == ESP_OK) result = tls_identity_forget();
  if (result != ESP_OK)
  {
    httpd_resp_set_status(request, "400 Bad Request");
    httpd_resp_sendstr(request, esp_err_to_name(result));
    return ESP_OK;
  }
  httpd_resp_sendstr(request, "Credentials saved; restarting");
  vTaskDelay(pdMS_TO_TICKS(500));
  esp_restart();
  return ESP_OK;
}

esp_err_t stream_handler(httpd_req_t *request)
{
  if (!authorize_video_request(request)) return ESP_OK;
  if (!camera_service_is_ready()) return send_camera_unavailable(request);
  esp_err_t result = httpd_resp_set_type(request, STREAM_CONTENT_TYPE);
  if (result != ESP_OK)
  {
    return result;
  }

  uint64_t previous_frame_time_us = 0;
  while (true)
  {
    camera_fb_t *frame = camera_service_get_frame();
    if (frame == nullptr)
    {
      camera_error_count.fetch_add(1);
      ESP_LOGE(TAG, "Camera returned no frame for stream");
      result = ESP_FAIL;
      break;
    }

    const uint64_t frame_time_us = esp_timer_get_time();
    if (previous_frame_time_us != 0 && frame_time_us > previous_frame_time_us)
    {
      last_frame_interval_ms.store(static_cast<uint32_t>((frame_time_us - previous_frame_time_us) / 1000));
    }
    previous_frame_time_us = frame_time_us;

    char part_header[64];
    if (frame->format != PIXFORMAT_JPEG)
    {
      camera_error_count.fetch_add(1);
      camera_service_return_frame(frame);
      ESP_LOGE(TAG, "Stream endpoint requires JPEG camera frames");
      result = ESP_FAIL;
      break;
    }

    const int header_length = snprintf(part_header,
                                       sizeof(part_header),
                                       STREAM_PART,
                                       static_cast<unsigned>(frame->len));
    if (header_length < 0 || static_cast<size_t>(header_length) >= sizeof(part_header))
    {
      camera_error_count.fetch_add(1);
      camera_service_return_frame(frame);
      ESP_LOGE(TAG, "Could not format stream frame header");
      result = ESP_FAIL;
      break;
    }

    result = httpd_resp_send_chunk(request, STREAM_BOUNDARY, sizeof(STREAM_BOUNDARY) - 1);
    if (result == ESP_OK)
    {
      result = httpd_resp_send_chunk(request, part_header, header_length);
    }
    if (result == ESP_OK)
    {
      result = httpd_resp_send_chunk(request,
                                     reinterpret_cast<const char *>(frame->buf),
                                     frame->len);
    }
    if (result == ESP_OK)
    {
      streamed_frames.fetch_add(1);
      streamed_jpeg_bytes.fetch_add(frame->len);
      last_frame_bytes.store(frame->len);
    }
    camera_service_return_frame(frame);
    if (result != ESP_OK)
    {
      break;
    }
  }

  httpd_resp_send_chunk(request, nullptr, 0);
  return result;
}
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
  {
    snprintf(stream_token + i * 2, sizeof(stream_token) - i * 2, "%02x", token_bytes[i]);
  }

  const unsigned char *certificate = nullptr;
  const unsigned char *private_key = nullptr;
  size_t certificate_length = 0;
  size_t private_key_length = 0;
  esp_err_t result = tls_identity_load(&certificate, &certificate_length,
                                      &private_key, &private_key_length);
  if (result != ESP_OK) return result;

  httpd_ssl_config_t web_config = HTTPD_SSL_CONFIG_DEFAULT();
  web_config.port_secure = 443;
  web_config.httpd.ctrl_port = ESP_HTTPD_DEF_CTRL_PORT + 2;
  web_config.httpd.max_uri_handlers = 12;
  web_config.httpd.max_open_sockets = 3;
  web_config.httpd.stack_size = 12288;
  web_config.servercert = certificate;
  web_config.servercert_len = certificate_length;
  web_config.prvtkey_pem = private_key;
  web_config.prvtkey_len = private_key_length;
  httpd_handle_t web_server = nullptr;
  result = httpd_ssl_start(&web_server, &web_config);
  if (result != ESP_OK)
  {
    ESP_LOGE(TAG, "Could not start HTTPS server: %s", esp_err_to_name(result));
    return result;
  }

  const httpd_uri_t web_routes[] = {
      {.uri = "/", .method = HTTP_GET, .handler = index_handler, .user_ctx = nullptr},
      {.uri = "/stats", .method = HTTP_GET, .handler = stats_handler, .user_ctx = nullptr},
      {.uri = "/capture", .method = HTTP_GET, .handler = capture_handler, .user_ctx = nullptr},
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
      httpd_ssl_stop(web_server);
      return result;
    }
  }

  ESP_LOGI(TAG, "HTTPS console, camera stream, and recordings on :443");
  return ESP_OK;
}
