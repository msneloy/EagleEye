// Tests that need the real chip: its crypto hardware, NVS, flash slots, SD card
// and camera. Everything else is tested on a PC, in test/host.
//
// They add two short clips to the SD card and delete none of yours. When this
// image was installed as an update, it never confirms itself and rolls back at
// the end, so the board returns to the firmware it ran before.
//
// The results go to USB and, for a board without a cable, to the console's log
// page (/logs.txt).

#include "app_httpd.h"
#include "clip_crypto.h"
#include "clip_store.h"
#include "device_settings.h"
#include "frame_hub.h"
#include "net_logging.h"
#include "sd_recording.h"
#include "wifi_service.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "unity.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <unistd.h>

// From cred.h, which main.cpp includes.
extern const char *home_ssid, *home_password, *fallback_ssid, *fallback_password;

// Unity prints one character at a time. Copy each finished line to the log.
extern "C" void unityOutputStart(unsigned long) {}
extern "C" void unityOutputFlush(void) { fflush(stdout); }
extern "C" void unityOutputComplete(void) {}
extern "C" void unityOutputChar(unsigned int character)
{
  static char line[200];
  static size_t length = 0;
  putchar(static_cast<int>(character));
  if (character == '\n')
  {
    line[length] = '\0';
    if (length > 0) ESP_LOGI("board_test", "[%s]", line);
    length = 0;
  }
  else if (length < sizeof(line) - 1 && character != '\r') line[length++] = static_cast<char>(character);
}

namespace
{
constexpr uint32_t PICTURE_SIZE = 20000; // about one 640x480 picture
clip_header_t header = {{}, 640, 480, SD_RECORDING_FPS};
bool on_trial = false;

struct sealed_t
{
  uint8_t *plain = static_cast<uint8_t *>(heap_caps_malloc(PICTURE_SIZE, MALLOC_CAP_SPIRAM));
  uint8_t *cipher = static_cast<uint8_t *>(heap_caps_malloc(PICTURE_SIZE + TAG_SIZE, MALLOC_CAP_SPIRAM));
  uint8_t *opened = static_cast<uint8_t *>(heap_caps_malloc(PICTURE_SIZE, MALLOC_CAP_SPIRAM));
  frame_header_t frame = {};
  psa_key_id_t key = clip_crypto_open_key();

