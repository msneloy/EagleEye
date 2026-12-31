#include "clip_store.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <map>
#include <vector>

using ::testing::_;
using ::testing::DoAll;
using ::testing::InSequence;
using ::testing::Return;
using ::testing::SetArgReferee;

namespace
{
// ---- File names ------------------------------------------------------------

TEST(ClipName, RoundTrips)
{
  char name[16];
  uint32_t sequence = 0;
  ASSERT_TRUE(clip_format_name(42, true, name, sizeof(name)));
  EXPECT_STREQ(name, "REC000042.EEC");
  ASSERT_TRUE(clip_parse_name(name, sequence));
  EXPECT_EQ(sequence, 42u);
}

TEST(ClipName, UnfinishedClipIsNotAClipYet)
{
  char name[16];
  uint32_t sequence = 7;
  ASSERT_TRUE(clip_format_name(42, false, name, sizeof(name)));
  EXPECT_STREQ(name, "REC000042.TMP");
  EXPECT_FALSE(clip_parse_name(name, sequence));
  EXPECT_EQ(sequence, 7u) << "a refused name must not change the output";
  EXPECT_TRUE(clip_is_incomplete(name));
}

TEST(ClipName, RefusesNumbersOutsideSixDigits)
{
  char name[32];
  EXPECT_FALSE(clip_format_name(0, true, name, sizeof(name)));
  EXPECT_TRUE(clip_format_name(MAX_CLIP_SEQUENCE, true, name, sizeof(name)));
  EXPECT_STREQ(name, "REC999999.EEC");
  EXPECT_FALSE(clip_format_name(MAX_CLIP_SEQUENCE + 1, true, name, sizeof(name)));
}

TEST(ClipName, RefusesABufferThatIsTooSmall)
{
  char name[13]; // one short: the name needs 13 characters and a terminator
  EXPECT_FALSE(clip_format_name(1, true, name, sizeof(name)));
}

class ForeignFile : public ::testing::TestWithParam<const char *> {};
TEST_P(ForeignFile, IsNotAClip)
{
  uint32_t sequence = 0;
  EXPECT_FALSE(clip_parse_name(GetParam(), sequence));
}
INSTANTIATE_TEST_SUITE_P(Names, ForeignFile,
    ::testing::Values("", ".", "..", "REC.EEC", "REC000000.EEC", "REC12345.EEC", "REC1234567.EEC", "REC00004x.EEC",
                      "REC 00042.EEC", "REC-00042.EEC", "REC+00042.EEC", "REC000042.EEC.bak", "xREC000042.EEC",
                      "rec000042.eec", "photo.jpg", "REC000042.TMP"));

TEST(IncompleteClip, OnlyTmpFilesCount)
{
  EXPECT_TRUE(clip_is_incomplete("REC000001.TMP"));
  EXPECT_FALSE(clip_is_incomplete("REC000001.EEC"));
  EXPECT_FALSE(clip_is_incomplete(".TMP")) << "no name before the ending";
  EXPECT_FALSE(clip_is_incomplete("TMP"));
  EXPECT_FALSE(clip_is_incomplete(""));
  EXPECT_FALSE(clip_is_incomplete(nullptr));
}

// ---- Sequence numbers ------------------------------------------------------

clip_index_t index_of(const std::vector<uint32_t> &sequences)
{
  clip_index_t index;
  for (const uint32_t sequence : sequences) clip_index_add(index, sequence);
  return index;
}

TEST(ClipSequence, EmptyCardStartsAtOne)
{
  EXPECT_EQ(clip_next_sequence(clip_index_t{}), 1u);
}

TEST(ClipSequence, ContinuesAfterTheHighestWhateverTheOrder)
{
  const clip_index_t index = index_of({12, 40, 7});
  EXPECT_EQ(index.count, 3u);
  EXPECT_EQ(index.oldest, 7u);
  EXPECT_EQ(index.latest, 40u);
  EXPECT_EQ(clip_next_sequence(index), 41u);
}

TEST(ClipSequence, StopsInsteadOfWrappingOntoOldClips)
{
  EXPECT_EQ(clip_next_sequence(index_of({MAX_CLIP_SEQUENCE - 1})), MAX_CLIP_SEQUENCE);
  EXPECT_EQ(clip_next_sequence(index_of({MAX_CLIP_SEQUENCE})), 0u);
}

// ---- Retention -------------------------------------------------------------

// A fake: a small working card. Good for asking "what is the end result?"
class FakeCard : public ClipStorage
{
public:
  explicit FakeCard(uint64_t free) : free_(free) {}
  std::map<uint32_t, uint64_t> clips; // number -> size

