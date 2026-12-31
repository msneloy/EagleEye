#include "clip_crypto.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "nvs.h"

#include <cstring>

namespace
{
constexpr char TAG[] = "clip_crypto";
uint8_t encryption_key[16] = {};
}

bool clip_crypto_load_key()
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

psa_key_id_t clip_crypto_open_key()
{
  if (psa_crypto_init() != PSA_SUCCESS) return 0;
  psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
  psa_set_key_bits(&attributes, 128);
  psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
  psa_set_key_algorithm(&attributes, PSA_ALG_GCM);
  psa_key_id_t key = 0;
  const psa_status_t result = psa_import_key(&attributes, encryption_key, sizeof(encryption_key), &key);
  psa_reset_key_attributes(&attributes);
  return result == PSA_SUCCESS ? key : 0;
}

// Encrypts or decrypts in small steps through internal memory. Working on a whole
// picture where it lies, in the slower PSRAM, takes about twice as long.
// The result is the same; without the small buffer it falls back to one step.
static bool run_gcm(psa_aead_operation_t &operation, const uint8_t *input, uint32_t length, uint8_t *output)
{
  constexpr size_t STEP = 4096;
  uint8_t *step = static_cast<uint8_t *>(heap_caps_malloc(STEP, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
  size_t written = 0;
  bool okay = true;
  if (step == nullptr)
    return psa_aead_update(&operation, input, length, output, length, &written) == PSA_SUCCESS && written == length;
  for (uint32_t done = 0; okay && done < length; done += written)
  {
    const size_t count = length - done < STEP ? length - done : STEP;
    memcpy(step, input + done, count);
    okay = psa_aead_update(&operation, step, count, step, STEP, &written) == PSA_SUCCESS && written == count;
    if (okay) memcpy(output + done, step, count);
  }
  heap_caps_free(step);
  return okay;
}

bool clip_crypto_seal(psa_key_id_t key, const clip_header_t &header, uint32_t index,
                      const uint8_t *plain, uint32_t length, uint8_t *output, frame_header_t &frame)
{
  uint8_t nonce[NONCE_SIZE], aad[AAD_SIZE], rest[TAG_SIZE];
  clip_frame_nonce(header, index, nonce);
  clip_frame_aad(header, index, length, aad);
  frame.index = index;
  frame.length = length;
  size_t rest_size = 0, tag_size = 0;
  psa_aead_operation_t operation = PSA_AEAD_OPERATION_INIT;
  const bool okay =
      psa_aead_encrypt_setup(&operation, key, PSA_ALG_GCM) == PSA_SUCCESS &&
      psa_aead_set_nonce(&operation, nonce, sizeof(nonce)) == PSA_SUCCESS &&
      psa_aead_update_ad(&operation, aad, sizeof(aad)) == PSA_SUCCESS &&
      run_gcm(operation, plain, length, output) &&
      psa_aead_finish(&operation, rest, sizeof(rest), &rest_size, frame.tag, TAG_SIZE, &tag_size) == PSA_SUCCESS &&
      rest_size == 0 && tag_size == TAG_SIZE;
  psa_aead_abort(&operation); // does nothing after a finished operation
  return okay;
}

bool clip_crypto_open(psa_key_id_t key, const clip_header_t &header, const frame_header_t &frame,
                      const uint8_t *cipher, uint8_t *plain, size_t plain_capacity)
{
  if (frame.length > plain_capacity) return false;
  uint8_t nonce[NONCE_SIZE], aad[AAD_SIZE], rest[TAG_SIZE];
  clip_frame_nonce(header, frame.index, nonce);
  clip_frame_aad(header, frame.index, frame.length, aad);
  size_t rest_size = 0;
  psa_aead_operation_t operation = PSA_AEAD_OPERATION_INIT;
  const bool okay =
      psa_aead_decrypt_setup(&operation, key, PSA_ALG_GCM) == PSA_SUCCESS &&
      psa_aead_set_nonce(&operation, nonce, sizeof(nonce)) == PSA_SUCCESS &&
      psa_aead_update_ad(&operation, aad, sizeof(aad)) == PSA_SUCCESS &&
      run_gcm(operation, cipher, frame.length, plain) &&
      psa_aead_verify(&operation, rest, sizeof(rest), &rest_size, frame.tag, TAG_SIZE) == PSA_SUCCESS &&
      rest_size == 0;
  psa_aead_abort(&operation);
  return okay;
}
