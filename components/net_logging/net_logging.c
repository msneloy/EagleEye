#include "net_logging.h"

#include <string.h>
#include <sys/socket.h>
#include <sys/param.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"

#define TAG "net_log"

#define LOG_QUEUE_SIZE 32
#define LOG_MAX_LEN 256
#define LOG_HISTORY_SIZE 200
#define LOG_HISTORY_MAX_LEN 256

typedef struct {
    char buffer[LOG_MAX_LEN];
    size_t len;
} log_entry_t;

typedef struct {
    char buffer[LOG_HISTORY_MAX_LEN];
    size_t len;
    uint32_t timestamp;
} log_history_entry_t;

static QueueHandle_t log_queue = NULL;
static TaskHandle_t log_task_handle = NULL;
static int udp_socket = -1;
static struct sockaddr_in dest_addr;
static vprintf_like_t previous_vprintf = vprintf;
static SemaphoreHandle_t init_mutex = NULL;

// About 52 KB: allocated in PSRAM, since internal RAM is what this chip lacks.
static log_history_entry_t *log_history = NULL;
static size_t log_history_head = 0;
static size_t log_history_count = 0;
static SemaphoreHandle_t history_mutex = NULL;

static void escape_json(char *dest, const char *src, size_t dest_size)
{
    size_t j = 0;
    for (size_t i = 0; src[i] && j < dest_size - 1; i++) {
        switch (src[i]) {
            case '"':  if (j + 2 < dest_size) { dest[j++] = '\\'; dest[j++] = '"'; } break;
            case '\\': if (j + 2 < dest_size) { dest[j++] = '\\'; dest[j++] = '\\'; } break;
            case '\n': if (j + 2 < dest_size) { dest[j++] = '\\'; dest[j++] = 'n'; } break;
            case '\r': if (j + 2 < dest_size) { dest[j++] = '\\'; dest[j++] = 'r'; } break;
            case '\t': if (j + 2 < dest_size) { dest[j++] = '\\'; dest[j++] = 't'; } break;
            default:
                if ((unsigned char)src[i] < 32) {
                    if (j + 6 < dest_size) {
                        j += snprintf(dest + j, dest_size - j, "\\u%04x", (unsigned char)src[i]);
                    }
                } else {
                    dest[j++] = src[i];
                }
        }
    }
    dest[j] = '\0';
}

