#include "clip_store.h"

#include <cstdio>
#include <cstring>

namespace
{
constexpr char MAGIC[4] = {'E', 'E', 'C', '1'};

void put_u32(uint8_t *bytes, uint32_t value)
{
  for (int i = 0; i < 4; ++i) bytes[i] = static_cast<uint8_t>(value >> (8 * i));
}

uint32_t get_u32(const uint8_t *bytes)
{
  uint32_t value = 0;
  for (int i = 0; i < 4; ++i) value |= static_cast<uint32_t>(bytes[i]) << (8 * i);
  return value;
}
}

bool clip_parse_name(const char *name, uint32_t &sequence)
{
  if (name == nullptr || strlen(name) != 13 || strncmp(name, "REC", 3) != 0 ||
      strcmp(name + 9, ".EEC") != 0) return false;
  uint32_t parsed = 0;
  for (int i = 3; i < 9; ++i)
  {
    if (name[i] < '0' || name[i] > '9') return false;
    parsed = parsed * 10 + static_cast<uint32_t>(name[i] - '0');
  }
  if (parsed == 0) return false; // numbering starts at 1
  sequence = parsed;
  return true;
}

bool clip_format_name(uint32_t sequence, bool finished, char *name, size_t capacity)
{
  if (name == nullptr || sequence == 0 || sequence > MAX_CLIP_SEQUENCE) return false;
  const int length = snprintf(name, capacity, "REC%06lu.%s", static_cast<unsigned long>(sequence),
                              finished ? "EEC" : "TMP");
  return length > 0 && static_cast<size_t>(length) < capacity;
}

bool clip_is_incomplete(const char *name)
{
  if (name == nullptr) return false;
  const size_t length = strlen(name);
  return length > 4 && strcmp(name + length - 4, ".TMP") == 0;
}

void clip_index_add(clip_index_t &index, uint32_t sequence)
{
  if (index.count == 0 || sequence < index.oldest) index.oldest = sequence;
  if (index.count == 0 || sequence > index.latest) index.latest = sequence;
  ++index.count;
}

uint32_t clip_next_sequence(const clip_index_t &index)
{
  return index.latest >= MAX_CLIP_SEQUENCE ? 0 : index.latest + 1;
}

make_room_t clip_make_room(ClipStorage &storage, uint64_t keep_free)
{
  while (true)
  {
    uint64_t available = 0;
    if (!storage.free_bytes(available)) return make_room_t::storage_error;
    if (available >= keep_free) return make_room_t::ready;
    clip_index_t index;
    if (!storage.index(index)) return make_room_t::storage_error;
    if (index.count == 0) return make_room_t::nothing_to_delete;
    if (!storage.remove(index.oldest)) return make_room_t::storage_error;
  }
}

uint32_t clip_frame_slot(int64_t elapsed_us, uint32_t fps, int64_t previous)
{
  const int64_t slot = elapsed_us <= 0 ? 0 : (elapsed_us * fps + 500000) / 1000000;
  return static_cast<uint32_t>(slot > previous ? slot : previous + 1);
}

void clip_encode_header(const clip_header_t &header, uint8_t (&bytes)[CLIP_HEADER_SIZE])
{
  memcpy(bytes, MAGIC, sizeof(MAGIC));
  memcpy(bytes + 4, header.nonce_prefix, NONCE_PREFIX_SIZE);
  put_u32(bytes + 12, header.width);
  put_u32(bytes + 16, header.height);
  put_u32(bytes + 20, header.fps);
}

bool clip_decode_header(const uint8_t *bytes, size_t length, clip_header_t &header)
{
  if (bytes == nullptr || length < CLIP_HEADER_SIZE || memcmp(bytes, MAGIC, sizeof(MAGIC)) != 0) return false;
  clip_header_t decoded;
  memcpy(decoded.nonce_prefix, bytes + 4, NONCE_PREFIX_SIZE);
  decoded.width = get_u32(bytes + 12);
  decoded.height = get_u32(bytes + 16);
  decoded.fps = get_u32(bytes + 20);
  if (decoded.width == 0 || decoded.width > MAX_CLIP_DIMENSION || decoded.height == 0 ||
      decoded.height > MAX_CLIP_DIMENSION || decoded.fps == 0 || decoded.fps > MAX_CLIP_FPS) return false;
  header = decoded;
  return true;
}

void clip_encode_frame_header(const frame_header_t &frame, uint8_t (&bytes)[FRAME_HEADER_SIZE])
{
  put_u32(bytes, frame.index);
  put_u32(bytes + 4, frame.length);
  memcpy(bytes + 8, frame.tag, TAG_SIZE);
}

bool clip_decode_frame_header(const uint8_t *bytes, size_t length, uint32_t max_length, frame_header_t &frame)
{
  if (bytes == nullptr || length < FRAME_HEADER_SIZE) return false;
  const uint32_t frame_length = get_u32(bytes + 4);
  if (frame_length == 0 || frame_length > max_length) return false;
  frame.index = get_u32(bytes);
  frame.length = frame_length;
  memcpy(frame.tag, bytes + 8, TAG_SIZE);
  return true;
}

void clip_frame_nonce(const clip_header_t &header, uint32_t index, uint8_t (&nonce)[NONCE_SIZE])
{
  memcpy(nonce, header.nonce_prefix, NONCE_PREFIX_SIZE);
  put_u32(nonce + NONCE_PREFIX_SIZE, index);
}

void clip_frame_aad(const clip_header_t &header, uint32_t index, uint32_t length, uint8_t (&aad)[AAD_SIZE])
{
  put_u32(aad, index);
  put_u32(aad + 4, length);
  put_u32(aad + 8, header.width);
  put_u32(aad + 12, header.height);
  put_u32(aad + 16, header.fps);
}
