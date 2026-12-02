// Step C1.6 — HLS playlists (src/hls/playlist.h). The playlists here are
// written by hand, in the shape of a real fMP4 stream (Apple's "bipbop
// advanced" example: one file per version, segments addressed by byte range).

#include <string>

#include "hls/playlist.h"
#include "test.h"

using namespace wr;
using namespace wr::hls;

TEST(hls_attribute_list_keeps_commas_inside_quotes) {
  auto a = parse_attributes("BANDWIDTH=541052,CODECS=\"avc1.640015,mp4a.40.2\",RESOLUTION=480x270,AUDIO=\"aud1\"");
  CHECK(a.has_value());
  if (!a) return;
  CHECK_EQ(a->size(), size_t(4));
  CHECK_EQ(*find(*a, "BANDWIDTH"), "541052");
  CHECK_EQ(*find(*a, "CODECS"), "avc1.640015,mp4a.40.2");  // one value, although it contains a comma
  CHECK_EQ(*find(*a, "RESOLUTION"), "480x270");
  CHECK(find(*a, "FRAME-RATE") == nullptr);

  CHECK(!parse_attributes("CODECS=\"avc1.640015"));  // quote never closed
  CHECK(!parse_attributes("=5"));                    // no name
  CHECK(!parse_attributes("BANDWIDTH"));             // no value
  CHECK(parse_attributes("")->empty());
}

static const char* kMaster =
    "#EXTM3U\n"
    "#EXT-X-VERSION:6\n"
    "#EXT-X-INDEPENDENT-SEGMENTS\n"
    "\n"
    "#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=2168183,BANDWIDTH=2177116,CODECS=\"avc1.640020,mp4a.40.2\",RESOLUTION=960x540,FRAME-RATE=60.000,AUDIO=\"aud1\"\n"
    "v5/prog_index.m3u8\n"
    "#EXT-X-STREAM-INF:AVERAGE-BANDWIDTH=530721,BANDWIDTH=541052,CODECS=\"avc1.640015,mp4a.40.2\",RESOLUTION=480x270,FRAME-RATE=30.000,AUDIO=\"aud1\"\n"
    "v2/prog_index.m3u8\n"
    "\n"
    "#EXT-X-MEDIA:TYPE=AUDIO,GROUP-ID=\"aud1\",LANGUAGE=\"en\",NAME=\"English\",AUTOSELECT=YES,DEFAULT=YES,CHANNELS=\"2\",URI=\"a1/prog_index.m3u8\"\n"
    "#EXT-X-I-FRAME-STREAM-INF:BANDWIDTH=186522,URI=\"v2/iframe_index.m3u8\"\n";  // a tag we do not know: ignored

TEST(hls_master_playlist_lists_the_versions) {
  std::string error;
  CHECK(is_master(kMaster));
  auto p = parse_master(kMaster, &error);
  CHECK_EQ(error, "");
  if (!p) return;
  CHECK_EQ(p->version, 6);
  CHECK(p->independent_segments);
  CHECK_EQ(p->variants.size(), size_t(2));
  if (p->variants.size() != 2) return;
  const Variant& low = p->variants[1];
  CHECK_EQ(low.uri, "v2/prog_index.m3u8");  // the line AFTER the tag
  CHECK_EQ(low.bandwidth, 541052u);
  CHECK_EQ(low.average_bandwidth, 530721u);
  CHECK_EQ(low.codecs, "avc1.640015,mp4a.40.2");  // High profile level 2.1 + AAC-LC
  CHECK_EQ(low.width, 480u);
  CHECK_EQ(low.height, 270u);
  CHECK(low.frame_rate == 30.0);
  CHECK_EQ(low.audio, "aud1");  // -> the EXT-X-MEDIA with this GROUP-ID

  CHECK_EQ(p->renditions.size(), size_t(1));
  if (p->renditions.empty()) return;
  CHECK_EQ(p->renditions[0].type, "AUDIO");
  CHECK_EQ(p->renditions[0].group, "aud1");
  CHECK_EQ(p->renditions[0].uri, "a1/prog_index.m3u8");  // audio is its own CMAF track, its own playlist
  CHECK(p->renditions[0].is_default);
}

static const char* kMedia =
    "#EXTM3U\r\n"  // Windows line ends are allowed
    "#EXT-X-TARGETDURATION:6\r\n"
    "#EXT-X-VERSION:7\r\n"
    "#EXT-X-MEDIA-SEQUENCE:1\r\n"
    "#EXT-X-PLAYLIST-TYPE:VOD\r\n"
    "#EXT-X-INDEPENDENT-SEGMENTS\r\n"
    "#EXT-X-MAP:URI=\"main.mp4\",BYTERANGE=\"719@0\"\r\n"
    "#EXTINF:6.00000,\t\r\n"  // a tab after the comma, as the real stream has
    "#EXT-X-BYTERANGE:274201@719\r\n"
    "main.mp4\r\n"
    "#EXTINF:6.00000,\t\r\n"
    "#EXT-X-BYTERANGE:280451\r\n"  // no offset: continues where the previous range ended
    "main.mp4\r\n"
    "#EXTINF:4.50000,\t\r\n"
    "#EXT-X-BYTERANGE:282332@555371\r\n"
    "main.mp4\r\n"
    "#EXT-X-ENDLIST\r\n";