static void log_task(void *arg)
{
    log_entry_t entry;
    while (true) {
        if (xQueueReceive(log_queue, &entry, portMAX_DELAY) == pdTRUE) {
            if (udp_socket >= 0) {
                sendto(udp_socket, entry.buffer, entry.len, 0,
                       (struct sockaddr *)&dest_addr, sizeof(dest_addr));
            }

            if (log_history && history_mutex && xSemaphoreTake(history_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
                log_history[log_history_head].len = entry.len;
                log_history[log_history_head].timestamp = (uint32_t)(esp_log_timestamp());
                if (entry.len >= LOG_HISTORY_MAX_LEN) {
                    entry.len = LOG_HISTORY_MAX_LEN - 1;
                }
                memcpy(log_history[log_history_head].buffer, entry.buffer, entry.len);
                log_history[log_history_head].buffer[entry.len] = '\0';
                log_history_head = (log_history_head + 1) % LOG_HISTORY_SIZE;
                if (log_history_count < LOG_HISTORY_SIZE) {
                    log_history_count++;
                }
                xSemaphoreGive(history_mutex);
            }
        }
    }
}

static int log_vprintf(const char *fmt, va_list args)
{
    va_list console_args;
    va_copy(console_args, args);
    int printed = previous_vprintf ? previous_vprintf(fmt, console_args) : vprintf(fmt, console_args);
    va_end(console_args);

    if (!log_queue || udp_socket < 0) return printed;

    log_entry_t entry;
    va_list queue_args;
    va_copy(queue_args, args);
    entry.len = vsnprintf(entry.buffer, sizeof(entry.buffer), fmt, queue_args);
    va_end(queue_args);
    if (entry.len > 0 && entry.len < sizeof(entry.buffer)) {
        if (entry.buffer[entry.len - 1] != '\n') {
            if (entry.len + 1 < sizeof(entry.buffer)) {
                entry.buffer[entry.len++] = '\n';
            }
        }
        xQueueSend(log_queue, &entry, 0);
    }
    return printed;
}

esp_err_t net_logging_init(const char *target_ip, uint16_t target_port)
{
    if (init_mutex == NULL) {
        init_mutex = xSemaphoreCreateMutex();
    }
    if (history_mutex == NULL) {
        history_mutex = xSemaphoreCreateMutex();
    }
    xSemaphoreTake(init_mutex, portMAX_DELAY);

    if (log_history == NULL) {
        log_history = heap_caps_calloc(LOG_HISTORY_SIZE, sizeof(*log_history), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    }
    if (log_queue != NULL) {
        xSemaphoreGive(init_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    udp_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (udp_socket < 0) {
        ESP_LOGE(TAG, "Failed to create UDP socket: errno %d", errno);
        xSemaphoreGive(init_mutex);
        return ESP_FAIL;
    }

    memset(&dest_addr, 0, sizeof(dest_addr));
    dest_addr.sin_family = AF_INET;
    dest_addr.sin_port = htons(target_port);
    if (inet_pton(AF_INET, target_ip, &dest_addr.sin_addr) != 1) {
        ESP_LOGE(TAG, "Invalid target IP: %s", target_ip);
        close(udp_socket);
        udp_socket = -1;
        xSemaphoreGive(init_mutex);
        return ESP_ERR_INVALID_ARG;
    }

    log_queue = xQueueCreate(LOG_QUEUE_SIZE, sizeof(log_entry_t));
    if (log_queue == NULL) {
        ESP_LOGE(TAG, "Failed to create log queue");
        close(udp_socket);
        udp_socket = -1;
        xSemaphoreGive(init_mutex);
        return ESP_ERR_NO_MEM;
    }

    BaseType_t result = xTaskCreate(log_task, "net_log", 4096, NULL, 5, &log_task_handle);
    if (result != pdPASS) {
        ESP_LOGE(TAG, "Failed to create log task");
        vQueueDelete(log_queue);
        log_queue = NULL;
        close(udp_socket);
        udp_socket = -1;
        xSemaphoreGive(init_mutex);
        return ESP_ERR_NO_MEM;
    }

    previous_vprintf = esp_log_set_vprintf(log_vprintf);

    ESP_LOGI(TAG, "Network logging started -> %s:%u", target_ip, target_port);
    xSemaphoreGive(init_mutex);
    return ESP_OK;
}

void net_logging_deinit(void)
{
    if (init_mutex == NULL) return;
    xSemaphoreTake(init_mutex, portMAX_DELAY);

    if (log_queue) {
        esp_log_set_vprintf(previous_vprintf ? previous_vprintf : vprintf);
        vTaskDelete(log_task_handle);
        log_task_handle = NULL;
        vQueueDelete(log_queue);
        log_queue = NULL;
    }
    if (udp_socket >= 0) {
        close(udp_socket);
        udp_socket = -1;
    }

    xSemaphoreGive(init_mutex);
}

bool net_logging_is_active(void)
{
    return log_queue != NULL && udp_socket >= 0;
}

size_t net_logging_get_recent(char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size == 0) return 0;
    if (!history_mutex) return 0;

    size_t written = 0;
    if (xSemaphoreTake(history_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return 0;
    }

    size_t start = (log_history_count < LOG_HISTORY_SIZE) ? 0 : log_history_head;
    size_t count = log_history_count;

    for (size_t i = 0; i < count && written < buffer_size - 1; i++) {
        size_t idx = (start + i) % LOG_HISTORY_SIZE;
        size_t entry_len = log_history[idx].len;
        if (written + entry_len < buffer_size - 1) {
            memcpy(buffer + written, log_history[idx].buffer, entry_len);
            written += entry_len;
        } else {
            break;
        }
    }
    buffer[written] = '\0';
    xSemaphoreGive(history_mutex);
    return written;
}

size_t net_logging_get_recent_json(char *buffer, size_t buffer_size)
{
    if (!buffer || buffer_size == 0) return 0;
    if (!history_mutex) return 0;

    if (xSemaphoreTake(history_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return 0;
    }

    size_t written = 0;
    if (buffer_size > 2) {
        buffer[written++] = '[';
    }

    size_t start = (log_history_count < LOG_HISTORY_SIZE) ? 0 : log_history_head;
    size_t count = log_history_count;

    for (size_t i = 0; i < count && written < buffer_size - 2; i++) {
        size_t idx = (start + i) % LOG_HISTORY_SIZE;
        char escaped[LOG_HISTORY_MAX_LEN * 2];
        escape_json(escaped, log_history[idx].buffer, sizeof(escaped));

        int needed = snprintf(NULL, 0, "%s{\"t\":%lu,\"m\":\"%s\"}",
                              (i > 0) ? "," : "",
                              (unsigned long)log_history[idx].timestamp,
                              escaped);

        if (written + needed < buffer_size - 2) {
            written += snprintf(buffer + written, buffer_size - written,
                                "%s{\"t\":%lu,\"m\":\"%s\"}",
                                (i > 0) ? "," : "",
                                (unsigned long)log_history[idx].timestamp,
                                escaped);
        } else {
            break;
        }
    }

    if (written < buffer_size - 1) {
        buffer[written++] = ']';
        buffer[written] = '\0';
    }

    xSemaphoreGive(history_mutex);
    return written;
}
