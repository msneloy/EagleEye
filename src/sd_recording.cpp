#include "sd_recording.h"

#include "camera_service.h"
#include "driver/sdmmc_host.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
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
constexpr uint32_t RECORD_FPS = 10;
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

bool write_clip_header(FILE *file, const uint8_t nonce_prefix[8])
{
  write_fourcc(file, "EEC1");
  fwrite(nonce_prefix, 1, 8, file);
  write_u32(file, 320);
  write_u32(file, 240);
  write_u32(file, RECORD_FPS);
  return !ferror(file);
}

bool encrypt_and_write_frame(FILE *file, psa_key_id_t key,
                             const uint8_t nonce_prefix[8], uint32_t frame_index,
                             const uint8_t *data, size_t length, uint8_t *encrypted)
{
  if (length > UINT32_MAX) return false;
  uint8_t nonce[12];
  uint8_t aad[20];
  memcpy(nonce, nonce_prefix, 8);
  aad[0] = static_cast<uint8_t>(frame_index);
  aad[1] = static_cast<uint8_t>(frame_index >> 8);
  aad[2] = static_cast<uint8_t>(frame_index >> 16);
  aad[3] = static_cast<uint8_t>(frame_index >> 24);
  aad[4] = static_cast<uint8_t>(length);
  aad[5] = static_cast<uint8_t>(length >> 8);
  aad[6] = static_cast<uint8_t>(length >> 16);
  aad[7] = static_cast<uint8_t>(length >> 24);
  memcpy(nonce + 8, aad, 4);
  aad[8] = 64; aad[9] = 1; aad[10] = 0; aad[11] = 0; // 320 px
  aad[12] = 240; aad[13] = 0; aad[14] = 0; aad[15] = 0;
  aad[16] = RECORD_FPS; aad[17] = 0; aad[18] = 0; aad[19] = 0;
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

uint32_t count_recordings(uint32_t *largest_sequence)
{
  DIR *dir = opendir(RECORDINGS_PATH);
  if (dir == nullptr) return 0;
  uint32_t count = 0;
  uint32_t largest = 0;
  struct dirent *entry;
  while ((entry = readdir(dir)) != nullptr)
  {
    unsigned sequence = 0;
    char suffix[8] = {};
    if (sscanf(entry->d_name, "REC%6u.%7s", &sequence, suffix) == 2 &&
        strcmp(suffix, "EEC") == 0)
    {
      ++count;
      if (sequence > largest) largest = sequence;
    }
  }
  closedir(dir);
  if (largest_sequence != nullptr) *largest_sequence = largest;
  return count;
}

bool delete_oldest_recording()
{
  DIR *dir = opendir(RECORDINGS_PATH);
  if (dir == nullptr) return false;
  uint32_t oldest = UINT32_MAX;
  char oldest_name[24] = {};
  struct dirent *entry;
  while ((entry = readdir(dir)) != nullptr)
  {
    unsigned sequence = 0;
    char suffix[8] = {};
    if (sscanf(entry->d_name, "REC%6u.%7s", &sequence, suffix) == 2 &&
        strcmp(suffix, "EEC") == 0 && sequence < oldest)
    {
      oldest = sequence;
      strlcpy(oldest_name, entry->d_name, sizeof(oldest_name));
    }
  }
  closedir(dir);
  if (oldest_name[0] == '\0') return false;
  char path[64];
  snprintf(path, sizeof(path), "%s/%s", RECORDINGS_PATH, oldest_name);
  if (unlink(path) != 0) return false;
  clip_count.store(count_recordings(nullptr));
  ESP_LOGI(TAG, "Removed oldest clip %s to free card space", oldest_name);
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

bool record_clip(uint32_t sequence)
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
  constexpr size_t MAX_JPEG_SIZE = 320 * 240 * 2 + 4096;
  uint8_t *encrypted = static_cast<uint8_t *>(
      heap_caps_malloc(MAX_JPEG_SIZE + 16, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
  if (key == 0 || encrypted == nullptr || !write_clip_header(file, nonce_prefix))
  {
    if (encrypted != nullptr) heap_caps_free(encrypted);
    if (key != 0) psa_destroy_key(key);
    fclose(file);
    unlink(temporary_path);
    return false;
  }

  uint32_t frames = 0;
  const int64_t started_us = esp_timer_get_time();
  int64_t last_frame_us = 0;
  int64_t last_rate_us = started_us;
  long last_rate_offset = ftell(file);
  bool okay = true;
  while (!format_requested.load() &&
         esp_timer_get_time() - started_us < static_cast<int64_t>(CLIP_SECONDS) * 1000000)
  {
    camera_fb_t *frame = camera_service_get_frame();
    if (frame == nullptr) { vTaskDelay(pdMS_TO_TICKS(10)); continue; }
    const int64_t now = esp_timer_get_time();
    if (frame->format == PIXFORMAT_JPEG &&
        (last_frame_us == 0 || now - last_frame_us >= 1000000 / RECORD_FPS))
    {
      okay = frame->len <= MAX_JPEG_SIZE &&
             encrypt_and_write_frame(file, key, nonce_prefix, frames,
                                     frame->buf, frame->len, encrypted);
      if (okay)
      {
        ++frames;
        last_frame_us = now;
      }
    }
    camera_service_return_frame(frame);
    if (!okay) break;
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
  clip_count.store(count_recordings(nullptr));
  latest_sequence.store(sequence);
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
  uint32_t largest_sequence = 0;
  clip_count.store(count_recordings(&largest_sequence));
  latest_sequence.store(largest_sequence);
  uint32_t sequence = largest_sequence + 1;
  while (true)
  {
    while (format_requested.load())
    {
      recording.store(false);
      vTaskDelay(pdMS_TO_TICKS(100));
    }
    recording.store(true);
    if (!make_room())
    {
      recording.store(false);
      ESP_LOGE(TAG, "No free SD space and no old recording can be removed");
      vTaskDelay(pdMS_TO_TICKS(5000));
      continue;
    }
    if (!record_clip(sequence++))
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
    clip_count.store(0);
    latest_sequence.store(0);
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
               width == 320 && height == 240 && fps == RECORD_FPS;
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

  constexpr size_t MAX_JPEG_SIZE = 320 * 240 * 2 + 4096;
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
    memcpy(nonce, nonce_prefix, 8);
    aad[0] = static_cast<uint8_t>(index);
    aad[1] = static_cast<uint8_t>(index >> 8);
    aad[2] = static_cast<uint8_t>(index >> 16);
    aad[3] = static_cast<uint8_t>(index >> 24);
    aad[4] = static_cast<uint8_t>(length);
    aad[5] = static_cast<uint8_t>(length >> 8);
    aad[6] = static_cast<uint8_t>(length >> 16);
    aad[7] = static_cast<uint8_t>(length >> 24);
    memcpy(nonce + 8, aad, 4);
    aad[8] = 64; aad[9] = 1; aad[10] = 0; aad[11] = 0;
    aad[12] = 240; aad[13] = 0; aad[14] = 0; aad[15] = 0;
    aad[16] = RECORD_FPS; aad[17] = 0; aad[18] = 0; aad[19] = 0;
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
  return status;
}