  bool free_bytes(uint64_t &available) override { available = free_; return true; }
  bool index(clip_index_t &index) override
  {
    for (const auto &[sequence, size] : clips) clip_index_add(index, sequence);
    return true;
  }
  bool remove(uint32_t sequence) override
  {
    free_ += clips.at(sequence);
    clips.erase(sequence);
    return true;
  }

private:
  uint64_t free_;
};

// A mock: records which calls were made. Good for asking "did it stop there?"
class MockCard : public ClipStorage
{
public:
  MOCK_METHOD(bool, free_bytes, (uint64_t &), (override));
  MOCK_METHOD(bool, index, (clip_index_t &), (override));
  MOCK_METHOD(bool, remove, (uint32_t), (override));
};

TEST(Retention, DeletesNothingWhileThereIsRoom)
{
  MockCard card;
  EXPECT_CALL(card, free_bytes(_)).WillOnce(DoAll(SetArgReferee<0>(100), Return(true)));
  EXPECT_CALL(card, index(_)).Times(0);
  EXPECT_CALL(card, remove(_)).Times(0);
  EXPECT_EQ(clip_make_room(card, 100), make_room_t::ready); // exactly enough is enough
}

TEST(Retention, FullCardLosesOnlyAsManyOldClipsAsNeeded)
{
  FakeCard card(0);
  card.clips = {{5, 30}, {6, 30}, {7, 30}, {8, 30}};
  EXPECT_EQ(clip_make_room(card, 50), make_room_t::ready);
  EXPECT_EQ(card.clips, (std::map<uint32_t, uint64_t>{{7, 30}, {8, 30}}));
}

TEST(Retention, EmptyCardWithoutRoomIsReportedNotLoopedOn)
{
  FakeCard card(10); // other files fill the card
  EXPECT_EQ(clip_make_room(card, 50), make_room_t::nothing_to_delete);
}

TEST(Retention, DeletingEveryClipMayStillNotBeEnough)
{
  FakeCard card(0);
  card.clips = {{1, 10}, {2, 10}};
  EXPECT_EQ(clip_make_room(card, 50), make_room_t::nothing_to_delete);
  EXPECT_TRUE(card.clips.empty());
}

TEST(Retention, StopsAtTheFirstFailedDelete)
{
  MockCard card;
  InSequence order;
  EXPECT_CALL(card, free_bytes(_)).WillOnce(DoAll(SetArgReferee<0>(0), Return(true)));
  EXPECT_CALL(card, index(_)).WillOnce(DoAll(SetArgReferee<0>(index_of({3, 4})), Return(true)));
  EXPECT_CALL(card, remove(3)).WillOnce(Return(false)); // and no second attempt
  EXPECT_EQ(clip_make_room(card, 50), make_room_t::storage_error);
}

TEST(Retention, CardErrorsDeleteNothing)
{
  MockCard card;
  EXPECT_CALL(card, remove(_)).Times(0);
  EXPECT_CALL(card, free_bytes(_)).WillOnce(Return(false)).WillOnce(DoAll(SetArgReferee<0>(0), Return(true)));
  EXPECT_CALL(card, index(_)).WillOnce(Return(false));
  EXPECT_EQ(clip_make_room(card, 50), make_room_t::storage_error); // cannot read the free space
  EXPECT_EQ(clip_make_room(card, 50), make_room_t::storage_error); // cannot list the clips
}

// ---- File format -----------------------------------------------------------

constexpr clip_header_t HEADER = {{1, 2, 3, 4, 5, 6, 7, 8}, 320, 240, 10};

TEST(ClipHeader, HasTheDocumentedBytes)
{
  // Written out by hand: clips already on people's cards have this layout.
  const uint8_t expected[CLIP_HEADER_SIZE] = {'E', 'E', 'C', '1', 1, 2, 3, 4, 5, 6, 7, 8,
                                              64, 1, 0, 0, 240, 0, 0, 0, 10, 0, 0, 0};
  uint8_t bytes[CLIP_HEADER_SIZE];
  clip_encode_header(HEADER, bytes);
  EXPECT_EQ(memcmp(bytes, expected, sizeof(expected)), 0);

  clip_header_t decoded = {};
  ASSERT_TRUE(clip_decode_header(bytes, sizeof(bytes), decoded));
  EXPECT_EQ(decoded.width, 320u);
  EXPECT_EQ(decoded.height, 240u);
  EXPECT_EQ(decoded.fps, 10u);
  EXPECT_EQ(memcmp(decoded.nonce_prefix, HEADER.nonce_prefix, NONCE_PREFIX_SIZE), 0);
}

TEST(ClipHeader, RefusesEveryTruncatedLength)
{
  uint8_t bytes[CLIP_HEADER_SIZE];
  clip_encode_header(HEADER, bytes);
  clip_header_t decoded;
  for (size_t length = 0; length < sizeof(bytes); ++length)
  {
    const std::vector<uint8_t> cut(bytes, bytes + length); // exact size: the sanitizer sees any overread
    EXPECT_FALSE(clip_decode_header(cut.data(), cut.size(), decoded)) << length << " bytes";
  }
  EXPECT_FALSE(clip_decode_header(nullptr, sizeof(bytes), decoded));
}

struct corruption_t { size_t offset; uint8_t value; const char *what; };
class CorruptHeader : public ::testing::TestWithParam<corruption_t> {};
TEST_P(CorruptHeader, IsRefused)
{
  uint8_t bytes[CLIP_HEADER_SIZE];
  clip_encode_header(HEADER, bytes);
  bytes[GetParam().offset] = GetParam().value;
  clip_header_t decoded;
  EXPECT_FALSE(clip_decode_header(bytes, sizeof(bytes), decoded)) << GetParam().what;
}
INSTANTIATE_TEST_SUITE_P(Fields, CorruptHeader,
    ::testing::Values(corruption_t{0, 'X', "magic"}, corruption_t{3, '2', "newer format version"},
                      corruption_t{15, 1, "width of 16 million"}, corruption_t{19, 255, "height of 4 billion"},
                      corruption_t{20, 0, "zero fps"}, corruption_t{20, 61, "fps over the limit"}));

TEST(FrameHeader, RoundTrips)
{
  frame_header_t frame = {0x01020304, 5000, {}};
  for (size_t i = 0; i < TAG_SIZE; ++i) frame.tag[i] = static_cast<uint8_t>(200 + i);
  uint8_t bytes[FRAME_HEADER_SIZE];
  clip_encode_frame_header(frame, bytes);
  EXPECT_EQ(bytes[0], 4) << "little-endian";
  frame_header_t decoded = {};
  ASSERT_TRUE(clip_decode_frame_header(bytes, sizeof(bytes), 5000, decoded));
  EXPECT_EQ(decoded.index, frame.index);
  EXPECT_EQ(decoded.length, frame.length);
  EXPECT_EQ(memcmp(decoded.tag, frame.tag, TAG_SIZE), 0);
}

TEST(FrameHeader, RefusesALengthTheReaderCannotHold)
{
  uint8_t bytes[FRAME_HEADER_SIZE];
  frame_header_t decoded;
  clip_encode_frame_header({0, 5001, {}}, bytes);
  EXPECT_FALSE(clip_decode_frame_header(bytes, sizeof(bytes), 5000, decoded));
  clip_encode_frame_header({0, UINT32_MAX, {}}, bytes);
  EXPECT_FALSE(clip_decode_frame_header(bytes, sizeof(bytes), 5000, decoded));
  clip_encode_frame_header({0, 0, {}}, bytes);
  EXPECT_FALSE(clip_decode_frame_header(bytes, sizeof(bytes), 5000, decoded));
  clip_encode_frame_header({0, 100, {}}, bytes);
  EXPECT_FALSE(clip_decode_frame_header(bytes, sizeof(bytes) - 1, 5000, decoded)) << "power lost mid-header";
}

TEST(FrameSlot, SteadyRecordingUsesEveryNumber)
{
  int64_t previous = -1;
  for (int i = 0; i < 600; ++i)
  {
    const int64_t jitter = i % 2 == 0 ? 30000 : -30000;
    const uint32_t slot = clip_frame_slot(i * 100000LL + jitter, 10, previous);
    EXPECT_EQ(slot, static_cast<uint32_t>(i));
    previous = slot;
  }
}

TEST(FrameSlot, MissedPicturesLeaveAGapOfTheRightLength)
{
  EXPECT_EQ(clip_frame_slot(4700000, 10, 3), 47u); // nothing recorded for 4.3 s
}

TEST(FrameSlot, NeverRepeatsANumber)
{
  EXPECT_EQ(clip_frame_slot(100000, 10, 1), 2u); // two pictures in the same tenth
  EXPECT_EQ(clip_frame_slot(-5, 10, -1), 0u);
}

TEST(FrameCrypto, NonceNeverRepeatsWithinAClip)
{
  uint8_t first[NONCE_SIZE], second[NONCE_SIZE];
  clip_frame_nonce(HEADER, 1, first);
  clip_frame_nonce(HEADER, 256, second);
  EXPECT_NE(memcmp(first, second, NONCE_SIZE), 0);
  EXPECT_EQ(memcmp(first, HEADER.nonce_prefix, NONCE_PREFIX_SIZE), 0);
}

TEST(FrameCrypto, AuthenticatedDataMatchesOldClips)
{
  // Exactly what the first firmware wrote for frame 258, 5000 bytes.
  const uint8_t expected[AAD_SIZE] = {2, 1, 0, 0, 0x88, 0x13, 0, 0, 64, 1, 0, 0, 240, 0, 0, 0, 10, 0, 0, 0};
  uint8_t aad[AAD_SIZE];
  clip_frame_aad(HEADER, 258, 5000, aad);
  EXPECT_EQ(memcmp(aad, expected, sizeof(expected)), 0);
}
}
