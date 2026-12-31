#include "http_request.h"

#include <cstring>

namespace
{
constexpr size_t MAX_CREDENTIAL = 128; // "user:password"

int hex_digit(char value)
{
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  return -1;
}

size_t base64_encode(const char *input, size_t length, char *output)
{
  static constexpr char ALPHABET[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t written = 0;
  for (size_t i = 0; i < length; i += 3)
  {
    const size_t left = length - i;
    const uint32_t group = (static_cast<uint32_t>(static_cast<unsigned char>(input[i])) << 16) |
        (left > 1 ? static_cast<uint32_t>(static_cast<unsigned char>(input[i + 1])) << 8 : 0) |
        (left > 2 ? static_cast<uint32_t>(static_cast<unsigned char>(input[i + 2])) : 0);
    output[written++] = ALPHABET[(group >> 18) & 63];
    output[written++] = ALPHABET[(group >> 12) & 63];
    output[written++] = left > 1 ? ALPHABET[(group >> 6) & 63] : '=';
    output[written++] = left > 2 ? ALPHABET[group & 63] : '=';
  }
  output[written] = '\0';
  return written;
}
}

bool secure_equals(const char *supplied, const char *expected)
{
  if (supplied == nullptr || expected == nullptr) return false;
  const size_t supplied_length = strlen(supplied);
  const size_t expected_length = strlen(expected);
  size_t difference = supplied_length ^ expected_length;
  for (size_t i = 0; i < expected_length; ++i)
  {
    difference |= static_cast<unsigned char>(expected[i]) ^
                  static_cast<unsigned char>(i < supplied_length ? supplied[i] : 0);
  }
  return difference == 0;
}

bool basic_auth_matches(const char *header, const char *user, const char *password)
{
  if (header == nullptr || user == nullptr || password == nullptr) return false;
  const size_t user_length = strlen(user);
  const size_t password_length = strlen(password);
  // An unset password must never match an empty one from a client.
  if (user_length == 0 || password_length == 0) return false;
  const size_t length = user_length + 1 + password_length;
  if (length >= MAX_CREDENTIAL || strncmp(header, "Basic ", 6) != 0) return false;

  char credentials[MAX_CREDENTIAL];
  char encoded[(MAX_CREDENTIAL + 2) / 3 * 4 + 1];
  memcpy(credentials, user, user_length);
  credentials[user_length] = ':';
  memcpy(credentials + user_length + 1, password, password_length);
  base64_encode(credentials, length, encoded);
  const bool matches = secure_equals(header + 6, encoded);
  memset(credentials, 0, sizeof(credentials));
  memset(encoded, 0, sizeof(encoded));
  return matches;
}

bool decode_form_value(const char *encoded, char *decoded, size_t capacity)
{
  if (encoded == nullptr || decoded == nullptr || capacity == 0) return false;
  size_t output = 0;
  const size_t encoded_length = strlen(encoded);
  for (size_t i = 0; i < encoded_length; ++i)
  {
    char value = encoded[i];
    if (value == '+') value = ' ';
    else if (value == '%')
    {
      if (i + 2 >= encoded_length) return false;
      const int high = hex_digit(encoded[i + 1]);
      const int low = hex_digit(encoded[i + 2]);
      if (high < 0 || low < 0) return false;
      value = static_cast<char>((high << 4) | low);
      i += 2;
      if (value == '\0') return false;
    }
    if (output + 1 >= capacity) return false;
    decoded[output++] = value;
  }
  decoded[output] = '\0';
  return true;
}

bool form_value(const char *body, const char *key, char *decoded, size_t capacity)
{
  if (body == nullptr || key == nullptr || key[0] == '\0') return false;
  const size_t key_length = strlen(key);
  const char *field = body;
  while (true)
  {
    const char *end = strchr(field, '&');
    const size_t length = end == nullptr ? strlen(field) : static_cast<size_t>(end - field);
    if (length > key_length && field[key_length] == '=' && strncmp(field, key, key_length) == 0)
    {
      char encoded[256];
      const size_t value_length = length - key_length - 1;
      if (value_length >= sizeof(encoded)) return false;
      memcpy(encoded, field + key_length + 1, value_length);
      encoded[value_length] = '\0';
      const bool okay = decode_form_value(encoded, decoded, capacity);
      memset(encoded, 0, sizeof(encoded));
      return okay;
    }
    if (end == nullptr) return false;
    field = end + 1;
  }
}

bool parse_u32(const char *text, uint32_t minimum, uint32_t maximum, uint32_t &value)
{
  if (text == nullptr || text[0] == '\0') return false;
  uint64_t parsed = 0;
  for (const char *digit = text; *digit != '\0'; ++digit)
  {
    if (*digit < '0' || *digit > '9') return false;
    parsed = parsed * 10 + static_cast<uint64_t>(*digit - '0');
    if (parsed > UINT32_MAX) return false;
  }
  if (parsed < minimum || parsed > maximum) return false;
  value = static_cast<uint32_t>(parsed);
  return true;
}

bool fetch_site_allowed(const char *sec_fetch_site)
{
  return sec_fetch_site == nullptr || sec_fetch_site[0] == '\0' ||
         strcmp(sec_fetch_site, "same-origin") == 0 || strcmp(sec_fetch_site, "none") == 0;
}
