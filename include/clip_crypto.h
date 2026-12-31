#pragma once

#include "clip_store.h"
#include "psa/crypto.h"

// Encrypts and decrypts single recording frames with AES-128-GCM and the
// device's own key, which is created on first use and stays in NVS.

bool clip_crypto_load_key();
// A handle for the calls below; 0 on failure. Free it with psa_destroy_key().
psa_key_id_t clip_crypto_open_key();

// Fills frame (index, length, tag) and writes length bytes of ciphertext.
// `output` needs room for length + TAG_SIZE bytes.
bool clip_crypto_seal(psa_key_id_t key, const clip_header_t &header, uint32_t index,
                      const uint8_t *plain, uint32_t length, uint8_t *output, frame_header_t &frame);
// False if the frame, its position or the clip's format was altered. `cipher`
// holds frame.length bytes and needs room for TAG_SIZE more.
bool clip_crypto_open(psa_key_id_t key, const clip_header_t &header, const frame_header_t &frame,
                      uint8_t *cipher, uint8_t *plain, size_t plain_capacity);
