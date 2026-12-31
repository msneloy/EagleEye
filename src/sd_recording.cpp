#include "sd_recording.h"

#include "clip_crypto.h"
#include "clip_store.h"
#include "frame_hub.h"
#include "frame_pacer.h"
#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "diskio_sdmmc.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "sdmmc_cmd.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

namespace
{
constexpr char TAG[] = "sd_recording";
constexpr char MOUNT_PATH[] = "/sdcard";
constexpr char RECORDINGS_PATH[] = "/sdcard/recordings";
constexpr uint32_t CLIP_SECONDS = 60;
constexpr uint32_t RECORD_FPS = SD_RECORDING_FPS;
constexpr size_t MAX_JPEG_SIZE = 320 * 240 * 2 + 4096;
constexpr uint32_t CAMERA_WAIT_MS = 5000;
constexpr int64_t EARLIEST_CLOCK = 1767225600; // 2026-01-01: earlier means the clock was not set

sdmmc_card_t *card = nullptr;
sdmmc_host_t card_host = {};
sdmmc_slot_config_t card_slot = {};
esp_vfs_fat_mount_config_t mount_config = {};
esp_vfs_fat_mount_config_t explicit_format_mount_config = {};
bool recorder_started = false;
std::atomic<bool> mounted{false};
std::atomic<bool> recording{false};
std::atomic<uint64_t> total_bytes{0};
std::atomic<uint64_t> free_bytes{0};
std::atomic<uint32_t> clip_count{0};
std::atomic<uint32_t> write_bytes_per_second{0};
std::atomic<uint32_t> latest_sequence{0};
std::atomic<uint32_t> oldest_sequence{0};
std::atomic<int64_t> latest_time{0};
std::atomic<int64_t> oldest_time{0};
std::atomic<uint32_t> current_sequence{0};
std::atomic<uint32_t> current_frames{0};
std::atomic<int64_t> current_started_us{0};
std::atomic<bool> format_requested{false};
std::atomic<uint64_t> keep_free_bytes{SD_KEEP_FREE_BYTES};
SemaphoreHandle_t card_operation_mutex = nullptr;

bool write_clip_header(FILE *file, const clip_header_t &header)
{
  uint8_t bytes[CLIP_HEADER_SIZE];
  clip_encode_header(header, bytes);
  return fwrite(bytes, 1, sizeof(bytes), file) == sizeof(bytes);
}

bool encrypt_and_write_frame(FILE *file, psa_key_id_t key, const clip_header_t &header, uint32_t index,
                             const uint8_t *data, size_t length, uint8_t *encrypted)
{
  frame_header_t frame;
  if (!clip_crypto_seal(key, header, index, data, static_cast<uint32_t>(length), encrypted, frame)) return false;
  uint8_t bytes[FRAME_HEADER_SIZE];
  clip_encode_frame_header(frame, bytes);
  return fwrite(bytes, 1, sizeof(bytes), file) == sizeof(bytes) && fwrite(encrypted, 1, length, file) == length;
}

bool clip_path(uint32_t sequence, bool finished, char (&path)[64])
{
  char name[16];
  if (!clip_format_name(sequence, finished, name, sizeof(name))) return false;
  snprintf(path, sizeof(path), "%s/%s", RECORDINGS_PATH, name);
  return true;
}

bool storage_space(uint64_t &available, uint64_t &capacity)
{
  // Not statvfs(): ESP-IDF has only a stub of it, which always fails.
  return esp_vfs_fat_info(MOUNT_PATH, &capacity, &available) == ESP_OK;
}

int64_t clip_time(const FILINFO &info)
{
  struct tm parts = {};
  parts.tm_year = (info.fdate >> 9) + 80;
  parts.tm_mon = ((info.fdate >> 5) & 15) - 1;
  parts.tm_mday = info.fdate & 31;
  parts.tm_hour = info.ftime >> 11;
  parts.tm_min = (info.ftime >> 5) & 63;
  parts.tm_sec = (info.ftime & 31) * 2;
  const int64_t time = mktime(&parts); // no time zone is set, so this is UTC
  return time < EARLIEST_CLOCK ? 0 : time;
}

// Calls visit(sequence, info) for each finished clip. Uses FatFs directly: its
// directory entries already hold size and time, where stat() would search the
// whole directory again for every clip.
template <typename Visitor> bool for_each_clip(Visitor visit)
{
  char path[32];
  snprintf(path, sizeof(path), "%u:/recordings", static_cast<unsigned>(ff_diskio_get_pdrv_card(card)));
  FF_DIR directory;
  if (f_opendir(&directory, path) != FR_OK) return false;
  FILINFO info;
  while (f_readdir(&directory, &info) == FR_OK && info.fname[0] != '\0')
  {
    uint32_t sequence = 0;
    if (clip_parse_name(info.fname, sequence)) visit(sequence, info);
  }
  f_closedir(&directory);
  return true;
}

bool refresh_clip_index()
{
  clip_index_t index;
  int64_t oldest_ended = 0, latest_ended = 0;
  const bool listed = for_each_clip([&](uint32_t sequence, const FILINFO &info) {
    clip_index_add(index, sequence);
    if (sequence == index.oldest) oldest_ended = clip_time(info);
    if (sequence == index.latest) latest_ended = clip_time(info);
  });
  clip_count.store(index.count);
  oldest_sequence.store(index.oldest);
  oldest_time.store(oldest_ended);
  latest_sequence.store(index.latest);
  latest_time.store(latest_ended);
  return listed;
}

clip_index_t current_index() { return {clip_count.load(), oldest_sequence.load(), latest_sequence.load()}; }

// The card, as the retention rule in clip_store.cpp sees it.
class SdCard : public ClipStorage
{
public:
  bool free_bytes(uint64_t &available) override
  {
    uint64_t capacity = 0;
    if (!storage_space(available, capacity)) return false;
    ::free_bytes.store(available);
    total_bytes.store(capacity);
    return true;
  }
  bool index(clip_index_t &index) override
  {
    if (!refresh_clip_index()) return false;
    index = current_index();
    return true;
  }
  bool remove(uint32_t sequence) override
  {
    char path[64];
    if (!clip_path(sequence, true, path) || unlink(path) != 0) return false;
    refresh_clip_index();
    ESP_LOGI(TAG, "Removed oldest clip %s to free card space", path);
    return true;
  }
};

bool make_room()
{
  SdCard storage;
  return clip_make_room(storage, keep_free_bytes.load()) == make_room_t::ready;
}

void remove_incomplete_clips()
{
  DIR *dir = opendir(RECORDINGS_PATH);
  if (dir == nullptr) return;
  struct dirent *entry;
  while ((entry = readdir(dir)) != nullptr)
  {
    if (clip_is_incomplete(entry->d_name))
    {
      char path[300];
      snprintf(path, sizeof(path), "%s/%s", RECORDINGS_PATH, entry->d_name);
      unlink(path);
    }
  }
  closedir(dir);
}

// Records up to CLIP_SECONDS, or until the camera stops or changes resolution
// (a clip has one resolution, stored in its header). last_hub_sequence is the
// newest picture already recorded, and is moved along.
bool record_clip(uint32_t sequence, uint16_t width, uint16_t height, uint32_t &last_hub_sequence)
{
  char temporary_path[64];
  char final_path[64];
  if (!clip_path(sequence, false, temporary_path) || !clip_path(sequence, true, final_path)) return false;
  FILE *file = fopen(temporary_path, "wb+");
  if (file == nullptr) return false;

  clip_header_t header = {{}, width, height, RECORD_FPS};
  esp_fill_random(header.nonce_prefix, sizeof(header.nonce_prefix));
  const psa_key_id_t key = clip_crypto_open_key();
  uint8_t *encrypted = static_cast<uint8_t *>(
      heap_caps_malloc(MAX_JPEG_SIZE + TAG_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (key == 0 || encrypted == nullptr || !write_clip_header(file, header))
  {
    if (encrypted != nullptr) heap_caps_free(encrypted);
    if (key != 0) psa_destroy_key(key);
    fclose(file);
    unlink(temporary_path);
    return false;
  }

  uint32_t frames = 0;
  const int64_t started_us = esp_timer_get_time();
  current_frames.store(0);
  current_started_us.store(started_us);
  current_sequence.store(sequence);
  FramePacer pacer(RECORD_FPS);
  int64_t last_rate_us = started_us;
  long last_rate_offset = ftell(file);
  bool okay = true;
  while (!format_requested.load() &&
         esp_timer_get_time() - started_us < static_cast<int64_t>(CLIP_SECONDS) * 1000000)
  {
    const hub_frame_t *frame = frame_hub_acquire(last_hub_sequence, CAMERA_WAIT_MS);
    if (frame == nullptr) break; // camera lost: keep what was recorded
    const bool same_format = frame->width == width && frame->height == height;
    if (same_format) last_hub_sequence = frame->sequence; // otherwise the next clip starts with it
    const bool wanted = same_format && pacer.take(frame->captured_us);
    if (wanted)
    {
      okay = frame->length <= MAX_JPEG_SIZE &&
             encrypt_and_write_frame(file, key, header, frames, frame->data, frame->length, encrypted);
      if (okay) current_frames.store(++frames);
    }
    frame_hub_release(frame);
    if (!okay || !same_format) break;
    if (!wanted) continue;
    if (frames > 0 && (frames % 10U) == 0U)
    {
      const int64_t rate_now = esp_timer_get_time();
      const long offset_now = ftell(file);
      if (rate_now > last_rate_us && offset_now >= last_rate_offset)
      {
        write_bytes_per_second.store(static_cast<uint32_t>(
            (static_cast<uint64_t>(offset_now - last_rate_offset) * 1000000ULL) /
            static_cast<uint64_t>(rate_now - last_rate_us)));
      }
      last_rate_us = rate_now;
      last_rate_offset = offset_now;
      uint64_t available = 0;
      uint64_t capacity = 0;
      if (storage_space(available, capacity))
      {
        free_bytes.store(available);
        total_bytes.store(capacity);
      }
      if (available < keep_free_bytes.load() && !make_room()) { okay = false; break; }
    }
  }

  current_sequence.store(0);
  okay = fflush(file) == 0 && okay;
  okay = fclose(file) == 0 && okay;
  heap_caps_free(encrypted);
  psa_destroy_key(key);
  if (!okay || frames == 0)
  {
    unlink(temporary_path);
    return false;
  }
  if (rename(temporary_path, final_path) != 0)
  {
    unlink(temporary_path);
    return false;
  }
  refresh_clip_index();
  uint64_t available = 0;
  uint64_t capacity = 0;
  if (storage_space(available, capacity))
  {
    free_bytes.store(available);
    total_bytes.store(capacity);
  }
  ESP_LOGI(TAG, "Saved %s (%lu frames)", final_path, static_cast<unsigned long>(frames));
  return true;
}

void recording_task(void *)
{
  refresh_clip_index();
  uint32_t sequence = clip_next_sequence(current_index());
  uint32_t last_hub_sequence = 0;
  while (true)
  {
    while (format_requested.load())
    {
      recording.store(false);
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (sequence == 0 || sequence > MAX_CLIP_SEQUENCE)
    {
      ESP_LOGE(TAG, "Clip numbers are used up; format the card to start again");
      vTaskDelay(pdMS_TO_TICKS(60000));
      sequence = clip_next_sequence(current_index());
      continue;
    }
    // Do not open a file before there is a new picture to put in it. With the
    // camera off, the hub still holds the last one.
    const hub_frame_t *frame = frame_hub_acquire(last_hub_sequence, 200);
    if (frame == nullptr) continue;
    const uint16_t width = frame->width, height = frame->height;
    frame_hub_release(frame);
    recording.store(true);
    if (!make_room())
    {
      recording.store(false);
      ESP_LOGE(TAG, "No free SD space and no old recording can be removed");
      vTaskDelay(pdMS_TO_TICKS(5000));
      continue;
    }
    if (!record_clip(sequence++, width, height, last_hub_sequence))
    {
      recording.store(false);
      ESP_LOGE(TAG, "Clip write failed; retrying after 5 seconds");
      vTaskDelay(pdMS_TO_TICKS(5000));
      continue;
    }
    recording.store(false);
  }
}
}

// A card that sees DAT3 low when it is first addressed switches to SPI mode, and
// then ignores the SDMMC driver until its power is cut. ESP-IDF holds the pin
// high only in 4-bit mode, so do it here for 1-bit mode.
static void hold_card_in_sd_mode()
{
  gpio_config_t pin = {};
  pin.pin_bit_mask = 1ULL << card_slot.d3;
  pin.mode = GPIO_MODE_OUTPUT;
  gpio_set_level(card_slot.d3, 1); // before the output is on, so it never dips low
  gpio_config(&pin);
}

static esp_err_t mount_card(const esp_vfs_fat_mount_config_t &config)
{
  hold_card_in_sd_mode();
  return esp_vfs_fat_sdmmc_mount(MOUNT_PATH, &card_host, &card_slot, &config, &card);
}

esp_err_t sd_recording_start()
{
  card_operation_mutex = xSemaphoreCreateMutex();
  if (card_operation_mutex == nullptr) return ESP_ERR_NO_MEM;
  card_host = SDMMC_HOST_DEFAULT();
  card_slot = SDMMC_SLOT_CONFIG_DEFAULT();
  card_host.slot = SDMMC_HOST_SLOT_1;
  card_slot.clk = GPIO_NUM_14;
  card_slot.cmd = GPIO_NUM_15;
  card_slot.d0 = GPIO_NUM_2;
  card_slot.d1 = GPIO_NUM_4;
  card_slot.d2 = GPIO_NUM_12;
  card_slot.d3 = GPIO_NUM_13;
  card_slot.width = 1;
  card_slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
  mount_config.format_if_mount_failed = false;
  mount_config.max_files = 6;
  mount_config.allocation_unit_size = 16 * 1024;
  explicit_format_mount_config = mount_config;
  explicit_format_mount_config.format_if_mount_failed = true;
  const esp_err_t result = mount_card(mount_config);
  if (result != ESP_OK)
  {
    ESP_LOGW(TAG, "SD unavailable (not formatted automatically): %s", esp_err_to_name(result));
    return ESP_OK;
  }

  mounted.store(true);
  total_bytes.store(static_cast<uint64_t>(card->csd.capacity) * 512ULL);
  char card_model[9] = {};
  snprintf(card_model, sizeof(card_model), "%.8s", card->cid.name);
  for (size_t i = 0; card_model[i] != '\0'; ++i)
  {
    if (!(card_model[i] >= ' ' && card_model[i] <= '~') ||
        card_model[i] == '"' || card_model[i] == '\\') card_model[i] = '_';
  }
  ESP_LOGI(TAG, "SD card model: %s", card_model);
  if (!clip_crypto_load_key())
  {
    ESP_LOGE(TAG, "Could not load/create SD encryption key in NVS");
    mounted.store(false);
    return ESP_OK;
  }
  ESP_LOGI(TAG, "SD card mounted in 1-bit mode");
  if (mkdir(RECORDINGS_PATH, 0775) != 0 && errno != EEXIST)
  {
    ESP_LOGE(TAG, "Could not create recordings directory");
    mounted.store(false);
    return ESP_OK;
  }
  remove_incomplete_clips();
  if (xTaskCreate(recording_task, "sd_recorder", 8192, nullptr, 3, nullptr) != pdPASS)
  {
    ESP_LOGE(TAG, "Could not create recorder task");
    mounted.store(false);
  }
  else
  {
    recorder_started = true;
  }
  return ESP_OK;
}

esp_err_t sd_recording_format()
{
  if (card_operation_mutex == nullptr || xSemaphoreTake(card_operation_mutex, portMAX_DELAY) != pdTRUE)
    return ESP_ERR_TIMEOUT;
  bool expected = false;
  if (!format_requested.compare_exchange_strong(expected, true))
  {
    xSemaphoreGive(card_operation_mutex);
    return ESP_ERR_INVALID_STATE;
  }
  for (int i = 0; i < 200 && recording.load(); ++i)
  {
    vTaskDelay(pdMS_TO_TICKS(50));
  }
  if (recording.load())
  {
    format_requested.store(false);
    xSemaphoreGive(card_operation_mutex);
    return ESP_ERR_TIMEOUT;
  }

  if (!mounted.load() || card == nullptr)
  {
    ESP_LOGW(TAG, "Initializing or mounting card for user-requested format");
    const esp_err_t mount_result = mount_card(explicit_format_mount_config);
    if (mount_result != ESP_OK)
    {
      ESP_LOGE(TAG, "Could not mount or initialize the card for formatting: %s",
               esp_err_to_name(mount_result));
      format_requested.store(false);
      xSemaphoreGive(card_operation_mutex);
      return mount_result;
    }
    mounted.store(true);
    total_bytes.store(static_cast<uint64_t>(card->csd.capacity) * 512ULL);
  }

  ESP_LOGW(TAG, "Formatting SD card at user request; all files will be erased");
  esp_err_t result = clip_crypto_load_key() ? ESP_OK : ESP_FAIL;
  if (result == ESP_OK) result = esp_vfs_fat_sdcard_format(MOUNT_PATH, card);
  if (result == ESP_OK)
  {
    if (mkdir(RECORDINGS_PATH, 0775) != 0 && errno != EEXIST)
    {
      ESP_LOGE(TAG, "Formatted card but could not recreate recordings directory");
      result = ESP_FAIL;
    }
    refresh_clip_index();
    uint64_t available = 0;
    uint64_t capacity = 0;
    if (storage_space(available, capacity))
    {
      free_bytes.store(available);
      total_bytes.store(capacity);
    }
    ESP_LOGI(TAG, "SD card formatted");
  }
  if (result == ESP_OK && !recorder_started)
  {
    if (xTaskCreate(recording_task, "sd_recorder", 8192, nullptr, 3, nullptr) == pdPASS)
      recorder_started = true;
    else
      ESP_LOGE(TAG, "Formatted card but could not start recorder task");
  }
  format_requested.store(false);
  xSemaphoreGive(card_operation_mutex);
  return result;
}

esp_err_t sd_recording_read_clip(uint32_t sequence, sd_frame_callback_t callback, void *context)
{
  if (!mounted.load() || callback == nullptr || sequence == 0) return ESP_ERR_INVALID_ARG;
  if (card_operation_mutex == nullptr || xSemaphoreTake(card_operation_mutex, portMAX_DELAY) != pdTRUE)
    return ESP_ERR_TIMEOUT;
  char path[64];
  FILE *file = clip_path(sequence, true, path) ? fopen(path, "rb") : nullptr;
  if (file == nullptr)
  {
    xSemaphoreGive(card_operation_mutex);
    return ESP_ERR_NOT_FOUND;
  }

  uint8_t header_bytes[CLIP_HEADER_SIZE];
  clip_header_t header;
  const size_t header_read = fread(header_bytes, 1, sizeof(header_bytes), file);
  const bool valid = clip_decode_header(header_bytes, header_read, header) && header.fps == RECORD_FPS;
  if (!valid)
  {
    fclose(file);
    xSemaphoreGive(card_operation_mutex);
    return ESP_ERR_INVALID_RESPONSE;
  }

  const psa_key_id_t key = clip_crypto_open_key();
  if (key == 0)
  {
    fclose(file);
    xSemaphoreGive(card_operation_mutex);
    return ESP_FAIL;
  }

  uint8_t *encrypted = static_cast<uint8_t *>(heap_caps_malloc(MAX_JPEG_SIZE + TAG_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  uint8_t *plain = static_cast<uint8_t *>(heap_caps_malloc(MAX_JPEG_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  esp_err_t result = ESP_OK;
  if (encrypted == nullptr || plain == nullptr) result = ESP_ERR_NO_MEM;

  while (result == ESP_OK)
  {
    uint8_t frame_bytes[FRAME_HEADER_SIZE];
    frame_header_t frame;
    const size_t frame_read = fread(frame_bytes, 1, sizeof(frame_bytes), file);
    if (frame_read == 0 && feof(file)) break;
    if (!clip_decode_frame_header(frame_bytes, frame_read, MAX_JPEG_SIZE, frame) ||
        fread(encrypted, 1, frame.length, file) != frame.length)
    {
      result = ESP_ERR_INVALID_SIZE;
      break;
    }
    if (!clip_crypto_open(key, header, frame, encrypted, plain, MAX_JPEG_SIZE))
    {
      result = ESP_ERR_INVALID_CRC;
      break;
    }
    result = callback(context, plain, frame.length);
  }

  if (encrypted != nullptr) heap_caps_free(encrypted);
  if (plain != nullptr) heap_caps_free(plain);
  psa_destroy_key(key);
  fclose(file);
  xSemaphoreGive(card_operation_mutex);
  return result;
}

void sd_recording_keep_free(uint64_t bytes) { keep_free_bytes.store(bytes); }

bool sd_recording_has_clip(uint32_t sequence)
{
  if (!mounted.load()) return false;
  char path[64];
  struct stat info = {};
  return clip_path(sequence, true, path) && stat(path, &info) == 0;
}

size_t sd_recording_list(uint32_t before, sd_clip_t *clips, size_t capacity)
{
  if (!mounted.load() || clips == nullptr || capacity == 0) return 0;
  size_t count = 0;
  // Insertion into a short, sorted list: the directory is in no useful order.
  for_each_clip([&](uint32_t sequence, const FILINFO &info) {
    if (sequence >= before || (count == capacity && sequence < clips[count - 1].sequence)) return;
    size_t position = count < capacity ? count++ : capacity - 1;
    for (; position > 0 && clips[position - 1].sequence < sequence; --position) clips[position] = clips[position - 1];
    clips[position] = {sequence, static_cast<uint32_t>(info.fsize), clip_time(info)};
  });
  return count;
}

sd_recording_status_t sd_recording_get_status()
{
  sd_recording_status_t status = {};
  status.mounted = mounted.load();
  status.recording = recording.load();
  if (card != nullptr)
  {
    snprintf(status.model, sizeof(status.model), "%.8s", card->cid.name);
    for (size_t i = 0; status.model[i] != '\0'; ++i)
    {
      if (!(status.model[i] >= ' ' && status.model[i] <= '~') ||
          status.model[i] == '"' || status.model[i] == '\\') status.model[i] = '_';
    }
  }
  status.total_bytes = total_bytes.load();
  status.free_bytes = free_bytes.load();
  status.write_bytes_per_second = write_bytes_per_second.load();
  status.clips = clip_count.load();
  status.latest_sequence = latest_sequence.load();
  status.oldest_sequence = oldest_sequence.load();
  status.latest_time = latest_time.load();
  status.oldest_time = oldest_time.load();
  status.current_sequence = current_sequence.load();
  if (status.current_sequence != 0)
  {
    status.current_seconds = static_cast<uint32_t>((esp_timer_get_time() - current_started_us.load()) / 1000000);
    status.current_frames = current_frames.load();
  }
  return status;
}
