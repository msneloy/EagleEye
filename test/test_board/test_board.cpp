// Tests that need the real chip: its crypto hardware, NVS, flash slots, SD card
// and camera. Everything else is tested on a PC, in test/host.
//
// They add one short clip to the SD card and delete nothing. When this image
// was installed as an update, it never confirms itself and rolls back at the
// end, so the board returns to the firmware it ran before.

#include "clip_crypto.h"
#include "device_settings.h"
#include "frame_hub.h"
#include "sd_recording.h"

#include "esp_heap_caps.h"
#include "esp_ota_ops.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "unity.h"

#include <cstring>

void setUp() {}
void tearDown() {}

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

esp_err_t check_frame(void *context, const uint8_t *jpeg, size_t length)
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
}

extern "C" void app_main()
{
  vTaskDelay(pdMS_TO_TICKS(3000)); // time for the PC to open the serial port
  UNITY_BEGIN();
  ESP_ERROR_CHECK(nvs_flash_init());
  ESP_ERROR_CHECK(device_settings_load());
  ESP_ERROR_CHECK(clip_crypto_load_key() ? ESP_OK : ESP_FAIL);
  RUN_TEST(test_device_key_encrypts_and_decrypts);
  RUN_TEST(test_changed_picture_is_refused);
  RUN_TEST(test_moved_frame_is_refused);
  RUN_TEST(test_ota_slots_allow_rollback);
  ESP_ERROR_CHECK(frame_hub_start());
  RUN_TEST(test_camera_delivers_a_jpeg);
  RUN_TEST(test_clip_written_to_sd_reads_back);
  UNITY_END();

  if (on_trial)
  {
    frame_hub_suspend(); // writing flash with the camera on hangs the chip
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_ota_mark_app_invalid_rollback_and_reboot();
  }
}
