#include "sd_recording.h"

#include "frame_hub.h"
#include "frame_pacer.h"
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
#include "nvs.h"
#include "psa/crypto.h"

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace
{
constexpr char TAG[] = "sd_recording";
constexpr char MOUNT_PATH[] = "/sdcard";
constexpr char RECORDINGS_PATH[] = "/sdcard/recordings";
constexpr uint32_t CLIP_SECONDS = 60;
constexpr uint32_t RECORD_FPS = SD_RECORDING_FPS;
constexpr uint32_t MAX_DIMENSION = 1600; // the OV2640's largest picture
constexpr size_t MAX_JPEG_SIZE = 320 * 240 * 2 + 4096;
constexpr uint32_t CAMERA_WAIT_MS = 5000;
constexpr int64_t EARLIEST_CLOCK = 1767225600; // 2026-01-01: earlier means the clock was not set
constexpr uint64_t KEEP_FREE_BYTES = 80ULL * 1024ULL * 1024ULL;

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
uint8_t encryption_key[16] = {};
SemaphoreHandle_t card_operation_mutex = nullptr;

void write_u32(FILE *file, uint32_t value)
{
  const uint8_t bytes[] = {static_cast<uint8_t>(value),
                           static_cast<uint8_t>(value >> 8),
                           static_cast<uint8_t>(value >> 16),
                           static_cast<uint8_t>(value >> 24)};
  fwrite(bytes, sizeof(bytes), 1, file);
}

bool read_u32(FILE *file, uint32_t &value)
{
  uint8_t bytes[4];
  if (fread(bytes, 1, sizeof(bytes), file) != sizeof(bytes)) return false;
  value = static_cast<uint32_t>(bytes[0]) |
          (static_cast<uint32_t>(bytes[1]) << 8) |
          (static_cast<uint32_t>(bytes[2]) << 16) |
          (static_cast<uint32_t>(bytes[3]) << 24);
  return true;
}

void write_fourcc(FILE *file, const char *value)
{
  fwrite(value, 1, 4, file);
}

bool load_or_create_key()
{
  nvs_handle_t storage;
  esp_err_t result = nvs_open("eagleeye", NVS_READWRITE, &storage);
  if (result != ESP_OK) return false;
  size_t size = sizeof(encryption_key);
  result = nvs_get_blob(storage, "sd_key", encryption_key, &size);
  if (result == ESP_ERR_NVS_NOT_FOUND)
  {
    esp_fill_random(encryption_key, sizeof(encryption_key));
    result = nvs_set_blob(storage, "sd_key", encryption_key, sizeof(encryption_key));
    if (result == ESP_OK) result = nvs_commit(storage);
    if (result == ESP_OK) ESP_LOGW(TAG, "Created device-bound AES-128 SD key in NVS");
  }
  nvs_close(storage);
  return result == ESP_OK && size == sizeof(encryption_key);
}

psa_key_id_t import_recording_key()
{
  if (psa_crypto_init() != PSA_SUCCESS) return 0;
  psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
  psa_set_key_bits(&attributes, 128);
  psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
  psa_set_key_algorithm(&attributes, PSA_ALG_GCM);
  psa_key_id_t key = 0;
  const psa_status_t result = psa_import_key(&attributes, encryption_key,
                                              sizeof(encryption_key), &key);
  psa_reset_key_attributes(&attributes);
  return result == PSA_SUCCESS ? key : 0;
}

bool write_clip_header(FILE *file, const uint8_t nonce_prefix[8], uint32_t width, uint32_t height)
{
  write_fourcc(file, "EEC1");
  fwrite(nonce_prefix, 1, 8, file);
  write_u32(file, width);
  write_u32(file, height);
  write_u32(file, RECORD_FPS);
  return !ferror(file);
}

void put_u32(uint8_t *bytes, uint32_t value)
{
  for (int i = 0; i < 4; ++i) bytes[i] = static_cast<uint8_t>(value >> (8 * i));
}

// The frame's position, length and the clip's format are authenticated along
// with the picture, so frames cannot be reordered or relabelled.
void build_nonce_and_aad(const uint8_t nonce_prefix[8], uint32_t index, uint32_t length,
                         uint32_t width, uint32_t height, uint8_t (&nonce)[12], uint8_t (&aad)[20])
{
  memcpy(nonce, nonce_prefix, 8);
  put_u32(nonce + 8, index);
  put_u32(aad, index);
  put_u32(aad + 4, length);
  put_u32(aad + 8, width);
  put_u32(aad + 12, height);
  put_u32(aad + 16, RECORD_FPS);
}

bool encrypt_and_write_frame(FILE *file, psa_key_id_t key,
                             const uint8_t nonce_prefix[8], uint32_t frame_index,
                             uint32_t width, uint32_t height, const uint8_t *data, size_t length, uint8_t *encrypted)
{
  if (length > UINT32_MAX) return false;
  uint8_t nonce[12];
  uint8_t aad[20];
  build_nonce_and_aad(nonce_prefix, frame_index, static_cast<uint32_t>(length), width, height, nonce, aad);
  size_t encrypted_length = 0;
  if (psa_aead_encrypt(key, PSA_ALG_GCM, nonce, sizeof(nonce), aad, sizeof(aad),
                       data, length, encrypted, length + 16, &encrypted_length) != PSA_SUCCESS ||
      encrypted_length != length + 16)
  {
    return false;
  }
  write_u32(file, frame_index);
  write_u32(file, static_cast<uint32_t>(length));
  if (fwrite(encrypted + length, 1, 16, file) != 16) return false;
  if (fwrite(encrypted, 1, length, file) != length) return false;
  return !ferror(file);
}

bool storage_space(uint64_t &available, uint64_t &capacity)
{
  struct statvfs info = {};
  if (statvfs(MOUNT_PATH, &info) != 0) return false;
  available = static_cast<uint64_t>(info.f_bavail) * info.f_frsize;
  capacity = static_cast<uint64_t>(info.f_blocks) * info.f_frsize;
  return true;
}

bool parse_clip_name(const char *name, uint32_t &sequence)
{
  unsigned parsed = 0;
  char suffix[8] = {};
  if (sscanf(name, "REC%6u.%7s", &parsed, suffix) != 2 || strcmp(suffix, "EEC") != 0) return false;
  sequence = parsed;
  return true;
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
    if (parse_clip_name(info.fname, sequence)) visit(sequence, info);
  }
  f_closedir(&directory);
  return true;
}

