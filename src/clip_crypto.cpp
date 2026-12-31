#include "clip_crypto.h"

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

bool clip_crypto_seal(psa_key_id_t key, const clip_header_t &header, uint32_t index,
                      const uint8_t *plain, uint32_t length, uint8_t *output, frame_header_t &frame)
{
  uint8_t nonce[NONCE_SIZE], aad[AAD_SIZE];
  clip_frame_nonce(header, index, nonce);
  clip_frame_aad(header, index, length, aad);
  size_t written = 0;
  if (psa_aead_encrypt(key, PSA_ALG_GCM, nonce, sizeof(nonce), aad, sizeof(aad), plain, length,
                       output, length + TAG_SIZE, &written) != PSA_SUCCESS ||
      written != length + TAG_SIZE) return false;
  frame.index = index;
  frame.length = length;
  memcpy(frame.tag, output + length, TAG_SIZE);
  return true;
}

bool clip_crypto_open(psa_key_id_t key, const clip_header_t &header, const frame_header_t &frame,
                      uint8_t *cipher, uint8_t *plain, size_t plain_capacity)
{
  uint8_t nonce[NONCE_SIZE], aad[AAD_SIZE];
  clip_frame_nonce(header, frame.index, nonce);
  clip_frame_aad(header, frame.index, frame.length, aad);
  memcpy(cipher + frame.length, frame.tag, TAG_SIZE);
  size_t written = 0;
  return psa_aead_decrypt(key, PSA_ALG_GCM, nonce, sizeof(nonce), aad, sizeof(aad), cipher,
                          frame.length + TAG_SIZE, plain, plain_capacity, &written) == PSA_SUCCESS &&
         written == frame.length;
}