TEST(hls_media_playlist_lists_init_and_segments) {
  std::string error;
  CHECK(!is_master(kMedia));
  auto p = parse_media(kMedia, &error);
  CHECK_EQ(error, "");
  if (!p) return;
  CHECK_EQ(p->version, 7);
  CHECK_EQ(p->target_duration, 6u);
  CHECK_EQ(p->type, "VOD");
  CHECK(p->independent_segments);
  CHECK(p->ended);
  CHECK_EQ(p->map_uri, "main.mp4");  // the init segment: bytes 0–718 of the same file
  CHECK(p->map_range && p->map_range->length == 719 && p->map_range->offset == 0);

  CHECK_EQ(p->segments.size(), size_t(3));
  if (p->segments.size() != 3) return;
  CHECK_EQ(p->segments[0].sequence, uint64_t(1));  // EXT-X-MEDIA-SEQUENCE
  CHECK_EQ(p->segments[2].sequence, uint64_t(3));
  CHECK_EQ(p->segments[0].range->offset, uint64_t(719));
  CHECK_EQ(p->segments[1].range->offset, uint64_t(719 + 274201));  // worked out: 274920
  CHECK_EQ(p->segments[1].range->length, uint64_t(280451));
  // Start times are not in the file: each is the sum of the EXTINF values before it.
  CHECK(p->segments[0].start == 0.0);
  CHECK(p->segments[1].start == 6.0);
  CHECK(p->segments[2].start == 12.0);
  CHECK(p->duration() == 16.5);
}

TEST(hls_live_playlist_has_no_endlist_and_may_have_breaks) {
  // What a Push AV upload looks like while the clip is still being recorded:
  // one file per segment, numbers from 1001, no ENDLIST yet.
  auto p = parse_media(
      "#EXTM3U\n"
      "#EXT-X-VERSION:7\n"
      "#EXT-X-TARGETDURATION:4\n"
      "#EXT-X-MEDIA-SEQUENCE:1001\n"
      "#EXT-X-MAP:URI=\"video.init\"\n"
      "#EXTINF:4.000,\n"
      "segment_1001.m4s\n"
      "#EXTINF:4.000,\n"
      "#EXT-X-GAP\n"  // this upload was lost: listed, so the timeline stays right
      "segment_1002.m4s\n"
      "#EXT-X-DISCONTINUITY\n"  // the encoder restarted: timestamps begin again
      "#EXTINF:3.967\n"         // no comma: tolerated
      "segment_1003.m4s\n");
  CHECK(p.has_value());
  if (!p) return;
  CHECK(!p->ended);  // live: the player will fetch the playlist again
  CHECK_EQ(p->type, "");
  CHECK(!p->map_range.has_value());  // the init segment is a whole file
  CHECK_EQ(p->segments.size(), size_t(3));
  if (p->segments.size() != 3) return;
  CHECK_EQ(p->segments[0].sequence, uint64_t(1001));
  CHECK(!p->segments[0].range.has_value());
  CHECK(p->segments[1].gap && !p->segments[1].discontinuity);
  CHECK(p->segments[2].discontinuity && !p->segments[2].gap);
  CHECK(p->segments[2].start == 8.0);  // the lost segment still counts on the timeline
}

TEST(hls_malformed_playlists_are_rejected_with_the_line) {
  auto media_error = [](const char* text) {
    std::string error;
    return parse_media(text, &error) ? std::string("accepted") : error;
  };
  CHECK_EQ(media_error("#EXT-X-VERSION:7\n"), "line 1: a playlist starts with #EXTM3U");
  CHECK_EQ(media_error("#EXTM3U\n#EXT-X-TARGETDURATION:6\nseg1.m4s\n"), "line 3: a segment URL without #EXTINF before it");
  CHECK_EQ(media_error("#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXTINF:6.0,\n"), "line 3: #EXTINF without a segment URL");
  CHECK_EQ(media_error("#EXTM3U\n#EXTINF:6.0,\nseg1.m4s\n"), "line 3: a media playlist needs #EXT-X-TARGETDURATION");
  CHECK_EQ(media_error("#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXTINF:six,\nseg1.m4s\n"), "line 3: EXTINF needs a duration in seconds");
  CHECK_EQ(media_error("#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXTINF:-1,\nseg1.m4s\n"), "line 3: EXTINF needs a duration in seconds");
  CHECK_EQ(media_error("#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXT-X-ENDLIST\n#EXTINF:6,\nseg1.m4s\n"), "line 4: something after #EXT-X-ENDLIST");
  CHECK_EQ(media_error("#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXTINF:6,\n#EXT-X-BYTERANGE:100\nseg1.m4s\n"),
           "line 5: a byte range without offset needs a previous range of the same URL");
  CHECK_EQ(media_error("#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXT-X-STREAM-INF:BANDWIDTH=1\nv.m3u8\n"),
           "line 3: a master playlist tag in a media playlist");

  // 6.4 s rounds to 6: allowed with target duration 6. 6.5 s rounds to 7: not.
  CHECK(parse_media("#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXTINF:6.4,\nseg1.m4s\n").has_value());
  CHECK(media_error("#EXTM3U\n#EXT-X-TARGETDURATION:6\n#EXTINF:6.5,\nseg1.m4s\n").find("longer than the target duration 6") != std::string::npos);

  std::string error;
  CHECK(!parse_master("#EXTM3U\n#EXT-X-STREAM-INF:BANDWIDTH=541052\n#EXT-X-VERSION:6\n", &error));
  CHECK_EQ(error, "line 3: #EXT-X-STREAM-INF must be followed by its URL");
  CHECK(!parse_master("#EXTM3U\n#EXT-X-STREAM-INF:CODECS=\"avc1.640015\"\nv2.m3u8\n", &error));
  CHECK_EQ(error, "line 2: EXT-X-STREAM-INF needs BANDWIDTH");
  CHECK(!parse_master("#EXTM3U\nv2.m3u8\n", &error));
  CHECK_EQ(error, "line 2: a URL without #EXT-X-STREAM-INF before it");
}