void refresh_clip_index()
{
  uint32_t count = 0, oldest = UINT32_MAX, latest = 0;
  int64_t oldest_ended = 0, latest_ended = 0;
  for_each_clip([&](uint32_t sequence, const FILINFO &info) {
    ++count;
    if (sequence < oldest) { oldest = sequence; oldest_ended = clip_time(info); }
    if (sequence > latest) { latest = sequence; latest_ended = clip_time(info); }
  });
  clip_count.store(count);
  oldest_sequence.store(count == 0 ? 0 : oldest);
  oldest_time.store(oldest_ended);
  latest_sequence.store(latest);
  latest_time.store(latest_ended);
}

bool delete_oldest_recording()
{
  refresh_clip_index();
  if (clip_count.load() == 0) return false;
  const unsigned long oldest = oldest_sequence.load();
  char path[64];
  snprintf(path, sizeof(path), "%s/REC%06lu.EEC", RECORDINGS_PATH, oldest);
  if (unlink(path) != 0) return false;
  refresh_clip_index();
  ESP_LOGI(TAG, "Removed oldest clip %s to free card space", path);
  return true;
}

bool make_room()
{
  uint64_t available = 0;
  uint64_t capacity = 0;
  if (!storage_space(available, capacity)) return false;
  while (available < KEEP_FREE_BYTES)
  {
    if (!delete_oldest_recording() || !storage_space(available, capacity)) return false;
  }
  free_bytes.store(available);
  total_bytes.store(capacity);
  return true;
}