  bool seal()
  {
    esp_fill_random(plain, PICTURE_SIZE);
    return key != 0 && clip_crypto_seal(key, header, 3, plain, PICTURE_SIZE, cipher, frame);
  }
  bool open() { return clip_crypto_open(key, header, frame, cipher, opened, PICTURE_SIZE); }
  ~sealed_t()
  {
    psa_destroy_key(key);
    heap_caps_free(plain);
    heap_caps_free(cipher);
    heap_caps_free(opened);
  }
};

void test_device_key_encrypts_and_decrypts()
{
  sealed_t data;
  TEST_ASSERT_TRUE(data.seal());
  TEST_ASSERT_NOT_EQUAL(0, memcmp(data.plain, data.cipher, PICTURE_SIZE));
  TEST_ASSERT_TRUE(data.open());
  TEST_ASSERT_EQUAL_MEMORY(data.plain, data.opened, PICTURE_SIZE);
}

void test_changed_picture_is_refused()
{
  sealed_t data;
  TEST_ASSERT_TRUE(data.seal());
  data.cipher[PICTURE_SIZE / 2] ^= 1; // one bit
  TEST_ASSERT_FALSE(data.open());
}

void test_moved_frame_is_refused()
{
  sealed_t data;
  TEST_ASSERT_TRUE(data.seal());
  data.frame.index = 4;
  TEST_ASSERT_FALSE(data.open());
}

void test_ota_slots_allow_rollback()
{
  const esp_partition_t *running = esp_ota_get_running_partition();
  const esp_partition_t *other = esp_ota_get_next_update_partition(nullptr);
  TEST_ASSERT_NOT_NULL(running);
  TEST_ASSERT_NOT_NULL(other);
  TEST_ASSERT_TRUE(running->address != other->address);
  esp_ota_img_states_t state = ESP_OTA_IMG_UNDEFINED;
  if (esp_ota_get_state_partition(running, &state) != ESP_OK || state != ESP_OTA_IMG_PENDING_VERIFY)
    TEST_IGNORE_MESSAGE("not installed as an update, so there is nothing to roll back");
  on_trial = true;
  TEST_ASSERT_TRUE_MESSAGE(esp_ota_check_rollback_is_possible(), "no confirmed firmware in the other slot");
}

void test_camera_delivers_a_jpeg()
{
  const hub_frame_t *frame = frame_hub_acquire(0, 10000);
  TEST_ASSERT_NOT_NULL_MESSAGE(frame, "no picture within 10 s");
  TEST_ASSERT_GREATER_THAN(1000, frame->length);
  TEST_ASSERT_EQUAL_HEX8(0xff, frame->data[0]);
  TEST_ASSERT_EQUAL_HEX8(0xd8, frame->data[1]);
  TEST_ASSERT_TRUE(frame->width > 0 && frame->height > 0);
  frame_hub_release(frame);
}

struct playback_t
{
  uint32_t frames;
  bool all_jpeg;
};

esp_err_t check_frame(void *context, const uint8_t *jpeg, size_t length, uint32_t)
{
  playback_t &playback = *static_cast<playback_t *>(context);
  ++playback.frames;
  playback.all_jpeg = playback.all_jpeg && length > 2 && jpeg[0] == 0xff && jpeg[1] == 0xd8;
  return ESP_OK;
}

void test_clip_written_to_sd_reads_back()
{
  TEST_ASSERT_EQUAL(ESP_OK, sd_recording_start());
  if (!sd_recording_get_status().mounted) TEST_IGNORE_MESSAGE("no SD card in the slot");
  uint32_t sequence = 0;
  for (int i = 0; i < 100 && sd_recording_get_status().current_frames < 30; ++i) vTaskDelay(pdMS_TO_TICKS(200));
  const sd_recording_status_t writing = sd_recording_get_status();
  sequence = writing.current_sequence;
  TEST_ASSERT_NOT_EQUAL_MESSAGE(0, sequence, "the recorder did not start a clip");
  // With the camera off the recorder closes its clip after five seconds.
  TEST_ASSERT_EQUAL(ESP_OK, frame_hub_suspend());
  for (int i = 0; i < 60 && !sd_recording_has_clip(sequence); ++i) vTaskDelay(pdMS_TO_TICKS(200));
  playback_t playback = {0, true};
  TEST_ASSERT_EQUAL(ESP_OK, sd_recording_read_clip(sequence, check_frame, &playback));
  TEST_ASSERT_GREATER_OR_EQUAL(writing.current_frames, playback.frames);
  TEST_ASSERT_TRUE(playback.all_jpeg);
  // The hub still holds the last picture. It must not become a clip of its own.
  vTaskDelay(pdMS_TO_TICKS(7000));
  TEST_ASSERT_EQUAL(sequence, sd_recording_get_status().latest_sequence);
}

// ---- A full card -----------------------------------------------------------
//
// Really filling the card takes very long. Instead this raises the limit of
// what the recorder keeps free, so that the space there is counts as too little.
// The clips it then deletes are empty ones, numbered below the oldest real clip.

constexpr uint32_t MB = 1024 * 1024;
constexpr uint32_t DECOYS = 5;
constexpr uint32_t DECOY_BYTES = 8 * MB;
uint32_t first_decoy = 0;

void clip_file(uint32_t sequence, char (&path)[48])
{
  char name[16];
  clip_format_name(sequence, true, name, sizeof(name));
  snprintf(path, sizeof(path), "0:/recordings/%s", name);
}

bool make_decoy(uint32_t sequence)
{
  char path[48];
  clip_file(sequence, path);
  static FIL file; // holds a 4 KB buffer: too much for this task's stack
  if (f_open(&file, path, FA_CREATE_NEW | FA_WRITE) != FR_OK) return false;
  // Moving past the end reserves the space without writing to it.
  const bool reserved = f_lseek(&file, DECOY_BYTES) == FR_OK && f_tell(&file) == DECOY_BYTES;
  return f_close(&file) == FR_OK && reserved;
}

// Removes the decoys an interrupted run left, and returns the oldest real clip.
uint32_t oldest_real_clip(const sd_recording_status_t &status)
{
  for (uint32_t sequence = status.oldest_sequence; sequence <= status.latest_sequence; ++sequence)
  {
    char path[48];
    clip_file(sequence, path);
    FILINFO info;
    if (f_stat(path, &info) != FR_OK) continue;
    if (info.fsize != DECOY_BYTES) return sequence;
    f_unlink(path);
  }
  return 0;
}

uint64_t card_free()
{
  uint64_t capacity = 0, available = 0;
  return esp_vfs_fat_info("/sdcard", &capacity, &available) == ESP_OK ? available : 0;
}

void remove_decoys()
{
  sd_recording_keep_free(SD_KEEP_FREE_BYTES);
  if (first_decoy == 0) return;
  for (uint32_t i = 0; i < DECOYS; ++i)
  {
    char path[48];
    clip_file(first_decoy + i, path);
    f_unlink(path);
  }
  first_decoy = 0;
}

bool wait_for_frames(uint32_t sequence, uint32_t frames, uint32_t &slowest_ms)
{
  uint32_t seen = 0;
  int64_t changed_us = esp_timer_get_time();
  const int64_t started_us = changed_us;
  while (esp_timer_get_time() - started_us < 40000000)
  {
    const sd_recording_status_t now = sd_recording_get_status();
    if (now.current_sequence != 0 && (sequence == 0 || now.current_sequence == sequence))
    {
      if (now.current_frames != seen)
      {
        if (seen != 0)
          slowest_ms = std::max(slowest_ms, static_cast<uint32_t>((esp_timer_get_time() - changed_us) / 1000));
        seen = now.current_frames;
        changed_us = esp_timer_get_time();
      }
      if (seen >= frames) return true;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  return false;
}

// Raises the limit until the recorder has deleted clip `last`, and then puts it
// back at once. Left up, the recorder would go on to real clips once the decoys
// are used up. Each decoy is 8 MB, some 200 pictures, so there is time.
bool run_short_until_gone(uint64_t missing_bytes, uint32_t last)
{
  sd_recording_keep_free(card_free() + missing_bytes);
  frame_hub_resume();
  bool gone = false;
  for (int i = 0; i < 400 && !gone; ++i)
  {
    vTaskDelay(pdMS_TO_TICKS(100));
    gone = sd_recording_get_status().oldest_sequence > last;
  }
  sd_recording_keep_free(SD_KEEP_FREE_BYTES);
  return gone;
}

void test_full_card_loses_only_its_oldest_clips()
{
  const sd_recording_status_t before = sd_recording_get_status();
  if (!before.mounted) TEST_IGNORE_MESSAGE("no SD card in the slot");
  TEST_ASSERT_EQUAL(ESP_OK, frame_hub_suspend()); // so that nothing is recorded yet
  vTaskDelay(pdMS_TO_TICKS(7000));
  const uint32_t oldest = oldest_real_clip(before);
  if (oldest <= DECOYS) TEST_IGNORE_MESSAGE("no free numbers below the oldest clip");

  first_decoy = oldest - DECOYS; // from here on tearDown() cleans up
  for (uint32_t i = 0; i < DECOYS; ++i) TEST_ASSERT_TRUE(make_decoy(first_decoy + i));

  // 12 MB short: the recorder has to delete two clips of 8 MB before it starts.
  TEST_ASSERT_TRUE_MESSAGE(run_short_until_gone(12 * MB, first_decoy + 1), "nothing was deleted from a full card");
  uint32_t slowest_ms = 0;
  TEST_ASSERT_TRUE_MESSAGE(wait_for_frames(0, 20, slowest_ms), "nothing was recorded on a full card");
  const uint32_t sequence = sd_recording_get_status().current_sequence;
  TEST_ASSERT_FALSE(sd_recording_has_clip(first_decoy));
  TEST_ASSERT_FALSE(sd_recording_has_clip(first_decoy + 1));
  TEST_ASSERT_TRUE(sd_recording_has_clip(first_decoy + 2));

  // Short again in the middle of a clip: one more has to go, and the clip goes on.
  TEST_ASSERT_TRUE_MESSAGE(run_short_until_gone(2 * MB, first_decoy + 2), "nothing was deleted during a clip");
  slowest_ms = 0;
  TEST_ASSERT_TRUE_MESSAGE(wait_for_frames(sequence, sd_recording_get_status().current_frames + 10, slowest_ms),
                           "the clip stopped when the card filled up");
  TEST_ASSERT_FALSE(sd_recording_has_clip(first_decoy + 2));
  TEST_ASSERT_TRUE(sd_recording_has_clip(first_decoy + 3));
  TEST_ASSERT_TRUE(sd_recording_has_clip(oldest));

  remove_decoys();
  TEST_ASSERT_EQUAL(ESP_OK, frame_hub_suspend());
  vTaskDelay(pdMS_TO_TICKS(7000)); // the recorder closes its clip
  playback_t playback = {0, true};
  TEST_ASSERT_EQUAL(ESP_OK, sd_recording_read_clip(sequence, check_frame, &playback));
  TEST_ASSERT_GREATER_OR_EQUAL(30, playback.frames);
  TEST_ASSERT_TRUE(playback.all_jpeg);
  TEST_ASSERT_TRUE(sd_recording_has_clip(oldest));
}
}

void setUp() {}
void tearDown() { remove_decoys(); } // also after a failed test

extern "C" void app_main()
{
  // If a test hangs, a restart still brings the old firmware back.
  esp_timer_handle_t rescue = nullptr;
  esp_timer_create_args_t rescue_config = {};
  rescue_config.callback = [](void *) { esp_restart(); };
  rescue_config.name = "rescue";
  ESP_ERROR_CHECK(esp_timer_create(&rescue_config, &rescue));
  ESP_ERROR_CHECK(esp_timer_start_once(rescue, 5 * 60 * 1000000LL));

  vTaskDelay(pdMS_TO_TICKS(3000)); // time for the PC to open the serial port
  ESP_ERROR_CHECK(nvs_flash_init());
  ESP_ERROR_CHECK(device_settings_load());
  ESP_ERROR_CHECK(wifi_service_start(home_ssid, home_password, fallback_ssid, fallback_password, "eagleeye-cam"));
  net_logging_init("127.0.0.1", 514); // keeps the log for /logs.txt; sends it nowhere
  ESP_ERROR_CHECK(app_httpd_start(wifi_service_get_password()));
  vTaskPrioritySet(nullptr, 6); // above the recorder and the streams: a test must not wait for them
  UNITY_BEGIN();
  ESP_ERROR_CHECK(clip_crypto_load_key() ? ESP_OK : ESP_FAIL);
  RUN_TEST(test_device_key_encrypts_and_decrypts);
  RUN_TEST(test_changed_picture_is_refused);
  RUN_TEST(test_moved_frame_is_refused);
  RUN_TEST(test_ota_slots_allow_rollback);
  ESP_ERROR_CHECK(frame_hub_start());
  RUN_TEST(test_camera_delivers_a_jpeg);
  RUN_TEST(test_clip_written_to_sd_reads_back);
  RUN_TEST(test_full_card_loses_only_its_oldest_clips);
  UNITY_END();

  if (on_trial)
  {
    frame_hub_suspend(); // writing flash with the camera on hangs the chip
    vTaskDelay(pdMS_TO_TICKS(30000)); // time to read the results from the console
    esp_ota_mark_app_invalid_rollback_and_reboot();
  }
}
