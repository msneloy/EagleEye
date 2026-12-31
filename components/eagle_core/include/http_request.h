#pragma once

#include <cstddef>
#include <cstdint>

// Parsing and validation of what clients send. All of it is untrusted input.

// True if an Authorization header value is exactly HTTP Basic for user and
// password. The comparison takes the same time wherever the first difference is.
bool basic_auth_matches(const char *header, const char *user, const char *password);

// Same-length, constant-time comparison for session tokens.
bool secure_equals(const char *supplied, const char *expected);

// Decodes one application/x-www-form-urlencoded value. False if an escape is
// malformed, encodes a NUL, or the result does not fit.
bool decode_form_value(const char *encoded, char *decoded, size_t capacity);

// Finds key in "a=1&b=2" and decodes its value.
bool form_value(const char *body, const char *key, char *decoded, size_t capacity);

// Strict decimal: digits only, no sign, no spaces, within [minimum, maximum].
bool parse_u32(const char *text, uint32_t minimum, uint32_t maximum, uint32_t &value);

// Browsers label requests with where they came from. A page on another site can
// make a logged-in browser send a POST here with the saved login attached; this
// refuses it. Command-line clients send no such header, which is accepted.
bool fetch_site_allowed(const char *sec_fetch_site);