void remove_incomplete_clips()
{
  DIR *dir = opendir(RECORDINGS_PATH);
  if (dir == nullptr) return;
  struct dirent *entry;
  while ((entry = readdir(dir)) != nullptr)
  {
    const size_t length = strlen(entry->d_name);
    if (length > 4 && strcmp(entry->d_name + length - 4, ".TMP") == 0)
    {
      char path[300];
      snprintf(path, sizeof(path), "%s/%s", RECORDINGS_PATH, entry->d_name);
      unlink(path);
    }
  }
  closedir(dir);
}

// Records up to CLIP_SECONDS, or until the camera stops or changes resolution
// (a clip has one resolution, stored in its header).
bool record_clip(uint32_t sequence, uint16_t width, uint16_t height)
{
  char temporary_path[64];
  char final_path[64];
  snprintf(temporary_path, sizeof(temporary_path), "%s/REC%06lu.TMP", RECORDINGS_PATH,
           static_cast<unsigned long>(sequence));
  snprintf(final_path, sizeof(final_path), "%s/REC%06lu.EEC", RECORDINGS_PATH,
           static_cast<unsigned long>(sequence));
  FILE *file = fopen(temporary_path, "wb+");
  if (file == nullptr) return false;

  uint8_t nonce_prefix[8];
  esp_fill_random(nonce_prefix, sizeof(nonce_prefix));
  const psa_key_id_t key = import_recording_key();
  uint8_t *encrypted = static_cast<uint8_t *>(
      heap_caps_malloc(MAX_JPEG_SIZE + 16, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (key == 0 || encrypted == nullptr || !write_clip_header(file, nonce_prefix, width, height))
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
  uint32_t last_hub_sequence = 0;
  FramePacer pacer(RECORD_FPS);
  int64_t last_rate_us = started_us;
  long last_rate_offset = ftell(file);
  bool okay = true;
  while (!format_requested.load() &&
         esp_timer_get_time() - started_us < static_cast<int64_t>(CLIP_SECONDS) * 1000000)
  {
    const hub_frame_t *frame = frame_hub_acquire(last_hub_sequence, CAMERA_WAIT_MS);
    if (frame == nullptr) break; // camera lost: keep what was recorded
    last_hub_sequence = frame->sequence;
    const bool same_format = frame->width == width && frame->height == height;
    const bool wanted = same_format && pacer.take(frame->captured_us);
    if (wanted)
    {
      okay = frame->length <= MAX_JPEG_SIZE &&
             encrypt_and_write_frame(file, key, nonce_prefix, frames, width, height,
                                     frame->data, frame->length, encrypted);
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
      if (available < KEEP_FREE_BYTES && !make_room()) { okay = false; break; }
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
  uint32_t sequence = latest_sequence.load() + 1;
  while (true)
  {
    while (format_requested.load())
    {
      recording.store(false);
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    // Do not open a file before there is something to put in it.
    const hub_frame_t *frame = frame_hub_acquire(0, 0);
    if (frame == nullptr)
    {
      vTaskDelay(pdMS_TO_TICKS(200));
      continue;
    }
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
    if (!record_clip(sequence++, width, height))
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
  const esp_err_t result = esp_vfs_fat_sdmmc_mount(MOUNT_PATH, &card_host, &card_slot,
                                                   &mount_config, &card);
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
  if (!load_or_create_key())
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
    const esp_err_t mount_result = esp_vfs_fat_sdmmc_mount(
        MOUNT_PATH, &card_host, &card_slot, &explicit_format_mount_config, &card);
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
  esp_err_t result = load_or_create_key() ? ESP_OK : ESP_FAIL;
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
  snprintf(path, sizeof(path), "%s/REC%06lu.EEC", RECORDINGS_PATH,
           static_cast<unsigned long>(sequence));
  FILE *file = fopen(path, "rb");
  if (file == nullptr)
  {
    xSemaphoreGive(card_operation_mutex);
    return ESP_ERR_NOT_FOUND;
  }

  char magic[4];
  uint8_t nonce_prefix[8];
  uint32_t width = 0, height = 0, fps = 0;
  bool valid = fread(magic, 1, sizeof(magic), file) == sizeof(magic) &&
               memcmp(magic, "EEC1", 4) == 0 &&
               fread(nonce_prefix, 1, sizeof(nonce_prefix), file) == sizeof(nonce_prefix) &&
               read_u32(file, width) && read_u32(file, height) && read_u32(file, fps) &&
               width > 0 && width <= MAX_DIMENSION && height > 0 && height <= MAX_DIMENSION &&
               fps == RECORD_FPS;
  if (!valid)
  {
    fclose(file);
    xSemaphoreGive(card_operation_mutex);
    return ESP_ERR_INVALID_RESPONSE;
  }

  const psa_key_id_t key = import_recording_key();
  if (key == 0)
  {
    fclose(file);
    xSemaphoreGive(card_operation_mutex);
    return ESP_FAIL;
  }

  uint8_t *encrypted = static_cast<uint8_t *>(heap_caps_malloc(MAX_JPEG_SIZE + 16, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  uint8_t *plain = static_cast<uint8_t *>(heap_caps_malloc(MAX_JPEG_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  esp_err_t result = ESP_OK;
  if (encrypted == nullptr || plain == nullptr) result = ESP_ERR_NO_MEM;

  while (result == ESP_OK)
  {
    uint32_t index = 0, length = 0;
    uint8_t index_bytes[4];
    const size_t index_read = fread(index_bytes, 1, sizeof(index_bytes), file);
    if (index_read == 0 && feof(file)) break;
    if (index_read != sizeof(index_bytes) || !read_u32(file, length) ||
        length == 0 || length > MAX_JPEG_SIZE)
    {
      result = ESP_ERR_INVALID_SIZE;
      break;
    }
    index = static_cast<uint32_t>(index_bytes[0]) |
            (static_cast<uint32_t>(index_bytes[1]) << 8) |
            (static_cast<uint32_t>(index_bytes[2]) << 16) |
            (static_cast<uint32_t>(index_bytes[3]) << 24);
    uint8_t tag[16];
    if (fread(tag, 1, sizeof(tag), file) != sizeof(tag) ||
        fread(encrypted, 1, length, file) != length)
    {
      result = ESP_ERR_INVALID_SIZE;
      break;
    }

    uint8_t nonce[12];
    uint8_t aad[20];
    build_nonce_and_aad(nonce_prefix, index, length, width, height, nonce, aad);
    memcpy(encrypted + length, tag, sizeof(tag));
    size_t plain_length = 0;
    if (psa_aead_decrypt(key, PSA_ALG_GCM, nonce, sizeof(nonce), aad, sizeof(aad),
                         encrypted, length + sizeof(tag), plain, MAX_JPEG_SIZE,
                         &plain_length) != PSA_SUCCESS || plain_length != length)
    {
      result = ESP_ERR_INVALID_CRC;
      break;
    }
    result = callback(context, plain, length);
  }

  if (encrypted != nullptr) heap_caps_free(encrypted);
  if (plain != nullptr) heap_caps_free(plain);
  psa_destroy_key(key);
  fclose(file);
  xSemaphoreGive(card_operation_mutex);
  return result;
}

bool sd_recording_has_clip(uint32_t sequence)
{
  if (!mounted.load()) return false;
  char path[64];
  snprintf(path, sizeof(path), "%s/REC%06lu.EEC", RECORDINGS_PATH, static_cast<unsigned long>(sequence));
  struct stat info = {};
  return stat(path, &info) == 0;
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
