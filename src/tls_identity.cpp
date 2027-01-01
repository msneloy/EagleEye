#include "tls_identity.h"

#include "esp_log.h"
#include "esp_random.h"
#include "nvs.h"
#include "wifi_service.h"
#include "psa/crypto.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "mbedtls/x509_crt.h"
#include "lwip/inet.h"

#include <cstring>

namespace
{
constexpr char TAG[] = "tls_identity";
constexpr size_t CERT_CAPACITY = 4096;
constexpr size_t KEY_CAPACITY = 2048;
unsigned char certificate_pem[CERT_CAPACITY];
unsigned char private_key_pem[KEY_CAPACITY];
size_t certificate_length = 0;
size_t private_key_length = 0;

bool generate_identity()
{
  mbedtls_pk_context key;
  mbedtls_x509write_cert crt;
  mbedtls_pk_init(&key);
  mbedtls_x509write_crt_init(&crt);

  bool okay = true;
  psa_status_t psa_result = psa_crypto_init();
  if (psa_result != PSA_SUCCESS)
  {
    ESP_LOGE(TAG, "PSA crypto initialization failed: %ld", static_cast<long>(psa_result));
    okay = false;
  }
  psa_key_id_t key_id = 0;
  psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
  psa_set_key_type(&attributes, PSA_KEY_TYPE_ECC_KEY_PAIR(PSA_ECC_FAMILY_SECP_R1));
  psa_set_key_bits(&attributes, 256);
  psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_SIGN_HASH | PSA_KEY_USAGE_EXPORT);
  psa_set_key_algorithm(&attributes, PSA_ALG_ECDSA(PSA_ALG_SHA_256));
  if (okay)
  {
    psa_result = psa_generate_key(&attributes, &key_id);
    if (psa_result != PSA_SUCCESS)
    {
      ESP_LOGE(TAG, "ECDSA P-256 key generation failed: %ld", static_cast<long>(psa_result));
      okay = false;
    }
  }
  if (okay)
  {
    const int result = mbedtls_pk_copy_from_psa(key_id, &key);
    if (result != 0)
    {
      ESP_LOGE(TAG, "Could not export ECDSA key for TLS certificate: -0x%04x",
               static_cast<unsigned>(-result));
      okay = false;
    }
  }
  psa_reset_key_attributes(&attributes);
  unsigned char serial[8] = {};
  if (okay)
  {
    psa_result = psa_generate_random(serial, sizeof(serial));
    if (psa_result != PSA_SUCCESS)
    {
      ESP_LOGE(TAG, "Certificate serial generation failed: %ld", static_cast<long>(psa_result));
      okay = false;
    }
  }
  serial[0] &= 0x7f; // DER requires a positive certificate serial number.
  if (serial[0] == 0 && serial[1] == 0 && serial[2] == 0 && serial[3] == 0 &&
      serial[4] == 0 && serial[5] == 0 && serial[6] == 0 && serial[7] == 0) serial[7] = 1;
  if (okay)
  {
    mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
    mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
    mbedtls_x509write_crt_set_subject_key(&crt, &key);
    mbedtls_x509write_crt_set_issuer_key(&crt, &key);
    const int serial_result = mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial));
    const int subject_result = serial_result == 0 ?
        mbedtls_x509write_crt_set_subject_name(&crt, "CN=EagleEye Camera,O=EagleEye") : serial_result;
    const int issuer_result = subject_result == 0 ?
        mbedtls_x509write_crt_set_issuer_name(&crt, "CN=EagleEye Camera,O=EagleEye") : subject_result;
    const int validity_result = issuer_result == 0 ?
        mbedtls_x509write_crt_set_validity(&crt, "20200101000000", "20400101000000") : issuer_result;
    const int constraints_result = validity_result == 0 ?
        mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1) : validity_result;
    const int usage_result = constraints_result == 0 ?
        mbedtls_x509write_crt_set_key_usage(&crt, MBEDTLS_X509_KU_DIGITAL_SIGNATURE) : constraints_result;
    const int ski_result = usage_result == 0 ?
        mbedtls_x509write_crt_set_subject_key_identifier(&crt) : usage_result;
    const int aki_result = ski_result == 0 ?
        mbedtls_x509write_crt_set_authority_key_identifier(&crt) : ski_result;
    okay = aki_result == 0;
    if (!okay) ESP_LOGE(TAG, "Certificate metadata setup failed: -0x%04x",
                        static_cast<unsigned>(-aki_result));
    uint32_t local_ip = wifi_service_get_local_ipv4();
    uint8_t local_ip_bytes[sizeof(local_ip)] = {};
    // esp_netif stores IPv4 addresses in network byte order. Preserve that
    // byte order in the certificate's iPAddress subject alternative name.
    std::memcpy(local_ip_bytes, &local_ip, sizeof(local_ip_bytes));
    mbedtls_x509_san_list san = {};
    san.node.type = MBEDTLS_X509_SAN_IP_ADDRESS;
    san.node.san.unstructured_name.tag = MBEDTLS_ASN1_OCTET_STRING;
    san.node.san.unstructured_name.len = sizeof(local_ip);
    san.node.san.unstructured_name.p = const_cast<unsigned char *>(local_ip_bytes);
    if (okay && local_ip == 0)
    {
      ESP_LOGE(TAG, "Cannot create TLS certificate without a local IPv4 address");
      okay = false;
    }
    if (okay)
    {
      const int result = mbedtls_x509write_crt_set_subject_alternative_name(&crt, &san);
      if (result != 0)
      {
        ESP_LOGE(TAG, "TLS certificate IP SAN failed: -0x%04x", static_cast<unsigned>(-result));
        okay = false;
      }
    }
    if (okay)
    {
      const int result = mbedtls_x509write_crt_pem(&crt, certificate_pem, sizeof(certificate_pem));
      if (result != 0)
      {
        ESP_LOGE(TAG, "TLS certificate PEM generation failed: -0x%04x", static_cast<unsigned>(-result));
        okay = false;
      }
    }
    if (okay)
    {
      const int result = mbedtls_pk_write_key_pem(&key, private_key_pem, sizeof(private_key_pem));
      if (result != 0)
      {
        ESP_LOGE(TAG, "TLS private key PEM generation failed: -0x%04x", static_cast<unsigned>(-result));
        okay = false;
      }
    }
  }

  if (okay)
  {
    certificate_length = strlen(reinterpret_cast<const char *>(certificate_pem)) + 1;
    private_key_length = strlen(reinterpret_cast<const char *>(private_key_pem)) + 1;
  }
  mbedtls_x509write_crt_free(&crt);
  mbedtls_pk_free(&key);
  if (key_id != 0) psa_destroy_key(key_id);
  return okay;
}

