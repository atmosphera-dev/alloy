// SPDX-FileCopyrightText: 2026 Alex Indigo
// SPDX-License-Identifier: LGPL-3.0-or-later
#include "brave/alloy/guest/media/diagnostics.h"

#include "base/time/time.h"
#include "brave/alloy/guest/protocol/session.h"
#include "media/base/decoder_status.h"
#include "media/base/media_log_record.h"
#include "media/base/media_serializers.h"
#include "media/base/pipeline_status.h"
#include "testing/gtest/include/gtest/gtest.h"

namespace alloy::guest::media {
namespace {

using Record = ::media::MediaLogRecord;

Record NativeRecord(Record::Type type) {
  Record record;
  record.type = type;
  record.id = ::media::MediaPlayerLoggingID::FromUnsafeValue(UINT64_MAX);
  record.time = base::TimeTicks() + base::Microseconds(12345678901234);
  return record;
}

TEST(MediaDiagnostics, KeepsStatusIdentityAndTicksButNotFreeFormDetails) {
  auto record = NativeRecord(Record::Type::kMediaStatus);
  ::media::PipelineStatus status(::media::PIPELINE_ERROR_DECODE,
                                 "private https://example.test/path");
  status.AddCause(::media::DecoderStatus(::media::DecoderStatus::Codes::kAborted));
  record.params = std::move(::media::MediaSerializeForTesting(status)).TakeDict();
  const auto rows = EncodeDiagnostics(71, record);
  ASSERT_EQ(rows.size(), 2u);
  constexpr char kPrefix[] = "{\"render_process_id\":71,\"player_id\":18446744073709551615,"
                             "\"time_ticks_us\":12345678901234,";
  EXPECT_EQ(DiagnosticJson(rows[0]), std::string(kPrefix) +
      "\"event\":\"status\",\"group\":\"PipelineStatus\",\"code\":3}");
  EXPECT_EQ(DiagnosticJson(rows[1]), std::string(kPrefix) +
      "\"event\":\"cause\",\"group\":\"DecoderStatus\",\"code\":2}");
}

TEST(MediaDiagnostics, KeepsDecoderPlatformFlagAndCodecFromNativeProperties) {
  auto record = NativeRecord(Record::Type::kMediaPropertyChange);
  base::ListValue tracks;
  tracks.Append(base::DictValue().Set("codec", "h264").Set("discarded", "private"));
  record.params.Set("kVideoTracks", std::move(tracks));
  record.params.Set("kVideoDecoderName", "MojoVideoDecoder");
  record.params.Set("kIsPlatformVideoDecoder", true);
  record.params.Set("kFrameUrl", "https://example.test/private");
  auto rows = EncodeDiagnostics(71, record);
  ASSERT_EQ(rows.size(), 3u);
  EXPECT_NE(DiagnosticJson(rows[0])->find("\"value\":\"MojoVideoDecoder\""), std::string::npos);
  EXPECT_NE(DiagnosticJson(rows[1])->find("\"value\":true"), std::string::npos);
  EXPECT_NE(DiagnosticJson(rows[2])->find("\"value\":\"h264\""), std::string::npos);
}

TEST(MediaDiagnostics, KeepsPlayerTransitionsButNeverUrlEventsOrMessages) {
  auto record = NativeRecord(Record::Type::kMediaEventTriggered);
  record.params.Set("event", "kWebMediaPlayerCreated");
  record.params.Set("origin_url", "https://example.test/private");
  auto rows = EncodeDiagnostics(71, record);
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_TRUE(DiagnosticJson(rows[0])->ends_with("\"event\":\"kWebMediaPlayerCreated\"}"));
  record.params.Set("event", "kBufferingStateChanged");
  record.params.Set("pipeline_buffering_state", base::DictValue().Set("state", "BUFFERING_HAVE_NOTHING")
      .Set("reason", "DECODER_UNDERFLOW"));
  rows = EncodeDiagnostics(71, record);
  ASSERT_EQ(rows.size(), 1u);
  EXPECT_TRUE(DiagnosticJson(rows[0])->ends_with("\"reason\":\"DECODER_UNDERFLOW\"}"));
  record.params.Set("event", "kLoad");
  EXPECT_TRUE(EncodeDiagnostics(71, record).empty());
  record.type = Record::Type::kMessage;
  record.params.Set("error", "https://example.test/private");
  EXPECT_TRUE(EncodeDiagnostics(71, record).empty());
}

TEST(MediaDiagnostics, RejectsInvalidPrivateWireFields) {
  for (const auto& fields : std::vector<std::vector<std::string>>{
           {"1", "1", "1", "kPlay", "extra", ""},
           {"1", "1", "0", "kPlay", "", ""},
           {"1", "1", "1", "kLoad", "", ""},
           {"1", "1", "1", "status", "PipelineStatus", "0"},
           {"1", "1", "1", "kVideoDecoderName", "\"\nframing", ""},
           {"1", "1", "1", "kVideoTracks", "https://example.test/private", ""},
           {"1", "1", "1", "kIsPlatformVideoDecoder", "1", ""},
           {"1", "1", "1", "status", "PipelineStatus"},
       }) {
    std::string wire;
    ASSERT_TRUE(PackFields(fields, &wire));
    EXPECT_EQ(DiagnosticJson(wire), std::nullopt) << fields[3];
  }
}

}  // namespace
}  // namespace alloy::guest::media
