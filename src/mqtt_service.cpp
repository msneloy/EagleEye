#include "mqtt_service.h"

#include "frame_hub.h"
#include "health.h"
#include "mqtt_messages.h"

#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "esp_tls_errors.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/x509_crt.h"
#include "mqtt_client.h"
#include "nvs.h"

#include <atomic>
#include <cstdio>
#include <cstring>

// Everything that talks to the broker runs in the MQTT client's own task:
// the client calls handle_event() there, and the publish timer only hands it a
// "user event" to get the next message sent from there too. That task's stack
// is in PSRAM, so nothing below handle_event() may read or write flash.
namespace
{
constexpr char TAG[] = "mqtt";
constexpr char NAMESPACE[] = "eagle_mqtt";
constexpr int TASK_PRIORITY = 3;       // below the streams and the recorder
constexpr int KEEPALIVE_S = 30;        // the broker declares the camera dead after 1.5 times this
constexpr int NETWORK_TIMEOUT_MS = 8000;
constexpr int QOS = 0;                 // the next message repeats it all; nothing to keep in RAM until acknowledged
constexpr int RETAIN = 1;

// Changed only under `mutex`.
SemaphoreHandle_t mutex = nullptr;
mqtt_settings_t current;
char *ca = nullptr; // PEM, in PSRAM; nullptr when there is none
esp_mqtt_client_handle_t client = nullptr;

// Used by the client's task. Written only while there is no such task.
char device_id[13] = {};
char device_name[sizeof(mqtt_settings_t::name)] = {};
char state_topic[MQTT_TOPIC_CAPACITY] = {};
char availability_topic[MQTT_TOPIC_CAPACITY] = {};
char *message = nullptr; // in PSRAM
constexpr size_t MESSAGE_CAPACITY = MQTT_DISCOVERY_CAPACITY > MQTT_STATE_CAPACITY ? MQTT_DISCOVERY_CAPACITY
                                                                                  : MQTT_STATE_CAPACITY;
uint32_t failures = 0;
CpuSampler sampler;

esp_timer_handle_t publish_timer = nullptr;
esp_timer_handle_t retry_timer = nullptr;
std::atomic<const char *> state{"off"};
std::atomic<const char *> error{nullptr};

class Lock
{
public:
  Lock() { xSemaphoreTake(mutex, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(mutex); }
};

mqtt_device_t device() { return {device_id, device_name, esp_app_get_description()->version}; }

bool publish(esp_mqtt_client_handle_t to, const char *topic, const char *text, size_t length)
{
  return esp_mqtt_client_publish(to, topic, text, static_cast<int>(length), QOS, RETAIN) >= 0;
}

void publish_state(esp_mqtt_client_handle_t to)
{
  uint32_t cpu[device_health_t::CORES];
  const bool cpu_known = sampler.sample(cpu);
  JsonWriter json(message, MESSAGE_CAPACITY);
  write_health_state(json, health_read(), cpu_known ? cpu : nullptr);
  if (!json.ok()) ESP_LOGE(TAG, "The state message does not fit its buffer");
  else publish(to, state_topic, message, json.length());
}

// Every time the connection is made: the broker may have been replaced or have
// lost what it kept.
void introduce(esp_mqtt_client_handle_t to)
{
  const mqtt_device_t self = device();
  for (size_t i = 0; i < mqtt_sensor_count(); ++i)
  {
    char topic[MQTT_TOPIC_CAPACITY];
    JsonWriter json(message, MESSAGE_CAPACITY);
    if (!mqtt_discovery(i, self, topic, sizeof(topic), json))
    {
      ESP_LOGE(TAG, "Discovery message %u does not fit its buffer", static_cast<unsigned>(i));
      continue;
    }
    if (!publish(to, topic, message, json.length())) return; // disconnected again
  }
  publish(to, availability_topic, "online", strlen("online"));
  publish_state(to);
}

const char *describe(const esp_mqtt_error_codes_t &codes)
{
  if (codes.error_type == MQTT_ERROR_TYPE_CONNECTION_REFUSED)
  {
    const bool login = codes.connect_return_code == MQTT_CONNECTION_REFUSE_BAD_USERNAME ||
                       codes.connect_return_code == MQTT_CONNECTION_REFUSE_NOT_AUTHORIZED;
    return login ? "The broker refused the user name or password" : "The broker refused the connection";
  }
  if (codes.esp_tls_last_esp_err == ESP_ERR_MBEDTLS_SSL_HANDSHAKE_FAILED)
    return "No secure connection: does the CA certificate belong to this broker, and is its address right?";
  return "The broker does not answer";
}

void handle_event(void *, esp_event_base_t, int32_t id, void *data)
{
  const auto *event = static_cast<esp_mqtt_event_handle_t>(data);
  switch (static_cast<esp_mqtt_event_id_t>(id))
  {
  case MQTT_EVENT_CONNECTED:
    ESP_LOGI(TAG, "Connected to the broker");
    failures = 0;
    error.store(nullptr);
    state.store("online");
    introduce(event->client);
    break;
  case MQTT_USER_EVENT:
    if (strcmp(state.load(), "online") == 0) publish_state(event->client);
    break;
  case MQTT_EVENT_ERROR:
    if (event->error_handle != nullptr) error.store(describe(*event->error_handle));
    break;
  case MQTT_EVENT_DISCONNECTED:
  {
    state.store("connecting");
    if (error.load() == nullptr) error.store("The connection to the broker was lost");
    const uint32_t wait_s = mqtt_retry_seconds(failures++);
    ESP_LOGW(TAG, "Not connected: %s; next try in %lu s", error.load(), static_cast<unsigned long>(wait_s));
    esp_timer_start_once(retry_timer, wait_s * 1000000ULL);
    break;
  }
  default:
    break;
  }
}

// The timers run while `client` exists: disconnect() stops them first.
void request_publish(void *)
{
  esp_mqtt_event_t event = {};
  event.event_id = MQTT_USER_EVENT;
  event.client = client;
  esp_mqtt_dispatch_custom_event(client, &event);
}

void retry(void *) { esp_mqtt_client_reconnect(client); }

// The functions from here on need the lock.

void disconnect()
{
  if (client == nullptr) return;
  esp_timer_stop_blocking(publish_timer, portMAX_DELAY);
  // The broker sends the last will only for a connection that breaks. This one
  // is ended properly, so say it ourselves.
  if (strcmp(state.load(), "online") == 0) publish(client, availability_topic, "offline", strlen("offline"));
  esp_mqtt_client_stop(client); // its task is gone after this, and cannot start the retry timer again
  esp_timer_stop_blocking(retry_timer, portMAX_DELAY);
  esp_mqtt_client_destroy(client);
  client = nullptr;
  state.store("off");
  error.store(nullptr);
}

esp_err_t connect()
{
  if (!current.enabled) return ESP_OK;
  if (message == nullptr)
    message = static_cast<char *>(heap_caps_malloc(MESSAGE_CAPACITY, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (message == nullptr) return ESP_ERR_NO_MEM;
  strlcpy(device_name, current.name, sizeof(device_name));
  failures = 0;

  char client_id[24];
  snprintf(client_id, sizeof(client_id), "eagleeye-%s", device_id);
  esp_mqtt_client_config_t config = {}; // the client copies all of it, but not the certificate
  config.broker.address.uri = current.url;
  config.broker.verification.certificate = check_broker_url(current.url) == broker_url_t::tls ? ca : nullptr;
  config.credentials.username = current.user[0] == '\0' ? nullptr : current.user;
  config.credentials.authentication.password = current.password[0] == '\0' ? nullptr : current.password;
  config.credentials.client_id = client_id;
  config.session.last_will.topic = availability_topic;
  config.session.last_will.msg = "offline";
  config.session.last_will.qos = 1;
  config.session.last_will.retain = RETAIN;
  config.session.keepalive = KEEPALIVE_S;
  config.network.timeout_ms = NETWORK_TIMEOUT_MS;
  config.network.disable_auto_reconnect = true; // it always waits equally long; see retry_timer
  config.task.priority = TASK_PRIORITY;
  client = esp_mqtt_client_init(&config);
  if (client == nullptr) return ESP_ERR_NO_MEM;
  state.store("connecting");
  esp_err_t result = esp_mqtt_client_register_event(client, MQTT_EVENT_ANY, handle_event, nullptr);
  if (result == ESP_OK) result = esp_mqtt_client_start(client);
  if (result == ESP_OK) result = esp_timer_start_periodic(publish_timer, current.interval_s * 1000000ULL);
  if (result != ESP_OK) disconnect();
  return result;
}

esp_err_t load()
{
  nvs_handle_t storage;
  esp_err_t result = nvs_open(NAMESPACE, NVS_READONLY, &storage);
  if (result == ESP_ERR_NVS_NOT_FOUND) return ESP_OK; // never configured
  if (result != ESP_OK) return result;
  size_t size = sizeof(current);
  mqtt_settings_t stored;
  // One blob: either all of it was saved, or none. Another size is from another
  // version of this firmware.
  if (nvs_get_blob(storage, "settings", &stored, &size) == ESP_OK && size == sizeof(stored)) current = stored;
  size = 0;
  if (nvs_get_str(storage, "ca", nullptr, &size) == ESP_OK && size > 1)
  {
    ca = static_cast<char *>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (ca != nullptr && nvs_get_str(storage, "ca", ca, &size) != ESP_OK)
    {
      heap_caps_free(ca);
      ca = nullptr;
    }
  }
  nvs_close(storage);
  return ESP_OK;
}

esp_err_t store(const mqtt_settings_t &settings, const char *new_ca)
{
  // Writing flash stops both cores' caches, and the camera's interrupts hang
  // the chip if that lasts. A certificate is big enough for a flash page to be
  // erased, so turn the camera off for it. That takes about a second.
  esp_err_t result = frame_hub_suspend();
  if (result != ESP_OK) return result;
  nvs_handle_t storage;
  result = nvs_open(NAMESPACE, NVS_READWRITE, &storage);
  if (result == ESP_OK)
  {
    if (new_ca != nullptr && new_ca[0] == '\0')
    {
      result = nvs_erase_key(storage, "ca");
      if (result == ESP_ERR_NVS_NOT_FOUND) result = ESP_OK;
    }
    else if (new_ca != nullptr) result = nvs_set_str(storage, "ca", new_ca);
    if (result == ESP_OK) result = nvs_set_blob(storage, "settings", &settings, sizeof(settings));
    if (result == ESP_OK) result = nvs_commit(storage);
    nvs_close(storage);
  }
  frame_hub_resume();
  return result;
}

bool valid_certificate(const char *pem)
{
  mbedtls_x509_crt certificate;
  mbedtls_x509_crt_init(&certificate);
  const int result = mbedtls_x509_crt_parse(&certificate, reinterpret_cast<const unsigned char *>(pem),
                                            strlen(pem) + 1);
  mbedtls_x509_crt_free(&certificate);
  return result == 0;
}
}

esp_err_t mqtt_service_start()
{
  mutex = xSemaphoreCreateMutex();
  if (mutex == nullptr) return ESP_ERR_NO_MEM;
  uint8_t mac[6];
  esp_err_t result = esp_read_mac(mac, ESP_MAC_WIFI_STA);
  if (result != ESP_OK) return result;
  snprintf(device_id, sizeof(device_id), "%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
  mqtt_state_topic(device(), state_topic, sizeof(state_topic));
  mqtt_availability_topic(device(), availability_topic, sizeof(availability_topic));

  esp_timer_create_args_t timer = {};
  timer.callback = request_publish;
  timer.name = "mqtt_publish";
  timer.skip_unhandled_events = true;
  result = esp_timer_create(&timer, &publish_timer);
  timer.callback = retry;
  timer.name = "mqtt_retry";
  if (result == ESP_OK) result = esp_timer_create(&timer, &retry_timer);
  if (result == ESP_OK) result = load();
  if (result != ESP_OK) return result;
  Lock lock;
  return connect();
}

mqtt_settings_t mqtt_service_settings()
{
  Lock lock;
  return current;
}

bool mqtt_service_has_ca()
{
  Lock lock;
  return ca != nullptr;
}

esp_err_t mqtt_service_save(const mqtt_settings_t &settings, const char *new_ca, const char *&reason)
{
  Lock lock;
  const broker_url_t kind = check_broker_url(settings.url);
  const bool will_have_ca = new_ca == nullptr ? ca != nullptr : new_ca[0] != '\0';
  reason = nullptr;
  if (settings.url[0] == '\0' ? settings.enabled : kind == broker_url_t::invalid)
    reason = "The broker address must look like mqtt://192.168.1.5:1883 or mqtts://192.168.1.5:8883";
  else if (settings.enabled && kind == broker_url_t::tls && !will_have_ca)
    reason = "mqtts:// needs the CA certificate that signed the broker's certificate";
  else if (new_ca != nullptr && new_ca[0] != '\0' && !valid_certificate(new_ca))
    reason = "The CA certificate is not a PEM certificate";
  else if (settings.interval_s < MIN_MQTT_INTERVAL_S || settings.interval_s > MAX_MQTT_INTERVAL_S ||
           settings.name[0] == '\0')
    reason = "The device name or the interval is not valid";
  if (reason != nullptr) return ESP_ERR_INVALID_ARG;

  char *copy = nullptr;
  if (new_ca != nullptr && new_ca[0] != '\0')
  {
    copy = static_cast<char *>(heap_caps_malloc(strlen(new_ca) + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    if (copy == nullptr) return ESP_ERR_NO_MEM;
    strcpy(copy, new_ca);
  }
  esp_err_t result = store(settings, new_ca);
  if (result != ESP_OK)
  {
    heap_caps_free(copy);
    ESP_LOGE(TAG, "Could not save the MQTT settings: %s", esp_err_to_name(result));
    return result;
  }
  disconnect();
  current = settings;
  if (new_ca != nullptr)
  {
    heap_caps_free(ca);
    ca = copy;
  }
  return connect();
}

const char *mqtt_service_state() { return state.load(); }
const char *mqtt_service_error() { return error.load(); }