esp_err_t tls_identity_forget_impl()
{
  nvs_handle_t storage;
  esp_err_t result = nvs_open("eagle_tls", NVS_READWRITE, &storage);
  if (result != ESP_OK) return result;
  nvs_erase_key(storage, "cert");
  nvs_erase_key(storage, "key");
  result = nvs_commit(storage);
  nvs_close(storage);
  return result;
}
}

esp_err_t tls_identity_forget()
{
  return tls_identity_forget_impl();
}

esp_err_t tls_identity_load(const unsigned char **certificate, size_t *certificate_size,
                            const unsigned char **private_key, size_t *private_key_size)
{
  if (certificate == nullptr || certificate_size == nullptr ||
      private_key == nullptr || private_key_size == nullptr) return ESP_ERR_INVALID_ARG;

  nvs_handle_t storage;
  esp_err_t result = nvs_open("eagle_tls", NVS_READWRITE, &storage);
  if (result != ESP_OK) return result;

  size_t cert_size = sizeof(certificate_pem);
  size_t key_size = sizeof(private_key_pem);
  result = nvs_get_blob(storage, "cert", certificate_pem, &cert_size);
  if (result == ESP_ERR_NVS_NOT_FOUND)
  {
    if (!generate_identity())
    {
      nvs_close(storage);
      ESP_LOGE(TAG, "Could not generate this device's HTTPS identity");
      return ESP_FAIL;
    }
    result = nvs_set_blob(storage, "cert", certificate_pem, certificate_length);
    if (result == ESP_OK) result = nvs_set_blob(storage, "key", private_key_pem, private_key_length);
    if (result == ESP_OK) result = nvs_commit(storage);
    cert_size = certificate_length;
    key_size = private_key_length;
    ESP_LOGI(TAG, "Generated a unique self-signed HTTPS identity");
  }
  if (result == ESP_OK) result = nvs_get_blob(storage, "key", private_key_pem, &key_size);
  nvs_close(storage);
  if (result != ESP_OK || cert_size > sizeof(certificate_pem) || key_size > sizeof(private_key_pem))
  {
    return result == ESP_OK ? ESP_ERR_INVALID_SIZE : result;
  }

  certificate_length = cert_size;
  private_key_length = key_size;
  *certificate = certificate_pem;
  *certificate_size = certificate_length;
  *private_key = private_key_pem;
  *private_key_size = private_key_length;
  return ESP_OK;
}

const char *tls_identity_certificate() { return reinterpret_cast<const char *>(certificate_pem); }
