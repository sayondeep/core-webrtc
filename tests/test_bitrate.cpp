// tests/test_bitrate.cpp — Step 39b: the bitrate controller's rules, driven
// by hand (signals and times), no network.

#include "rtp/bitrate_controller.h"
#include "test.h"

using namespace wr;

namespace {

rtp::BitrateController::Signals clean() {
  rtp::BitrateController::Signals s;
  s.worst_loss = 0;
  return s;
}

}  // namespace

TEST(bitrate_starts_at_the_ceiling_and_stays_there_while_clean) {
  rtp::BitrateController c({});
  CHECK_EQ(c.bitrate(), uint32_t(4'000'000));
  for (int t = 1; t <= 5; t++) {
    auto d = c.update(t * 1000, clean());
    CHECK(!d.changed);  // already at the ceiling: +5 % is clamped away
  }
  CHECK_EQ(c.bitrate(), uint32_t(4'000'000));
}

TEST(bitrate_cuts_when_our_link_drops_or_queues_then_holds_then_grows) {
  rtp::BitrateController c({});
  rtp::BitrateController::Signals full = clean();
  full.link_drops = 12;  // the pacer gave up on 12 packets (busy link)
  auto d = c.update(1000, full);
  CHECK(d.changed);
  CHECK_EQ(d.bps, uint32_t(3'400'000));  // x 0.85
  CHECK(d.why.find("link is full") != std::string::npos);

  rtp::BitrateController::Signals busy = clean();
  busy.link_busy = 80;  // nothing dropped yet, but the link refused in 80 of ~200 rounds
  d = c.update(2000, busy);
  CHECK_EQ(d.bps, uint32_t(2'890'000));

  // A long queue alone is our own pacing (a keyframe for two viewers), not
  // the link: no cut. (The first version cut here and spiralled to the floor.)
  rtp::BitrateController::Signals queued = clean();
  queued.worst_loss = 0.05;
  queued.queue_ms = 400;
  queued.link_busy = 10;
  d = c.update(2500, queued);
  CHECK(!d.changed);
  // But 700 ms is not a keyframe: we cannot send what we make. Cut.
  queued.queue_ms = 700;
  d = c.update(2600, queued);
  CHECK(d.changed);
  CHECK(d.why.find("cannot send") != std::string::npos);
  CHECK_EQ(d.bps, uint32_t(2'456'500));

  // Clean again: hold for 2 s after the last cut, then +5 % a second.
  d = c.update(3000, clean());
  CHECK(!d.changed);
  CHECK(d.why.find("holding") != std::string::npos);
  d = c.update(4600, clean());
  CHECK(d.changed);
  CHECK_EQ(d.bps, uint32_t(2'579'325));
  d = c.update(5600, clean());
  CHECK_EQ(d.bps, uint32_t(2'708'291));
}

TEST(bitrate_cuts_by_half_the_viewers_loss_and_holds_on_some_loss) {
  rtp::BitrateController c({});
  rtp::BitrateController::Signals lossy = clean();
  lossy.worst_loss = 0.20;  // a viewer loses one packet in five
  auto d = c.update(1000, lossy);
  CHECK_EQ(d.bps, uint32_t(3'600'000));  // x (1 - 0.10)

  rtp::BitrateController::Signals some = clean();
  some.worst_loss = 0.05;  // NACK repairs this: no reason to move
  d = c.update(5000, some);
  CHECK(!d.changed);

  rtp::BitrateController::Signals unknown;  // no fresh report: hold
  d = c.update(6000, unknown);
  CHECK(!d.changed);
  CHECK(d.why.find("no fresh report") != std::string::npos);
}

TEST(bitrate_never_goes_below_the_floor) {
  rtp::BitrateController::Config cfg;
  cfg.min_bps = 1'000'000;
  rtp::BitrateController c(cfg);
  rtp::BitrateController::Signals full = clean();
  full.link_drops = 100;
  for (int t = 1; t <= 20; t++) c.update(t * 1000, full);
  CHECK_EQ(c.bitrate(), uint32_t(1'000'000));
}
