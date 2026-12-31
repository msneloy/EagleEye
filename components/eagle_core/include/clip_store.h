#pragma once

#include <cstddef>
#include <cstdint>

// The recorder's decisions and file format, without any file or hardware access.

// ---- Names and numbers -----------------------------------------------------

constexpr uint32_t MAX_CLIP_SEQUENCE = 999999; // six digits in REC%06u.EEC

// "REC000042.EEC" -> 42. Finished clips only; case matters.
bool clip_parse_name(const char *name, uint32_t &sequence);
// Writes "REC000042.EEC" (or .TMP while recording). False if it does not fit
// or the number is out of range.
bool clip_format_name(uint32_t sequence, bool finished, char *name, size_t capacity);
// A recording that power loss or a crash left behind.
bool clip_is_incomplete(const char *name);

// What one pass over the recordings directory learns.
struct clip_index_t
{
  uint32_t count = 0;
  uint32_t oldest = 0; // 0 when there are no clips
  uint32_t latest = 0;
};
void clip_index_add(clip_index_t &index, uint32_t sequence);
// The number for the next clip, or 0 when the numbers are used up.
uint32_t clip_next_sequence(const clip_index_t &index);

// ---- Retention -------------------------------------------------------------

// What the retention loop needs from the card. The firmware implements it with
// FatFs; the host tests use a fake or a mock.
class ClipStorage
{
public:
  virtual ~ClipStorage() = default;
  virtual bool free_bytes(uint64_t &available) = 0;
  virtual bool index(clip_index_t &index) = 0;
  virtual bool remove(uint32_t sequence) = 0;
};

enum class make_room_t
{
  ready,           // enough space, possibly after deleting clips
  nothing_to_delete, // short of space and no clip left to remove
  storage_error,
};

// Deletes the oldest clips until at least keep_free bytes are available.
make_room_t clip_make_room(ClipStorage &storage, uint64_t keep_free);

// ---- File format -----------------------------------------------------------
//
// clip header  "EEC1" | nonce prefix (8) | width (4) | height (4) | fps (4)
// each frame   slot (4)  | length (4) | GCM tag (16) | ciphertext (length)
//
// Numbers are little-endian. The slot is the frame's place in time, in steps of
// 1/fps. When the recorder misses pictures the slots skip some numbers, so the
// clip still plays at the right speed.

constexpr size_t CLIP_HEADER_SIZE = 24;
constexpr size_t FRAME_HEADER_SIZE = 24;
constexpr size_t NONCE_PREFIX_SIZE = 8;
constexpr size_t NONCE_SIZE = 12;
constexpr size_t AAD_SIZE = 20;
constexpr size_t TAG_SIZE = 16;
constexpr uint32_t MAX_CLIP_DIMENSION = 1600; // the OV2640's largest picture
constexpr uint32_t MAX_CLIP_FPS = 60;

struct clip_header_t
{
  uint8_t nonce_prefix[NONCE_PREFIX_SIZE];
  uint32_t width;
  uint32_t height;
  uint32_t fps;
};

struct frame_header_t
{
  uint32_t index;
  uint32_t length;
  uint8_t tag[TAG_SIZE];
};

// The slot of a frame taken elapsed_us after the clip began. Always higher than
// the one before (-1 for none), because each number may encrypt only one frame.
uint32_t clip_frame_slot(int64_t elapsed_us, uint32_t fps, int64_t previous);

void clip_encode_header(const clip_header_t &header, uint8_t (&bytes)[CLIP_HEADER_SIZE]);
// False if there are too few bytes, the format is unknown or a value makes no sense.
bool clip_decode_header(const uint8_t *bytes, size_t length, clip_header_t &header);

void clip_encode_frame_header(const frame_header_t &frame, uint8_t (&bytes)[FRAME_HEADER_SIZE]);
// Also refuses an empty frame and one longer than max_length, so that a corrupt
// length can never make the reader overrun its buffer.
bool clip_decode_frame_header(const uint8_t *bytes, size_t length, uint32_t max_length, frame_header_t &frame);

// The nonce is unique per frame: a random prefix per clip, then the frame number.
void clip_frame_nonce(const clip_header_t &header, uint32_t index, uint8_t (&nonce)[NONCE_SIZE]);
// Authenticated but not encrypted, so frames cannot be reordered or relabelled.
void clip_frame_aad(const clip_header_t &header, uint32_t index, uint32_t length, uint8_t (&aad)[AAD_SIZE]);
