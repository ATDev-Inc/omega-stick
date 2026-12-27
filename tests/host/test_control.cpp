// components/omega_control: the pure core of main.cpp's mouse and XAC polling
// loops. Time is injected through StepInput::now (a base time_point plus
// offsets) and every hardware effect goes through a fake Ports that records
// the calls in order, so nothing sleeps and nothing touches USB.
//
// Expected values come from the constants in omega_control.hpp and the default
// DeviceSettings / DriftCompensator::Config, not from running the code.

#include <chrono>
#include <cmath>
#include <string>
#include <vector>

#include "omega_calibration.hpp"
#include "omega_control.hpp"
#include "test_harness.hpp"

namespace oc = espp::omega_control;
using Cal = espp::OmegaCalibration;
using oc::Clock;
using oc::NudgeDirection;
using std::chrono::milliseconds;

namespace {

const Clock::time_point T0 = Clock::time_point{} + std::chrono::seconds(100);

Clock::time_point at(int ms) { return T0 + milliseconds(ms); }

// The "away from the user" sign for the Y axis, honouring INVERT_NUDGE_Y.
constexpr float FORWARD_Y = oc::INVERT_NUDGE_Y ? 1.0f : -1.0f;

oc::StepInput input(float x, float y, int ms, bool recal = false, float raw_x = 0.0f,
                    float raw_y = 0.0f) {
  oc::StepInput in;
  in.stick = {x, y, raw_x, raw_y};
  in.now = at(ms);
  in.recalibration_requested = recal;
  // DeviceSettings defaults (100 ms nudge time, 0.5 enter, 0.8 exit), but with
  // nudge clicks on: they are off by default and these tests exercise them.
  in.settings.nudge_enabled = true;
  return in;
}

// An input whose sensor read failed: the sample is the stale previous one.
oc::StepInput failed_read(float x, float y, int ms, float raw_x = 0.0f, float raw_y = 0.0f) {
  oc::StepInput in = input(x, y, ms, false, raw_x, raw_y);
  in.stick.read_ok = false;
  return in;
}

// A mouse state that has taken its first sample (stick at rest) at T0.
oc::MouseState fresh_mouse() {
  oc::MouseState s;
  oc::mouse_step(s, input(0.0f, 0.0f, 0));
  return s;
}

// Expected movement for a stick axis value: truncate, then clamp to +/-127.
std::int8_t expected_delta(float axis) {
  float v = std::trunc(axis * oc::SENSITIVITY);
  v = std::fmin(127.0f, std::fmax(-127.0f, v));
  return static_cast<std::int8_t>(v);
}

// Drives the state into a held nudge at t = 100 ms with the stick at (x, y):
// the push is seen at 90 ms and confirmed at 100 ms (a nudge needs two polls).
// Returns the report of the poll that started the nudge.
oc::StepOutput enter_nudge(oc::MouseState &s, float x, float y) {
  oc::mouse_step(s, input(x, y, 90));
  return oc::mouse_step(s, input(x, y, 100));
}

struct FakePorts : oc::Ports {
  std::vector<std::string> calls;
  std::vector<oc::MouseReport> mouse;
  std::vector<oc::XacReport> xac;
  int observed{0};
  bool sweep_ok{true};
  Cal::CenterResult sweep_center;
  Cal::RangeResult sweep_range;
  oc::StickSample post_sweep;
  Clock::time_point clock{};
  Cal::CenterResult last_applied;
  Cal::RangeResult last_range;
  float live_offset_x{0.0f};
  float live_offset_y{0.0f};

  void send_mouse(const oc::MouseReport &r) override {
    calls.push_back("send_mouse");
    mouse.push_back(r);
  }
  void send_xac(const oc::XacReport &r) override {
    calls.push_back("send_xac");
    xac.push_back(r);
  }
  bool run_sweep(Cal::CenterResult &c, Cal::RangeResult &r) override {
    calls.push_back("run_sweep");
    if (sweep_ok) {
      c = sweep_center;
      r = sweep_range;
    }
    return sweep_ok;
  }
  void save_to_flash() override { calls.push_back("save"); }
  void auto_calibrated(Cal::CenterResult &c, const Cal::RangeResult &r) override {
    calls.push_back("auto_calibrated");
    last_applied = c;
    last_range = r;
  }
  void center_doubted() override { calls.push_back("center_doubted"); }
  void apply_drift(Cal::CenterResult &c, const Cal::RangeResult &r) override {
    calls.push_back("apply_drift");
    last_applied = c;
    last_range = r;
  }
  // Not recorded in `calls`, so the exact-sequence checks are unaffected.
  void refresh_manual_offset(Cal::CenterResult &c) override {
    c.manual_offset_x = live_offset_x;
    c.manual_offset_y = live_offset_y;
  }
  oc::StickSample read_stick() override {
    calls.push_back("read_stick");
    return post_sweep;
  }
  oc::Clock::time_point now() override { return clock; }
  void sensor_fault_changed(bool faulted, Cal::SensorFaultMonitor::Fault, std::uint32_t) override {
    calls.push_back(faulted ? "fault" : "recovered");
  }
  // Counted apart from `calls` so the exact-sequence checks below are unaffected.
  void sensor_observed_healthy() override { ++observed; }

  int count(const std::string &name) const {
    int n = 0;
    for (const auto &c : calls) {
      if (c == name) {
        ++n;
      }
    }
    return n;
  }
};

// enter_nudge() through mouse_tick, for the tests that check what was sent.
void enter_nudge_tick(oc::MouseState &s, FakePorts &ports, float x, float y) {
  oc::mouse_tick(s, input(x, y, 90), ports);
  oc::mouse_tick(s, input(x, y, 100), ports);
}

// Polls a mouse state every 10 ms, as the firmware does, starting from rest at
// t = 0, and totals what it sends.
struct Poller {
  oc::MouseState s = fresh_mouse();
  Cal::DeviceSettings settings = input(0.0f, 0.0f, 0).settings;
  int ms{0};
  int sum_dx{0}, sum_dy{0};
  int moved_polls{0};  // polls whose report moved the cursor
  int button_polls{0}; // polls whose report had a button down
  int wheel_polls{0};
  oc::StepOutput last;

  oc::StepOutput poll(float x, float y) {
    ms += 10;
    oc::StepInput in = input(x, y, ms);
    in.settings = settings;
    last = oc::mouse_step(s, in);
    sum_dx += last.mouse.dx;
    sum_dy += last.mouse.dy;
    moved_polls += (last.mouse.dx != 0 || last.mouse.dy != 0) ? 1 : 0;
    button_polls += last.mouse.buttons != 0 ? 1 : 0;
    wheel_polls += last.mouse.wheel != 0 ? 1 : 0;
    return last;
  }
  void hold(float x, float y, int polls) {
    for (int i = 0; i < polls; ++i) {
      poll(x, y);
    }
  }
  // A quick push to the right over three polls: 0.3, 0.6, then `peak` (0.6 or
  // more). The second poll is the first over the enter threshold, so the
  // nudge starts on the third.
  void flick_right(float peak) {
    poll(0.3f, 0.0f);
    poll(0.6f, 0.0f);
    poll(peak, 0.0f);
  }
};

const std::vector<std::string> RECAL_SEQUENCE_MOUSE = {"send_mouse", "run_sweep", "read_stick",
                                                       "send_mouse"};
const std::vector<std::string> RECAL_SEQUENCE_XAC = {"send_xac", "run_sweep", "read_stick",
                                                     "send_xac"};

} // namespace

// ---- classify_nudge ---------------------------------------------------------

TEST(control_classify_nudge_picks_the_dominant_axis) {
  CHECK(oc::classify_nudge(0.9f, 0.1f) == NudgeDirection::RIGHT);
  CHECK(oc::classify_nudge(-0.9f, 0.1f) == NudgeDirection::LEFT);
  CHECK(oc::classify_nudge(0.1f, FORWARD_Y * 0.9f) == NudgeDirection::FORWARD);
  CHECK(oc::classify_nudge(0.1f, -FORWARD_Y * 0.9f) == NudgeDirection::BACK);
}

TEST(control_classify_nudge_axis_tie_goes_to_x) {
  CHECK(oc::classify_nudge(0.5f, 0.5f) == NudgeDirection::RIGHT);
  CHECK(oc::classify_nudge(0.5f, -0.5f) == NudgeDirection::RIGHT);
  CHECK(oc::classify_nudge(-0.5f, 0.5f) == NudgeDirection::LEFT);
  CHECK(oc::classify_nudge(-0.5f, -0.5f) == NudgeDirection::LEFT);
}

// ---- nudge detection -------------------------------------------------------

TEST(control_nudge_needs_two_polls_over_the_threshold) {
  oc::MouseState s = fresh_mouse();
  // First sight of the push: a gesture is pending, nothing is sent yet.
  auto out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.9f, 90));
  CHECK(s.phase == oc::NudgePhase::PENDING);
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(out.mouse.buttons, 0);
  CHECK_EQ(out.mouse.dy, 0);
  // Still there on the next poll: the nudge starts.
  out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.9f, 100));
  CHECK(s.phase == oc::NudgePhase::HELD);
  CHECK(s.nudge == NudgeDirection::FORWARD);
  CHECK_EQ(out.mouse.buttons, 0x01);
}

TEST(control_one_bad_sample_cannot_click_and_its_movement_is_not_lost) {
  Poller p;
  p.hold(0.0f, 0.0f, 3);
  p.poll(0.9f, 0.0f); // a single wild reading
  CHECK_EQ(p.last.mouse.dx, 0);
  p.hold(0.0f, 0.0f, 20);
  CHECK(p.s.nudge == NudgeDirection::NONE);
  CHECK_EQ(p.button_polls, 0);
  // It moved the cursor exactly as it would have with no gesture detection.
  CHECK_EQ(p.sum_dx, expected_delta(0.9f));
}

TEST(control_a_failed_read_can_neither_start_nor_confirm_a_nudge) {
  // A failed read repeats the previous sample. One wild reading followed by
  // failed reads must not click, however long they go on (the sensor monitor,
  // not exercised by mouse_step, is what ends that).
  oc::MouseState s = fresh_mouse();
  oc::mouse_step(s, input(0.9f, 0.0f, 10));
  CHECK(s.phase == oc::NudgePhase::PENDING);
  for (int ms = 20; ms <= 60; ms += 10) {
    const auto out = oc::mouse_step(s, failed_read(0.9f, 0.0f, ms));
    CHECK(s.nudge == NudgeDirection::NONE);
    CHECK_EQ(out.mouse.buttons, 0);
  }
  // Nor can a stale sample that differs from the last good one start one.
  oc::MouseState t = fresh_mouse();
  for (int ms = 10; ms <= 60; ms += 10) {
    oc::mouse_step(t, failed_read(0.9f, 0.0f, ms));
    CHECK(t.phase == oc::NudgePhase::IDLE);
    CHECK(t.nudge == NudgeDirection::NONE);
  }
}

TEST(control_nudge_is_recognised_on_any_poll_not_only_every_nudge_time) {
  // The same flick started at ten different offsets inside one 100 ms nudge
  // time always starts the nudge on its third poll.
  for (int offset = 0; offset < 10; ++offset) {
    Poller p;
    p.hold(0.0f, 0.0f, 3 + offset);
    p.flick_right(0.9f);
    CHECK(p.s.nudge == NudgeDirection::RIGHT);
    CHECK_EQ(p.last.mouse.buttons, 0x02);
    CHECK_EQ(p.button_polls, 1);
    CHECK_EQ(p.moved_polls, 0);
  }
}

TEST(control_nudge_ignores_a_sub_threshold_rise) {
  Poller p;
  p.poll(0.0f, FORWARD_Y * 0.3f); // rise 0.3 < 0.5
  p.hold(0.0f, FORWARD_Y * 0.3f, 20);
  CHECK(p.s.nudge == NudgeDirection::NONE);
  CHECK_EQ(p.button_polls, 0);
  // Plain cursor motion, and none of it lost.
  CHECK_EQ(p.last.mouse.dy, expected_delta(FORWARD_Y * 0.3f));
  CHECK_EQ(p.sum_dy, 21 * expected_delta(FORWARD_Y * 0.3f));
}

TEST(control_a_slow_push_moves_the_cursor_at_once_and_never_clicks) {
  // 0.02 per poll: half the pace of the slowest nudge is 0.025 per poll.
  Poller p;
  for (int k = 1; k <= 45; ++k) {
    const float x = 0.02f * static_cast<float>(k);
    p.poll(x, 0.0f);
    CHECK(p.s.phase == oc::NudgePhase::IDLE);
    CHECK_EQ(p.last.mouse.dx, expected_delta(x));
  }
  CHECK_EQ(p.button_polls, 0);
}

TEST(control_a_rise_that_takes_longer_than_the_nudge_time_is_not_a_nudge) {
  // 0.03 per poll is fast enough to be watched, but takes 170 ms to cover the
  // 0.5 enter threshold, longer than the 100 ms nudge time.
  Poller p;
  int expected_sum = 0;
  for (int k = 1; k <= 20; ++k) {
    const float x = 0.03f * static_cast<float>(k);
    p.poll(x, 0.0f);
    expected_sum += expected_delta(x);
  }
  for (int k = 0; k < 20; ++k) {
    p.poll(0.6f, 0.0f);
    expected_sum += expected_delta(0.6f);
  }
  CHECK(p.s.nudge == NudgeDirection::NONE);
  CHECK_EQ(p.button_polls, 0);
  CHECK_EQ(p.sum_dx, expected_sum);
}

TEST(control_a_fast_push_that_stops_short_starts_late_but_loses_no_movement) {
  Poller p;
  int expected_sum = expected_delta(0.2f) + expected_delta(0.4f);
  p.poll(0.2f, 0.0f);
  p.poll(0.4f, 0.0f);
  CHECK(p.s.phase == oc::NudgePhase::PENDING);
  CHECK_EQ(p.moved_polls, 0);
  int first_moved_ms = 0;
  for (int k = 0; k < 20; ++k) {
    p.poll(0.4f, 0.0f);
    expected_sum += expected_delta(0.4f);
    if (first_moved_ms == 0 && p.moved_polls > 0) {
      first_moved_ms = p.ms;
    }
  }
  CHECK(first_moved_ms > 0);
  CHECK(first_moved_ms <= 100); // within the nudge time of the push starting
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(p.button_polls, 0);
  CHECK_EQ(p.sum_dx, expected_sum);
}

TEST(control_withheld_movement_larger_than_one_report_follows_in_the_next) {
  // A long nudge time and a push that stops just short of the enter threshold:
  // 300 ms of movement at 0.45 is 30 polls of 6 counts, more than one report.
  Poller p;
  p.settings.nudge_hold_time = milliseconds(300);
  int expected_sum = 0;
  for (int k = 0; k < 40; ++k) {
    p.poll(0.45f, 0.0f);
    expected_sum += expected_delta(0.45f);
    CHECK(p.last.mouse.dx <= 127);
  }
  CHECK_EQ(p.button_polls, 0);
  CHECK_EQ(p.sum_dx, expected_sum);
  CHECK_EQ(p.s.owed_dx, 0);
}

TEST(control_a_nudge_does_not_discard_movement_owed_from_before_it) {
  // 300 ms at 0.45 is rejected as a nudge at t=300 and is owed 180 counts: one
  // report takes 127 and 53 are left. A real nudge starts on the very next
  // polls. It drops its own withheld movement, not those 53 counts: they wait
  // through the nudge and go out when the cursor is given back.
  Poller p;
  p.settings.nudge_hold_time = milliseconds(300);
  p.hold(0.45f, 0.0f, 30);
  const int owed_total = 30 * expected_delta(0.45f);
  CHECK_EQ(p.sum_dx, 127);
  CHECK_EQ(p.s.owed_dx, owed_total - 127);
  p.poll(1.0f, 0.0f);
  p.poll(1.0f, 0.0f);
  CHECK(p.s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(p.s.pending_dx, 0);
  CHECK_EQ(p.s.owed_dx, owed_total - 127); // untouched by the nudge
  CHECK_EQ(p.sum_dx, 127);                 // and not sent while the button is down
  while (p.ms < 1000) {
    p.poll(0.0f, 0.0f);
  }
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(p.sum_dx, owed_total);
  CHECK_EQ(p.s.owed_dx, 0);
  CHECK_EQ(p.sum_dy, 0);
}

// ---- cursor stays still around a nudge --------------------------------------

TEST(control_a_quick_nudge_and_release_never_moves_the_cursor) {
  Poller p;
  p.hold(0.0f, 0.0f, 3);
  p.flick_right(0.9f); // the nudge starts on the poll at t = 60 ms
  CHECK(p.s.nudge == NudgeDirection::RIGHT);
  // Let go straight away: back through 0.6, 0.3 and 0.1 to rest.
  p.poll(0.6f, 0.0f);
  p.poll(0.3f, 0.0f);
  p.poll(0.1f, 0.0f);
  p.hold(0.0f, 0.0f, 30);
  CHECK(p.s.nudge == NudgeDirection::NONE);
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(p.moved_polls, 0);
  CHECK_EQ(p.sum_dx, 0);
  // The click lasted the nudge time: ten 10 ms polls with the button down.
  CHECK_EQ(p.button_polls, 10);
}

TEST(control_nudge_lasts_the_nudge_time_then_ends_at_the_exit_threshold) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, 0.0f, FORWARD_Y * 0.9f); // starts at t = 100 ms
  CHECK(s.nudge == NudgeDirection::FORWARD);

  // Before the nudge time has passed even a released stick does not end it.
  oc::mouse_step(s, input(0.0f, 0.0f, 150));
  CHECK(s.nudge == NudgeDirection::FORWARD);
  oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.9f, 190));
  CHECK(s.nudge == NudgeDirection::FORWARD);

  // After it, magnitude 0.85 is above the 0.8 exit threshold: still held.
  oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.85f, 200));
  CHECK(s.nudge == NudgeDirection::FORWARD);
  oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.85f, 250));
  CHECK(s.nudge == NudgeDirection::FORWARD);

  // 0.79 is below it: released on that very poll, not at a later boundary.
  const auto out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.79f, 260));
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK(s.phase == oc::NudgePhase::SETTLING);
  CHECK_EQ(out.mouse.buttons, 0);
  CHECK_EQ(out.mouse.dy, 0);
}

TEST(control_a_nudge_that_stays_below_the_exit_threshold_clicks_once_and_keeps_still) {
  // Pushed to 0.6 and held there. 0.6 never reaches the 0.8 exit threshold,
  // so the click ends after the nudge time, and the cursor must not start
  // moving although the stick is still deflected.
  Poller p;
  p.flick_right(0.6f);
  CHECK(p.s.nudge == NudgeDirection::RIGHT);
  p.hold(0.6f, 0.0f, 200);
  CHECK(p.s.nudge == NudgeDirection::NONE);
  CHECK(p.s.phase == oc::NudgePhase::SETTLING);
  CHECK_EQ(p.button_polls, 10);
  CHECK_EQ(p.moved_polls, 0);
  // Back to rest: ordinary movement again.
  p.poll(0.3f, 0.0f);
  p.hold(0.0f, 0.0f, 5);
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(p.moved_polls, 0);
  for (int k = 1; k <= 10; ++k) {
    const float x = 0.02f * static_cast<float>(k);
    p.poll(x, 0.0f);
    CHECK_EQ(p.last.mouse.dx, expected_delta(x));
  }
}

TEST(control_cursor_stays_still_while_the_stick_returns_after_a_held_nudge) {
  Poller p;
  p.flick_right(0.95f);
  p.hold(0.95f, 0.0f, 50); // held well past the nudge time: button stays down
  CHECK(p.s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(p.button_polls, 51);
  // A slow return stroke, 0.05 per poll, from the 0.8 exit threshold down:
  // the button comes up on its first poll.
  for (int k = 16; k >= 0; --k) {
    p.poll(0.05f * static_cast<float>(k), 0.0f);
    CHECK_EQ(p.last.mouse.buttons, 0);
  }
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(p.moved_polls, 0);
  CHECK_EQ(p.button_polls, 51);
}

TEST(control_pushing_out_again_after_a_nudge_gives_the_cursor_back) {
  // The way out when the stick does not come back to rest: push it out by
  // NUDGE_SETTLE_BREAKOUT (0.2) from the lowest point since the nudge ended.
  Poller p;
  p.flick_right(0.95f);
  p.hold(0.95f, 0.0f, 20);
  p.poll(0.6f, 0.0f);
  p.hold(0.3f, 0.0f, 20); // parked at 0.3, never at rest
  CHECK(p.s.phase == oc::NudgePhase::SETTLING);
  CHECK_EQ(p.moved_polls, 0);
  // Slowly outward, 0.02 per poll (too slow to be a second nudge).
  for (int k = 1; k <= 7; ++k) {
    p.poll(0.3f + 0.02f * static_cast<float>(k), 0.0f); // up to 0.44
  }
  CHECK(p.s.phase == oc::NudgePhase::SETTLING);
  CHECK_EQ(p.moved_polls, 0);
  for (int k = 8; k <= 13; ++k) {
    p.poll(0.3f + 0.02f * static_cast<float>(k), 0.0f); // up to 0.56
  }
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(p.last.mouse.dx, expected_delta(0.56f));
  CHECK_EQ(p.button_polls, 21);
}

TEST(control_a_second_nudge_before_the_stick_is_back_at_rest_still_clicks) {
  Poller p;
  p.flick_right(0.95f);
  p.hold(0.95f, 0.0f, 20);
  const int first_click_polls = p.button_polls;
  p.poll(0.5f, 0.0f);
  p.hold(0.2f, 0.0f, 3); // most of the way back, not at rest
  CHECK(p.s.phase == oc::NudgePhase::SETTLING);
  // Second flick from 0.2.
  p.poll(0.5f, 0.0f);
  p.poll(0.9f, 0.0f);
  p.poll(0.9f, 0.0f);
  CHECK(p.s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(p.button_polls, first_click_polls + 1);
  CHECK_EQ(p.moved_polls, 0);
}

TEST(control_a_second_nudge_that_crosses_the_breakout_over_several_polls_still_clicks) {
  // The second rise goes 0.2 to 0.77 in 60 ms, more than the enter threshold
  // within the nudge time, but it takes three polls to get NUDGE_SETTLE_BREAKOUT
  // above the low point. It must be measured from where it started (0.2), not
  // from the poll before the breakout (0.39), or it never reaches the threshold.
  Poller p;
  int presses = 0;
  bool down = false;
  const auto poll = [&](float x) {
    p.poll(x, 0.0f);
    const bool now_down = p.last.mouse.buttons != 0;
    presses += (now_down && !down) ? 1 : 0;
    down = now_down;
  };
  for (int k = 0; k < 10; ++k) {
    poll(0.95f); // t = 10 .. 100: the first nudge
  }
  poll(0.8f);
  poll(0.6f);
  for (int k = 0; k < 8; ++k) {
    poll(0.2f); // t = 130 .. 200: most of the way back, not at rest
  }
  CHECK(p.s.phase == oc::NudgePhase::SETTLING);
  CHECK_EQ(presses, 1);
  for (float x : {0.30f, 0.39f, 0.48f, 0.57f, 0.67f, 0.77f}) {
    poll(x); // t = 210 .. 260
  }
  for (int k = 0; k < 7; ++k) {
    poll(0.77f); // t = 270 .. 330
  }
  CHECK_EQ(presses, 2);
  CHECK(p.s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(p.moved_polls, 0);
}

TEST(control_a_slow_push_out_while_settling_still_gives_the_cursor_back) {
  // Following a rise while settling must not turn a slow push into a gesture:
  // 0.02 a poll is under the nudge pace, so the breakout hands over to IDLE.
  Poller p;
  p.flick_right(0.95f);
  p.hold(0.95f, 0.0f, 20);
  p.poll(0.5f, 0.0f);
  p.hold(0.2f, 0.0f, 3);
  CHECK(p.s.phase == oc::NudgePhase::SETTLING);
  const int clicks = p.button_polls;
  for (int k = 1; k <= 20; ++k) {
    p.poll(0.2f + 0.02f * static_cast<float>(k), 0.0f);
  }
  CHECK(p.s.phase == oc::NudgePhase::IDLE);
  CHECK(p.moved_polls > 0);
  CHECK_EQ(p.button_polls, clicks);
}

TEST(control_a_10_ms_nudge_time_works_with_real_poll_intervals) {
  // The loop sleeps 10 ms after its sensor and HID work, so real intervals are
  // a little over 10 ms. With the nudge time at the console's smallest step
  // (10 ms), a jump over the threshold in one interval is still a nudge.
  const auto step = [](oc::MouseState &s, float x, int ms) {
    oc::StepInput in = input(x, 0.0f, ms);
    in.settings.nudge_hold_time = milliseconds(10);
    return oc::mouse_step(s, in);
  };
  {
    oc::MouseState s = fresh_mouse();
    const auto first = step(s, 0.9f, 11);
    CHECK_EQ(first.mouse.buttons, 0);
    CHECK_EQ(first.mouse.dx, 0);
    const auto second = step(s, 0.9f, 22);
    CHECK_EQ(second.mouse.buttons, 0x02);
    CHECK_EQ(second.mouse.dx, 0);
    CHECK(s.nudge == NudgeDirection::RIGHT);
  }
  {
    // Exactly 10 ms apart, as before.
    oc::MouseState s = fresh_mouse();
    step(s, 0.9f, 10);
    CHECK_EQ(step(s, 0.9f, 20).mouse.buttons, 0x02);
  }
  {
    // A rise that needs two intervals does not fit in 10 ms: no click, and the
    // movement is all sent.
    oc::MouseState s = fresh_mouse();
    int sum_dx = 0;
    std::uint8_t buttons = 0;
    const float xs[] = {0.45f, 0.9f, 0.9f, 0.9f};
    int expected = 0;
    for (int k = 0; k < 4; ++k) {
      const auto out = step(s, xs[k], 11 * (k + 1));
      sum_dx += out.mouse.dx;
      buttons |= out.mouse.buttons;
      expected += expected_delta(xs[k]);
    }
    CHECK_EQ(buttons, 0);
    CHECK_EQ(sum_dx, expected);
  }
  {
    // One long gap is not a short nudge: after 200 ms without a poll, a push
    // to 0.9 is slower than the nudge pace and moves the cursor at once.
    oc::MouseState s = fresh_mouse();
    const auto out = step(s, 0.9f, 200);
    CHECK_EQ(out.mouse.dx, expected_delta(0.9f));
    CHECK_EQ(step(s, 0.9f, 211).mouse.buttons, 0);
  }
}

TEST(control_nudge_time_is_clamped_inside_the_control_loop) {
  {
    // Zero: no division by zero, and no nudge can fit in it, so a hard push
    // is plain movement from the first poll.
    Poller p;
    p.settings.nudge_hold_time = milliseconds(0);
    for (int k = 0; k < 30; ++k) {
      p.poll(0.9f, 0.0f);
      CHECK_EQ(p.last.mouse.dx, expected_delta(0.9f));
    }
    CHECK_EQ(p.button_polls, 0);
  }
  {
    // An hour: movement is withheld for NUDGE_MAX_TIME (1 s) at most.
    Poller p;
    p.settings.nudge_hold_time = std::chrono::hours(1);
    int expected_sum = 0;
    for (int k = 0; k < 110; ++k) {
      p.poll(0.4f, 0.0f);
      expected_sum += expected_delta(0.4f);
    }
    CHECK(p.s.phase == oc::NudgePhase::IDLE);
    CHECK_EQ(p.button_polls, 0);
    CHECK_EQ(p.sum_dx, expected_sum);
  }
}

// ---- per-report output ------------------------------------------------------

TEST(control_forward_sets_button_1_right_sets_button_2_none_clears) {
  {
    oc::MouseState s = fresh_mouse();
    const auto out = enter_nudge(s, 0.0f, FORWARD_Y * 0.9f);
    CHECK_EQ(out.mouse.buttons, 0x01);
  }
  oc::MouseState s = fresh_mouse();
  auto out = enter_nudge(s, 0.9f, 0.0f);
  CHECK(s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(out.mouse.buttons, 0x02);
  // Released once the nudge time has passed: buttons clear.
  out = oc::mouse_step(s, input(0.0f, 0.0f, 200));
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(out.mouse.buttons, 0);
}

TEST(control_no_cursor_motion_while_nudging) {
  oc::MouseState s = fresh_mouse();
  const auto out = enter_nudge(s, 0.9f, 0.0f);
  CHECK_EQ(out.mouse.dx, 0);
  CHECK_EQ(out.mouse.dy, 0);
  const auto later = oc::mouse_step(s, input(0.9f, 0.3f, 110));
  CHECK_EQ(later.mouse.dx, 0);
  CHECK_EQ(later.mouse.dy, 0);
}

TEST(control_none_state_motion_is_stick_times_sensitivity) {
  // The stick is already there on the first sample, so no gesture is pending.
  oc::MouseState s;
  oc::mouse_step(s, input(0.5f, -0.25f, 0));
  const auto out = oc::mouse_step(s, input(0.5f, -0.25f, 10));
  CHECK_EQ(out.mouse.dx, expected_delta(0.5f));
  CHECK_EQ(out.mouse.dy, expected_delta(-0.25f));
  CHECK_EQ(out.mouse.wheel, 0);
  CHECK_EQ(out.mouse.buttons, 0);
  CHECK(out.send_report);
}

TEST(control_none_state_motion_clamps_to_127) {
  oc::MouseState s;
  oc::mouse_step(s, input(10.0f, -10.0f, 0));
  const auto out = oc::mouse_step(s, input(10.0f, -10.0f, 10)); // 150 counts before clamping
  CHECK_EQ(out.mouse.dx, 127);
  CHECK_EQ(out.mouse.dy, -127);
}

TEST(control_scroll_left_and_back_tick_every_divider_poll_only) {
  for (const bool left : {true, false}) {
    oc::MouseState s = fresh_mouse();
    const float x = left ? -0.9f : 0.0f;
    const float y = left ? 0.0f : -FORWARD_Y * 0.9f;
    const std::int8_t expected = left ? oc::SCROLL_STEP : -oc::SCROLL_STEP;
    // The entry poll (at 100 ms) counts as poll 1.
    for (int poll = 1; poll <= 2 * oc::SCROLL_POLL_DIVIDER; ++poll) {
      const auto out =
          poll == 1 ? enter_nudge(s, x, y) : oc::mouse_step(s, input(x, y, 100 + (poll - 1) * 10));
      CHECK(s.nudge == (left ? NudgeDirection::LEFT : NudgeDirection::BACK));
      const bool tick = poll % oc::SCROLL_POLL_DIVIDER == 0;
      CHECK_EQ(out.mouse.wheel, tick ? expected : 0);
      CHECK_EQ(out.mouse.buttons, 0);
    }
  }
}

TEST(control_scroll_count_resets_on_nudge_entry) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, -0.9f, 0.0f); // LEFT, poll 1
  oc::mouse_step(s, input(-0.9f, 0.0f, 110));
  oc::mouse_step(s, input(-0.9f, 0.0f, 120));
  CHECK_EQ(s.scroll_poll_count, 3);
  oc::mouse_step(s, input(0.0f, 0.0f, 200)); // released: NONE
  CHECK(s.nudge == NudgeDirection::NONE);
  // Nudge again; the count restarts from the entry poll.
  oc::mouse_step(s, input(-0.9f, 0.0f, 290));
  oc::mouse_step(s, input(-0.9f, 0.0f, 300));
  CHECK(s.nudge == NudgeDirection::LEFT);
  CHECK_EQ(s.scroll_poll_count, 1);
  for (int poll = 2; poll <= oc::SCROLL_POLL_DIVIDER; ++poll) {
    const auto out = oc::mouse_step(s, input(-0.9f, 0.0f, 300 + (poll - 1) * 10));
    CHECK_EQ(out.mouse.wheel, poll == oc::SCROLL_POLL_DIVIDER ? oc::SCROLL_STEP : 0);
  }
}

// ---- recalibration ----------------------------------------------------------

TEST(control_mouse_recalibration_while_nudge_forward_sends_neutral_around_the_sweep) {
  FakePorts ports;
  ports.clock = at(5000);
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0), ports);
  enter_nudge_tick(s, ports, 0.0f, FORWARD_Y * 0.9f);
  CHECK(s.nudge == NudgeDirection::FORWARD);
  CHECK_EQ(ports.mouse.back().buttons, 0x01); // the button is held going in
  ports.calls.clear();
  ports.mouse.clear();

  oc::mouse_tick(s, input(0.0f, FORWARD_Y * 0.9f, 110, true), ports);

  CHECK(ports.calls == RECAL_SEQUENCE_MOUSE);
  CHECK_EQ(ports.mouse.size(), size_t{2});
  for (const auto &r : ports.mouse) {
    CHECK_EQ(r.buttons, 0);
    CHECK_EQ(r.dx, 0);
    CHECK_EQ(r.dy, 0);
    CHECK_EQ(r.wheel, 0);
  }
  CHECK(s.nudge == NudgeDirection::NONE);
}

TEST(control_mouse_recalibration_step_is_neutral_and_skips_nudge_and_drift) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, 0.0f, FORWARD_Y * 0.9f);
  const auto out = oc::mouse_step(s, input(0.9f, 0.0f, 200, true));
  CHECK(out.send_report);
  CHECK(out.run_recalibration);
  CHECK(!out.drift_applied);
  CHECK(!out.save_calibration);
  CHECK_EQ(out.mouse.buttons, 0);
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(s.scroll_poll_count, 0);
}

TEST(control_xac_recalibration_sends_neutral_around_the_sweep) {
  FakePorts ports;
  ports.clock = at(5000);
  oc::XacState s;
  oc::xac_tick(s, input(0.7f, -0.6f, 0), ports);
  CHECK_NEAR(ports.xac.back().x, 0.7f, 1e-6);
  CHECK_NEAR(ports.xac.back().y, -0.6f, 1e-6);
  ports.calls.clear();
  ports.xac.clear();

  oc::xac_tick(s, input(0.7f, -0.6f, 5, true), ports);

  CHECK(ports.calls == RECAL_SEQUENCE_XAC);
  CHECK_EQ(ports.xac.size(), size_t{2});
  for (const auto &r : ports.xac) {
    CHECK_NEAR(r.x, 0.0f, 0.0);
    CHECK_NEAR(r.y, 0.0f, 0.0);
  }
}

TEST(control_recalibration_restarts_the_rise_measurement_from_the_post_sweep_sample) {
  FakePorts ports;
  ports.clock = at(1000);
  ports.post_sweep = {0.0f, FORWARD_Y * 0.9f, 0.0f, 0.0f}; // stick still held after the sweep
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0), ports);
  oc::mouse_tick(s, input(0.0f, 0.0f, 500, true), ports);
  CHECK(s.last_time == at(1000));
  CHECK_NEAR(s.last_mag, 0.9f, 1e-6);
  CHECK(s.phase == oc::NudgePhase::IDLE);

  // The stick has not moved since the post-sweep sample, so there is no rise:
  // no gesture, and the cursor follows the stick at once. (Measured against
  // the pre-sweep rest reading this would wrongly start a nudge.)
  for (int ms = 1010; ms <= 1200; ms += 10) {
    const auto out = oc::mouse_step(s, input(0.0f, FORWARD_Y * 0.9f, ms));
    CHECK(s.nudge == NudgeDirection::NONE);
    CHECK(s.phase == oc::NudgePhase::IDLE);
    CHECK_EQ(out.mouse.dy, expected_delta(FORWARD_Y * 0.9f));
  }
}

TEST(control_recalibration_resets_the_drift_compensator) {
  // Idle since t = 0; the sweep would have let a nudge through at t = 2000 if
  // the idle timer still spanned it.
  FakePorts ports;
  ports.clock = at(1950);
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  oc::mouse_tick(s, input(0.0f, 0.0f, 1900, true, 5.0f, 5.0f), ports);
  ports.calls.clear();

  oc::mouse_tick(s, input(0.0f, 0.0f, 2000, false, 5.0f, 5.0f), ports); // idle restarts
  CHECK_EQ(ports.count("apply_drift"), 0);
  oc::mouse_tick(s, input(0.0f, 0.0f, 3999, false, 5.0f, 5.0f), ports);
  CHECK_EQ(ports.count("apply_drift"), 0);
  oc::mouse_tick(s, input(0.0f, 0.0f, 4000, false, 5.0f, 5.0f), ports);
  CHECK_EQ(ports.count("apply_drift"), 1);
}

TEST(control_recalibration_success_stores_the_new_calibration) {
  FakePorts ports;
  ports.clock = at(1000);
  ports.sweep_center.center_x = 12.5f;
  ports.sweep_center.deadzone = 0.07f;
  ports.sweep_range.usable_radius = 40.0f;
  oc::MouseState s;
  s.common.center.center_x = 1.0f;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0), ports);
  oc::mouse_tick(s, input(0.0f, 0.0f, 10, true), ports);
  CHECK_NEAR(s.common.center.center_x, 12.5f, 0.0);
  CHECK_NEAR(s.common.center.deadzone, 0.07f, 1e-9);
  CHECK_NEAR(s.common.range.usable_radius, 40.0f, 0.0);
}

TEST(control_recalibration_failure_still_sends_neutral_and_keeps_the_old_calibration) {
  FakePorts ports;
  ports.sweep_ok = false;
  ports.sweep_center.center_x = 99.0f; // must not be adopted
  ports.clock = at(1000);
  oc::MouseState s;
  s.common.center.center_x = 1.0f;
  // A consistent old calibration: usable_radius is the weakest side's reach,
  // so self-calibration (D27) has nothing to learn from the raw 0 reading.
  s.common.range.min_x = -30.0f;
  s.common.range.max_x = 30.0f;
  s.common.range.min_y = -30.0f;
  s.common.range.max_y = 30.0f;
  s.common.range.usable_radius = 30.0f;
  oc::mouse_tick(s, input(0.0f, FORWARD_Y * 0.9f, 0), ports);
  ports.calls.clear();
  ports.mouse.clear();

  oc::mouse_tick(s, input(0.0f, FORWARD_Y * 0.9f, 10, true), ports);

  CHECK(ports.calls == RECAL_SEQUENCE_MOUSE);
  CHECK_EQ(ports.mouse.front().buttons, 0);
  CHECK_EQ(ports.mouse.back().buttons, 0);
  CHECK_NEAR(s.common.center.center_x, 1.0f, 0.0);
  CHECK_NEAR(s.common.range.usable_radius, 30.0f, 0.0);
  CHECK(s.nudge == NudgeDirection::NONE);
}

TEST(control_xac_recalibration_failure_keeps_the_old_calibration) {
  FakePorts ports;
  ports.sweep_ok = false;
  ports.sweep_center.center_x = 99.0f;
  oc::XacState s;
  s.common.center.center_x = 1.0f;
  oc::xac_tick(s, input(0.0f, 0.0f, 0, true), ports);
  CHECK(ports.calls == RECAL_SEQUENCE_XAC);
  CHECK_NEAR(s.common.center.center_x, 1.0f, 0.0);
}

// ---- drift ------------------------------------------------------------------

TEST(control_drift_applies_after_the_dwell_and_pushes_the_new_center) {
  FakePorts ports;
  const oc::DriftCompensator::Config dc; // defaults: 2 s dwell, 2% blend
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  oc::mouse_tick(s, input(0.0f, 0.0f, 1999, false, 5.0f, 5.0f), ports);
  CHECK_EQ(ports.count("apply_drift"), 0);
  ports.calls.clear();

  oc::mouse_tick(s, input(0.0f, 0.0f, 2000, false, 5.0f, 5.0f), ports);

  const std::vector<std::string> expected = {"send_mouse", "apply_drift"};
  CHECK(ports.calls == expected);
  CHECK_NEAR(ports.last_applied.center_x, 5.0f * dc.blend_rate, 1e-6);
  CHECK_NEAR(s.common.center.center_y, 5.0f * dc.blend_rate, 1e-6);
}

TEST(control_drift_uses_the_live_manual_offset_after_a_live_clear) {
  // Cached trim 0.4, then the console clears it. The stick rests at raw 0,
  // which is the new effective center, so drift must not move the center and
  // the output must stay neutral.
  FakePorts ports;
  ports.live_offset_x = 0.0f;
  ports.live_offset_y = 0.0f;

  oc::MouseState m;
  m.common.center.manual_offset_x = 0.4f;
  m.common.center.manual_offset_y = 0.4f;
  for (int t = 0; t <= 6000; t += 500) {
    oc::mouse_tick(m, input(0.0f, 0.0f, t, false, 0.0f, 0.0f), ports);
  }
  CHECK(ports.count("apply_drift") > 0);
  CHECK_NEAR(m.common.center.center_x, 0.0f, 0.0);
  CHECK_NEAR(m.common.center.center_y, 0.0f, 0.0);
  CHECK_NEAR(m.common.center.manual_offset_x, 0.0f, 0.0);
  for (const auto &r : ports.mouse) {
    CHECK_EQ(r.dx, 0);
    CHECK_EQ(r.dy, 0);
  }

  oc::XacState x;
  x.common.center.manual_offset_x = 0.4f;
  x.common.center.manual_offset_y = 0.4f;
  for (int t = 0; t <= 6000; t += 500) {
    oc::xac_tick(x, input(0.0f, 0.0f, t, false, 0.0f, 0.0f), ports);
  }
  CHECK_NEAR(x.common.center.center_x, 0.0f, 0.0);
  CHECK_NEAR(x.common.center.center_y, 0.0f, 0.0);
  for (const auto &r : ports.xac) {
    CHECK_NEAR(r.x, 0.0f, 0.0);
    CHECK_NEAR(r.y, 0.0f, 0.0);
  }
}

TEST(control_drift_respects_the_minimum_interval) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  oc::mouse_tick(s, input(0.0f, 0.0f, 2000, false, 5.0f, 5.0f), ports);
  oc::mouse_tick(s, input(0.0f, 0.0f, 2499, false, 5.0f, 5.0f), ports);
  CHECK_EQ(ports.count("apply_drift"), 1);
  oc::mouse_tick(s, input(0.0f, 0.0f, 2500, false, 5.0f, 5.0f), ports);
  CHECK_EQ(ports.count("apply_drift"), 2);
}

TEST(control_drift_is_not_applied_while_the_stick_is_moving) {
  FakePorts ports;
  oc::MouseState s;
  // Magnitude 0.1 is above the 0.05 idle threshold but far below any nudge.
  for (int ms = 0; ms <= 6000; ms += 100) {
    oc::mouse_tick(s, input(0.1f, 0.0f, ms, false, 5.0f, 5.0f), ports);
  }
  CHECK_EQ(ports.count("apply_drift"), 0);
  CHECK_NEAR(s.common.center.center_x, 0.0f, 0.0);
}

TEST(control_mouse_saves_to_flash_on_every_nth_drift_nudge_only) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  for (int k = 1; k <= 2 * oc::SAVE_EVERY_N_NUDGES; ++k) {
    ports.calls.clear();
    oc::mouse_tick(s, input(0.0f, 0.0f, 2000 + 500 * (k - 1), false, 5.0f, 5.0f), ports);
    CHECK_EQ(ports.count("apply_drift"), 1);
    CHECK_EQ(ports.count("save"), k % oc::SAVE_EVERY_N_NUDGES == 0 ? 1 : 0);
  }
  CHECK_EQ(s.common.drift_nudge_count, 2 * oc::SAVE_EVERY_N_NUDGES);
}

TEST(control_xac_saves_to_flash_on_every_nth_drift_nudge_only) {
  FakePorts ports;
  oc::XacState s;
  oc::xac_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  for (int k = 1; k <= 2 * oc::SAVE_EVERY_N_NUDGES; ++k) {
    ports.calls.clear();
    oc::xac_tick(s, input(0.0f, 0.0f, 2000 + 500 * (k - 1), false, 5.0f, 5.0f), ports);
    const std::vector<std::string> expected =
        k % oc::SAVE_EVERY_N_NUDGES == 0
            ? std::vector<std::string>{"send_xac", "apply_drift", "save"}
            : std::vector<std::string>{"send_xac", "apply_drift"};
    CHECK(ports.calls == expected);
  }
}

TEST(control_xac_report_mirrors_the_mapped_stick) {
  oc::XacState s;
  const auto out = oc::xac_step(s, input(0.25f, -0.75f, 0));
  CHECK(out.send_report);
  CHECK_NEAR(out.xac.x, 0.25f, 1e-6);
  CHECK_NEAR(out.xac.y, -0.75f, 1e-6);
}

TEST(control_xac_drift_is_not_applied_while_the_stick_is_moving) {
  FakePorts ports;
  oc::XacState s;
  for (int ms = 0; ms <= 6000; ms += 100) {
    oc::xac_tick(s, input(0.1f, 0.0f, ms, false, 5.0f, 5.0f), ports);
  }
  CHECK_EQ(ports.count("apply_drift"), 0);
}

// ---- nudge on/off switch (DeviceSettings::nudge_enabled) --------------------

namespace {

oc::StepInput nudge_off(oc::StepInput in) {
  in.settings.nudge_enabled = false;
  return in;
}

} // namespace

TEST(control_mouse_nudge_disabled_never_starts_a_nudge) {
  // Each push would nudge with the switch on...
  struct Push {
    float x{}, y{};
    NudgeDirection when_on{};
  };
  const Push pushes[] = {{0.9f, 0.0f, NudgeDirection::RIGHT},
                         {-0.9f, 0.0f, NudgeDirection::LEFT},
                         {0.0f, FORWARD_Y * 0.9f, NudgeDirection::FORWARD},
                         {0.0f, -FORWARD_Y * 0.9f, NudgeDirection::BACK}};
  for (const auto &p : pushes) {
    oc::MouseState on = fresh_mouse();
    enter_nudge(on, p.x, p.y);
    CHECK(on.nudge == p.when_on);

    // ...and with it off the same pushes only move the cursor, however long
    // they are held.
    FakePorts ports;
    oc::MouseState s = fresh_mouse();
    for (int ms = 100; ms <= 500; ms += 10) {
      oc::mouse_tick(s, nudge_off(input(p.x, p.y, ms)), ports);
      CHECK(s.nudge == NudgeDirection::NONE);
      CHECK_EQ(ports.mouse.back().buttons, 0);
      CHECK_EQ(ports.mouse.back().wheel, 0);
      CHECK_EQ(ports.mouse.back().dx, expected_delta(p.x));
      CHECK_EQ(ports.mouse.back().dy, expected_delta(p.y));
    }
  }
}

TEST(control_mouse_turning_nudge_off_mid_hold_releases_at_once) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  enter_nudge_tick(s, ports, 0.0f, FORWARD_Y * 0.9f);
  CHECK(s.nudge == NudgeDirection::FORWARD);
  CHECK_EQ(ports.mouse.back().buttons, 0x01);

  // Switched off before the nudge time has passed, with the stick still
  // pushed: the button comes up on this tick and the cursor follows the stick
  // again.
  oc::mouse_tick(s, nudge_off(input(0.0f, FORWARD_Y * 0.9f, 150)), ports);
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(ports.mouse.back().buttons, 0);
  CHECK_EQ(ports.mouse.back().dy, expected_delta(FORWARD_Y * 0.9f));
}

TEST(control_mouse_turning_nudge_off_mid_scroll_stops_the_wheel) {
  oc::MouseState s = fresh_mouse();
  enter_nudge(s, -0.9f, 0.0f);
  CHECK(s.nudge == NudgeDirection::LEFT);
  for (int ms = 110; ms <= 300; ms += 10) {
    const auto out = oc::mouse_step(s, nudge_off(input(-0.9f, 0.0f, ms)));
    CHECK(s.nudge == NudgeDirection::NONE);
    CHECK_EQ(out.mouse.wheel, 0);
    CHECK_EQ(out.mouse.buttons, 0);
    CHECK_EQ(out.mouse.dx, expected_delta(-0.9f));
  }
}

TEST(control_mouse_turning_nudge_back_on_does_not_nudge_from_a_stale_reading) {
  oc::MouseState s = fresh_mouse();
  // Pushed far while off, across several windows.
  for (int ms = 100; ms <= 300; ms += 10) {
    oc::mouse_step(s, nudge_off(input(0.9f, 0.0f, ms)));
  }
  // Back on with the stick still there: no change in magnitude, no nudge.
  for (int ms = 310; ms <= 500; ms += 10) {
    oc::mouse_step(s, input(0.9f, 0.0f, ms));
    CHECK(s.nudge == NudgeDirection::NONE);
  }
  // A fresh push from rest nudges as usual.
  for (int ms = 510; ms <= 600; ms += 10) {
    oc::mouse_step(s, input(0.0f, 0.0f, ms));
  }
  oc::mouse_step(s, input(0.9f, 0.0f, 690));
  oc::mouse_step(s, input(0.9f, 0.0f, 700));
  CHECK(s.nudge == NudgeDirection::RIGHT);
}

TEST(control_mouse_re_enabling_mid_window_does_not_click_from_movement_made_while_off) {
  oc::MouseState s = fresh_mouse(); // rest baseline at t=0, 100 ms windows
  // Pushed far while off, entirely inside the first window.
  for (int ms = 10; ms <= 90; ms += 10) {
    oc::mouse_step(s, nudge_off(input(0.9f, 0.0f, ms)));
  }
  // Switched back on at the window boundary with the stick still there and
  // no new gesture: the movement made while off must not become a click.
  for (int ms = 100; ms <= 300; ms += 10) {
    const auto out = oc::mouse_step(s, input(0.9f, 0.0f, ms));
    CHECK(s.nudge == NudgeDirection::NONE);
    CHECK_EQ(out.mouse.buttons, 0);
  }
  // A fresh push from rest still nudges.
  for (int ms = 310; ms <= 450; ms += 10) {
    oc::mouse_step(s, input(0.0f, 0.0f, ms));
  }
  oc::mouse_step(s, input(0.9f, 0.0f, 550));
  oc::mouse_step(s, input(0.9f, 0.0f, 560));
  CHECK(s.nudge == NudgeDirection::RIGHT);
}

TEST(control_mouse_turning_nudge_off_sends_withheld_movement_and_ends_settling) {
  {
    // Off while a gesture is pending: what it withheld goes out at once.
    oc::MouseState s = fresh_mouse();
    auto out = oc::mouse_step(s, input(0.4f, 0.0f, 10));
    CHECK(s.phase == oc::NudgePhase::PENDING);
    CHECK_EQ(out.mouse.dx, 0);
    out = oc::mouse_step(s, nudge_off(input(0.4f, 0.0f, 20)));
    CHECK(s.phase == oc::NudgePhase::IDLE);
    CHECK_EQ(out.mouse.dx, 2 * expected_delta(0.4f));
  }
  {
    // Off while the cursor is kept still after a nudge: it moves again.
    Poller p;
    p.flick_right(0.6f);
    p.hold(0.6f, 0.0f, 30);
    CHECK(p.s.phase == oc::NudgePhase::SETTLING);
    const auto out = oc::mouse_step(p.s, nudge_off(input(0.6f, 0.0f, p.ms + 10)));
    CHECK(p.s.phase == oc::NudgePhase::IDLE);
    CHECK_EQ(out.mouse.dx, expected_delta(0.6f));
  }
}

TEST(control_xac_output_ignores_the_nudge_switch) {
  // XAC mode has no nudge clicks: the same inputs give the same reports.
  FakePorts on_ports;
  FakePorts off_ports;
  oc::XacState on;
  oc::XacState off;
  const float xs[] = {0.0f, 0.9f, 0.9f, -0.9f, 0.0f, 0.3f};
  int ms = 0;
  for (const float x : xs) {
    for (int k = 0; k < 15; ++k, ms += 10) {
      oc::xac_tick(on, input(x, -x, ms), on_ports);
      oc::xac_tick(off, nudge_off(input(x, -x, ms)), off_ports);
    }
  }
  CHECK_EQ(on_ports.xac.size(), off_ports.xac.size());
  for (size_t i = 0; i < on_ports.xac.size(); ++i) {
    CHECK_EQ(on_ports.xac[i].x, off_ports.xac[i].x);
    CHECK_EQ(on_ports.xac[i].y, off_ports.xac[i].y);
  }
  CHECK_EQ(off_ports.xac.back().x, 0.3f);
}

// ---- sensor fault (D21) -----------------------------------------------------

TEST(control_mouse_sensor_fault_sends_neutral_reports_after_three_failed_reads) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.3f, 0.0f, 0), ports);
  CHECK_EQ(ports.mouse.back().dx, expected_delta(0.3f));

  // Two failed reads are a bus glitch: the stale deflection still goes out.
  oc::mouse_tick(s, failed_read(0.3f, 0.0f, 10), ports);
  oc::mouse_tick(s, failed_read(0.3f, 0.0f, 20), ports);
  CHECK_EQ(ports.mouse.back().dx, expected_delta(0.3f));
  CHECK_EQ(ports.count("fault"), 0);

  // The third trips the monitor: neutral from here on, logged once.
  for (int ms = 30; ms <= 500; ms += 10) {
    oc::mouse_tick(s, failed_read(0.3f, 0.0f, ms), ports);
    const auto &r = ports.mouse.back();
    CHECK_EQ(r.buttons, 0);
    CHECK_EQ(r.dx, 0);
    CHECK_EQ(r.dy, 0);
    CHECK_EQ(r.wheel, 0);
  }
  CHECK_EQ(ports.count("fault"), 1);
  CHECK_EQ(ports.count("send_mouse"), 3 + 48);
}

// ---- sensor observed (D22) --------------------------------------------------

TEST(control_mouse_reports_the_sensor_observed_after_ten_good_reads) {
  FakePorts ports;
  oc::MouseState s;
  for (int i = 0; i < 9; i++) {
    oc::mouse_tick(s, input(0.0f, 0.0f, i * 10), ports);
  }
  CHECK_EQ(ports.observed, 0);
  oc::mouse_tick(s, input(0.0f, 0.0f, 90), ports);
  CHECK_EQ(ports.observed, 1);
  // Once per boot, however long it runs.
  for (int i = 10; i < 100; i++) {
    oc::mouse_tick(s, input(0.0f, 0.0f, i * 10), ports);
  }
  CHECK_EQ(ports.observed, 1);
}

TEST(control_xac_reports_the_sensor_observed_after_twenty_good_reads) {
  FakePorts ports;
  oc::XacState s;
  for (int i = 0; i < 19; i++) {
    oc::xac_tick(s, input(0.0f, 0.0f, i * 5), ports);
  }
  CHECK_EQ(ports.observed, 0);
  oc::xac_tick(s, input(0.0f, 0.0f, 95), ports);
  CHECK_EQ(ports.observed, 1);
}

TEST(control_mouse_a_failed_read_restarts_the_observation_count) {
  FakePorts ports;
  oc::MouseState s;
  for (int i = 0; i < 9; i++) {
    oc::mouse_tick(s, input(0.0f, 0.0f, i * 10), ports);
  }
  oc::mouse_tick(s, failed_read(0.0f, 0.0f, 90), ports); // a glitch, not yet a fault
  for (int i = 10; i < 19; i++) {
    oc::mouse_tick(s, input(0.0f, 0.0f, i * 10), ports);
  }
  CHECK_EQ(ports.observed, 0);
  oc::mouse_tick(s, input(0.0f, 0.0f, 190), ports);
  CHECK_EQ(ports.observed, 1);
}

// The startup order the console depends on: a sensor that never answers is
// never reported as observed, so a diagnostics request made before polling
// started and one made while the reads fail both see "not observed" / a fault.
TEST(control_mouse_a_sensor_that_never_answers_is_never_observed) {
  FakePorts ports;
  oc::MouseState s;
  for (int ms = 0; ms <= 2000; ms += 10) {
    oc::mouse_tick(s, failed_read(0.0f, 0.0f, ms), ports);
  }
  CHECK_EQ(ports.count("fault"), 1);
  CHECK_EQ(ports.observed, 0);
}

TEST(control_mouse_observed_follows_a_recovery_from_a_boot_time_fault) {
  FakePorts ports;
  oc::MouseState s;
  for (int ms = 0; ms < 100; ms += 10) {
    oc::mouse_tick(s, failed_read(0.0f, 0.0f, ms), ports);
  }
  CHECK_EQ(ports.count("fault"), 1);
  for (int ms = 100; ms < 300; ms += 10) {
    oc::mouse_tick(s, input(0.0f, 0.0f, ms), ports);
  }
  CHECK_EQ(ports.count("recovered"), 1);
  CHECK_EQ(ports.observed, 1);
}

TEST(control_mouse_sensor_fault_releases_a_held_nudge) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  enter_nudge_tick(s, ports, 0.9f, 0.0f);
  CHECK(s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(ports.mouse.back().buttons, 0x02);

  for (int k = 1; k <= 3; ++k) {
    oc::mouse_tick(s, failed_read(0.9f, 0.0f, 100 + 10 * k), ports);
  }
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(ports.mouse.back().buttons, 0);
}

TEST(control_mouse_nudge_and_drift_are_skipped_while_faulted) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  // The stale sample jumps to a big deflection; with the monitor tripped it
  // must neither start a nudge nor let the drift compensator run (the idle
  // dwell of 2 s would otherwise apply a correction).
  for (int ms = 10; ms <= 3000; ms += 10) {
    oc::mouse_tick(s, failed_read(0.9f, 0.0f, ms, 5.0f, 5.0f), ports);
  }
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(ports.count("apply_drift"), 0);
  CHECK_EQ(ports.count("save"), 0);
  CHECK_EQ(s.common.drift_nudge_count, 0);
  for (const auto &r : ports.mouse) {
    CHECK_EQ(r.buttons, 0);
  }
}

TEST(control_mouse_recovery_resumes_output_without_a_bogus_nudge) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0), ports);
  for (int ms = 10; ms <= 30; ms += 10) {
    oc::mouse_tick(s, failed_read(0.0f, 0.0f, ms), ports);
  }
  CHECK_EQ(ports.count("fault"), 1);

  // The stick is now held deflected. Ten good reads clear the fault; the
  // reports stay neutral until the tenth.
  int ms = 40;
  for (int k = 1; k < 10; ++k, ms += 10) {
    oc::mouse_tick(s, input(0.4f, 0.0f, ms, false, 1.0f + k, 0.0f), ports);
    CHECK_EQ(ports.mouse.back().dx, 0);
  }
  CHECK_EQ(ports.count("recovered"), 0);
  oc::mouse_tick(s, input(0.4f, 0.0f, ms, false, 11.0f, 0.0f), ports);
  CHECK_EQ(ports.count("recovered"), 1);
  CHECK_EQ(ports.mouse.back().dx, expected_delta(0.4f));
}

TEST(control_mouse_recovery_does_not_nudge_from_the_pre_fault_baseline) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0), ports);
  for (int ms = 10; ms <= 30; ms += 10) {
    oc::mouse_tick(s, failed_read(0.0f, 0.0f, ms), ports);
  }
  // Held at 0.9 throughout recovery and after.
  for (int k = 0; k < 10; ++k) {
    oc::mouse_tick(s, input(0.9f, 0.0f, 40 + 10 * k, false, 1.0f + k, 0.0f), ports);
  }
  CHECK_EQ(ports.count("recovered"), 1);
  for (int k = 1; k <= 30; ++k) {
    oc::mouse_tick(s, input(0.9f, 0.0f, 130 + 10 * k, false, 20.0f + k, 0.0f), ports);
    CHECK(s.nudge == NudgeDirection::NONE);
    CHECK_EQ(ports.mouse.back().buttons, 0);
  }
}

TEST(control_xac_sensor_fault_centers_the_gamepad_after_six_failed_reads) {
  FakePorts ports;
  oc::XacState s;
  oc::xac_tick(s, input(0.5f, -0.5f, 0), ports);
  CHECK_NEAR(ports.xac.back().x, 0.5f, 1e-6);

  // The XAC loop ticks at 5 ms, so six failed reads (30 ms) trip it.
  for (int k = 1; k <= 5; ++k) {
    oc::xac_tick(s, failed_read(0.5f, -0.5f, 5 * k), ports);
    CHECK_NEAR(ports.xac.back().x, 0.5f, 1e-6);
  }
  CHECK_EQ(ports.count("fault"), 0);
  for (int k = 6; k <= 400; ++k) {
    oc::xac_tick(s, failed_read(0.5f, -0.5f, 5 * k), ports);
    CHECK_NEAR(ports.xac.back().x, 0.0f, 0.0);
    CHECK_NEAR(ports.xac.back().y, 0.0f, 0.0);
  }
  CHECK_EQ(ports.count("fault"), 1);
}

TEST(control_xac_drift_is_not_applied_while_faulted) {
  FakePorts ports;
  oc::XacState s;
  oc::xac_tick(s, input(0.0f, 0.0f, 0, false, 5.0f, 5.0f), ports);
  for (int ms = 5; ms <= 3000; ms += 5) {
    oc::xac_tick(s, failed_read(0.0f, 0.0f, ms, 5.0f, 5.0f), ports);
  }
  CHECK_EQ(ports.count("apply_drift"), 0);
  CHECK_EQ(s.common.drift_nudge_count, 0);
}

TEST(control_xac_recovery_resumes_normal_output_after_twenty_good_reads) {
  FakePorts ports;
  oc::XacState s;
  oc::xac_tick(s, input(0.0f, 0.0f, 0), ports);
  for (int k = 1; k <= 6; ++k) {
    oc::xac_tick(s, failed_read(0.0f, 0.0f, 5 * k), ports);
  }
  CHECK_EQ(ports.count("fault"), 1);
  for (int k = 1; k < 20; ++k) {
    oc::xac_tick(s, input(0.25f, 0.5f, 30 + 5 * k, false, 1.0f + k, 0.0f), ports);
    CHECK_NEAR(ports.xac.back().x, 0.0f, 0.0);
  }
  CHECK_EQ(ports.count("recovered"), 0);
  oc::xac_tick(s, input(0.25f, 0.5f, 130, false, 30.0f, 0.0f), ports);
  CHECK_EQ(ports.count("recovered"), 1);
  CHECK_NEAR(ports.xac.back().x, 0.25f, 1e-6);
  CHECK_NEAR(ports.xac.back().y, 0.5f, 1e-6);
}

TEST(control_recalibration_still_runs_while_the_sensor_is_faulted) {
  FakePorts ports;
  oc::MouseState s;
  oc::mouse_tick(s, input(0.0f, 0.0f, 0), ports);
  for (int ms = 10; ms <= 40; ms += 10) {
    oc::mouse_tick(s, failed_read(0.0f, 0.0f, ms), ports);
  }
  ports.calls.clear();
  oc::StepInput recal = failed_read(0.0f, 0.0f, 50);
  recal.recalibration_requested = true;
  oc::mouse_tick(s, recal, ports);
  CHECK(ports.calls == RECAL_SEQUENCE_MOUSE);
}

// ---- output hold (D22 rule 1: neutral during a firmware update) --------------

namespace {

oc::StepInput held(oc::StepInput in) {
  in.output_hold = true;
  return in;
}

} // namespace

TEST(control_mouse_output_hold_sends_neutral_and_releases_a_held_nudge) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  enter_nudge_tick(s, ports, 0.9f, 0.0f);
  CHECK(s.nudge == NudgeDirection::RIGHT);
  CHECK_EQ(ports.mouse.back().buttons, 0x02);

  // The very first held tick already reports neutral, and so does every later
  // one, however far the stick is pushed.
  for (int ms = 110; ms <= 200; ms += 10) {
    oc::mouse_tick(s, held(input(0.9f, 0.0f, ms)), ports);
    CHECK(s.nudge == NudgeDirection::NONE);
    CHECK_EQ(ports.mouse.back().buttons, 0);
    CHECK_EQ(ports.mouse.back().dx, 0);
    CHECK_EQ(ports.mouse.back().dy, 0);
    CHECK_EQ(ports.mouse.back().wheel, 0);
  }
  CHECK_EQ(ports.count("run_sweep"), 0);
  CHECK_EQ(ports.count("apply_drift"), 0);
}

TEST(control_mouse_output_hold_pre_empts_a_recalibration_request) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  oc::mouse_tick(s, held(input(0.0f, 0.0f, 10, /*recal=*/true)), ports);
  CHECK_EQ(ports.count("run_sweep"), 0);
  CHECK_EQ(ports.calls.size(), size_t{1});
  CHECK_EQ(ports.mouse.back().buttons, 0);
}

TEST(control_mouse_output_hold_drops_movement_a_pending_gesture_withheld) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  oc::mouse_tick(s, input(0.4f, 0.0f, 10), ports);
  CHECK(s.phase == oc::NudgePhase::PENDING);
  CHECK_EQ(ports.mouse.back().dx, 0);
  oc::mouse_tick(s, held(input(0.4f, 0.0f, 20)), ports);
  CHECK_EQ(ports.mouse.back().dx, 0);
  // Released: the cursor follows the stick, with no burst from before the hold.
  oc::mouse_tick(s, input(0.4f, 0.0f, 30), ports);
  CHECK(s.phase == oc::NudgePhase::IDLE);
  CHECK_EQ(ports.mouse.back().dx, expected_delta(0.4f));
}

TEST(control_mouse_output_hold_release_resumes_without_a_bogus_nudge) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  // The stick is pushed over while held; the first free tick must move the
  // cursor rather than see a jump from the pre-hold reading as a nudge.
  oc::mouse_tick(s, held(input(0.4f, 0.0f, 50)), ports);
  oc::mouse_tick(s, input(0.4f, 0.0f, 60), ports);
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(ports.mouse.back().dx, expected_delta(0.4f));
}

TEST(control_xac_output_hold_centers_the_gamepad_until_released) {
  FakePorts ports;
  oc::XacState s;
  oc::xac_tick(s, input(0.7f, -0.5f, 0), ports);
  CHECK_EQ(ports.xac.back().x, 0.7f);

  oc::xac_tick(s, held(input(0.7f, -0.5f, 5)), ports);
  CHECK_EQ(ports.xac.back().x, 0.0f);
  CHECK_EQ(ports.xac.back().y, 0.0f);
  oc::xac_tick(s, held(input(0.7f, -0.5f, 10, /*recal=*/true)), ports);
  CHECK_EQ(ports.xac.back().x, 0.0f);
  CHECK_EQ(ports.count("run_sweep"), 0);

  oc::xac_tick(s, input(0.7f, -0.5f, 15), ports);
  CHECK_EQ(ports.xac.back().x, 0.7f);
  CHECK_EQ(ports.xac.back().y, -0.5f);
}

// ---- needs_calibration (D26) ------------------------------------------------

namespace {

oc::StepInput uncalibrated(oc::StepInput in) {
  in.needs_calibration = true;
  return in;
}

} // namespace

TEST(control_holds_output_covers_updates_and_a_missing_calibration) {
  oc::StepInput in = input(0.0f, 0.0f, 0);
  CHECK(!oc::holds_output(in));
  CHECK(oc::holds_output(held(in)));
  CHECK(oc::holds_output(uncalibrated(in)));
  // A recalibration ends a needs-calibration hold but waits out an update.
  CHECK(!oc::holds_output(uncalibrated(input(0.0f, 0.0f, 0, /*recal=*/true))));
  CHECK(oc::holds_output(held(input(0.0f, 0.0f, 0, /*recal=*/true))));
}

TEST(control_mouse_needs_calibration_sends_neutral_however_far_the_stick_is) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  // Noise or a push: with no usable calibration nothing reaches the host, not
  // a movement, a nudge click, or a drift correction. (The raw reading moves
  // too, so self-calibration does not find a center meanwhile.)
  for (int ms = 10; ms <= 3000; ms += 10) {
    const float x = (ms / 10) % 2 ? 0.9f : -0.9f;
    oc::mouse_tick(s, uncalibrated(input(x, 0.3f, ms, false, 5.0f * x, 1.0f)), ports);
    CHECK_EQ(ports.mouse.back().buttons, 0);
    CHECK_EQ(ports.mouse.back().dx, 0);
    CHECK_EQ(ports.mouse.back().dy, 0);
    CHECK_EQ(ports.mouse.back().wheel, 0);
  }
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(ports.count("run_sweep"), 0);
  CHECK_EQ(ports.count("apply_drift"), 0);
  CHECK_EQ(ports.count("auto_calibrated"), 0);
  CHECK_EQ(ports.count("save"), 0);
}

TEST(control_mouse_needs_calibration_keeps_the_sensor_monitor_running) {
  // The update confirm checks read the sensor state, so a board waiting for
  // calibration must still report its sensor as observed and healthy.
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  for (int ms = 10; ms <= 500; ms += 10) {
    oc::mouse_tick(s, uncalibrated(input(0.0f, 0.0f, ms, false, 1.0f + ms * 1e-3f, 2.0f)), ports);
  }
  CHECK_EQ(ports.observed, 1);
  CHECK_EQ(ports.count("fault"), 0);
}

TEST(control_mouse_needs_calibration_lets_a_recalibration_run) {
  FakePorts ports;
  ports.sweep_range.usable_radius = 40.0f;
  oc::MouseState s = fresh_mouse();
  oc::mouse_tick(s, uncalibrated(input(0.0f, 0.0f, 10, /*recal=*/true)), ports);
  CHECK(ports.calls == RECAL_SEQUENCE_MOUSE);
  CHECK_NEAR(s.common.range.usable_radius, 40.0f, 0.0);
}

TEST(control_mouse_resumes_once_the_needs_calibration_flag_clears) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  oc::mouse_tick(s, uncalibrated(input(0.4f, 0.0f, 50)), ports);
  CHECK_EQ(ports.mouse.back().dx, 0);
  // The caller clears the flag after a successful sweep: the next tick moves
  // the cursor, with no nudge from the reading taken during the hold.
  oc::mouse_tick(s, input(0.4f, 0.0f, 60), ports);
  CHECK(s.nudge == NudgeDirection::NONE);
  CHECK_EQ(ports.mouse.back().dx, expected_delta(0.4f));
}

TEST(control_mouse_failed_recalibration_leaves_the_hold_to_the_caller) {
  // A failed (or unusable) sweep changes nothing; the caller keeps
  // needs_calibration set, so the following ticks stay neutral.
  FakePorts ports;
  ports.sweep_ok = false;
  oc::MouseState s = fresh_mouse();
  s.common.range.usable_radius = 0.055f;
  oc::mouse_tick(s, uncalibrated(input(0.0f, 0.0f, 10, /*recal=*/true)), ports);
  CHECK_EQ(ports.count("run_sweep"), 1);
  CHECK_NEAR(s.common.range.usable_radius, 0.055f, 0.0);
  oc::mouse_tick(s, uncalibrated(input(0.9f, 0.0f, 20)), ports);
  CHECK_EQ(ports.mouse.back().dx, 0);
}

TEST(control_xac_needs_calibration_centers_the_gamepad) {
  FakePorts ports;
  oc::XacState s;
  oc::xac_tick(s, uncalibrated(input(0.7f, -0.5f, 0)), ports);
  CHECK_EQ(ports.xac.back().x, 0.0f);
  CHECK_EQ(ports.xac.back().y, 0.0f);
  oc::xac_tick(s, uncalibrated(input(0.7f, -0.5f, 5, /*recal=*/true)), ports);
  CHECK_EQ(ports.count("run_sweep"), 1);
  oc::xac_tick(s, input(0.7f, -0.5f, 10), ports);
  CHECK_EQ(ports.xac.back().x, 0.7f);
}

// ---- self-calibration (D27) -------------------------------------------------

namespace {

// Ticks an uncalibrated mouse state with the raw reading at (raw_x, raw_y) for
// `ticks` polls of 10 ms from `start_ms`. Returns the time after the last.
int hold_uncalibrated(oc::MouseState &s, FakePorts &ports, int start_ms, int ticks, float raw_x,
                      float raw_y) {
  int ms = start_ms;
  for (int i = 0; i < ticks; ++i, ms += 10) {
    oc::mouse_tick(s, uncalibrated(input(0.0f, 0.0f, ms, false, raw_x, raw_y)), ports);
  }
  return ms;
}

// Rests an uncalibrated stick at (raw_x, raw_y) for a window, pushes it 2
// degrees right and lets it go until its center is found. Returns the time
// after the last tick; ports.count("auto_calibrated") tells whether it was.
int find_center_uncalibrated(oc::MouseState &s, FakePorts &ports, int start_ms, float raw_x,
                             float raw_y) {
  const int window = oc::MOUSE_AUTOCAL_CONFIG.center_window;
  const int before = ports.count("auto_calibrated");
  int ms = hold_uncalibrated(s, ports, start_ms, window, raw_x, raw_y);
  ms = hold_uncalibrated(s, ports, ms, window / 4, raw_x + 2.0f, raw_y);
  for (int i = 0; i < window / 2 && ports.count("auto_calibrated") == before; ++i) {
    ms = hold_uncalibrated(s, ports, ms, 1, raw_x, raw_y);
  }
  return ms;
}

// A usable calibration centered on (0, 0) with `reach` degrees on every side,
// self-found (so it learns) unless `self_calibrated` is false, as a console
// sweep's is.
void calibrate_state(oc::CommonState &c, float reach, float noise = 0.1f,
                     bool self_calibrated = true) {
  c.center = {};
  c.center.noise_radius = noise;
  c.range.min_x = -reach;
  c.range.max_x = reach;
  c.range.min_y = -reach;
  c.range.max_y = reach;
  c.range.usable_radius = reach;
  c.range.self_calibrated = self_calibrated;
}

// A save-deferring (pending firmware image) copy of `in`.
oc::StepInput pending(oc::StepInput in) {
  in.defer_saves = true;
  return in;
}

} // namespace

TEST(control_self_calibration_finds_the_center_a_stick_comes_back_to) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  const int window = oc::MOUSE_AUTOCAL_CONFIG.center_window;
  CHECK_EQ(window, 200); // 2 s of 10 ms polls
  // Being still is not enough: a hand could be holding the stick.
  const int ms = hold_uncalibrated(s, ports, 10, window, 3.0f, -2.0f);
  CHECK_EQ(ports.count("auto_calibrated"), 0);
  find_center_uncalibrated(s, ports, ms, 3.0f, -2.0f);
  CHECK_EQ(ports.count("auto_calibrated"), 1);
  CHECK_EQ(ports.count("save"), 0); // not before it is proven
  CHECK(s.common.autocal.dirty());
  CHECK(s.common.range.self_calibrated);
  CHECK_NEAR(s.common.center.effective_center_x(), 3.0f, 1e-5);
  CHECK_NEAR(s.common.center.effective_center_y(), -2.0f, 1e-5);
  const float reach = Cal::AutoCalibrator::Config{}.default_range;
  CHECK_NEAR(s.common.range.max_x, reach, 0.0);
  CHECK_NEAR(s.common.range.min_y, -reach, 0.0);
  CHECK_NEAR(ports.last_range.usable_radius, reach, 0.0);
  // Every report during the search was neutral.
  for (const auto &m : ports.mouse) {
    CHECK_EQ(m.dx, 0);
    CHECK_EQ(m.dy, 0);
  }
}

TEST(control_self_calibration_keeps_the_live_manual_offset) {
  FakePorts ports;
  ports.live_offset_x = 0.5f;
  oc::MouseState s = fresh_mouse();
  find_center_uncalibrated(s, ports, 10, 3.0f, 0.0f);
  CHECK_EQ(ports.count("auto_calibrated"), 1);
  // The rest position becomes the effective center; the trim is kept.
  CHECK_NEAR(s.common.center.manual_offset_x, 0.5f, 0.0);
  CHECK_NEAR(s.common.center.effective_center_x(), 3.0f, 1e-5);
}

TEST(control_self_calibration_waits_while_the_stick_moves) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  // Swinging 4 degrees either way, never still for a whole window.
  for (int ms = 10; ms <= 3000; ms += 10) {
    const float x = (ms / 10) % 2 ? 4.0f : -4.0f;
    oc::mouse_tick(s, uncalibrated(input(0.0f, 0.0f, ms, false, x, 0.0f)), ports);
  }
  CHECK_EQ(ports.count("auto_calibrated"), 0);
}

TEST(control_self_calibration_restarts_after_a_failed_read) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  const int window = oc::MOUSE_AUTOCAL_CONFIG.center_window;
  int ms = hold_uncalibrated(s, ports, 10, window - 1, 1.0f, 1.0f);
  oc::StepInput bad = uncalibrated(failed_read(0.0f, 0.0f, ms, 1.0f, 1.0f));
  oc::mouse_tick(s, bad, ports);
  ms = hold_uncalibrated(s, ports, ms + 10, window - 1, 1.0f, 1.0f);
  ms = hold_uncalibrated(s, ports, ms, window / 4, 3.0f, 1.0f);
  ms = hold_uncalibrated(s, ports, ms, window / 2, 1.0f, 1.0f);
  CHECK_EQ(ports.count("auto_calibrated"), 0); // the window started again
  find_center_uncalibrated(s, ports, ms, 1.0f, 1.0f);
  CHECK_EQ(ports.count("auto_calibrated"), 1);
}

TEST(control_self_calibration_does_not_run_during_a_firmware_update) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  for (int ms = 10; ms <= 2000; ms += 10) {
    oc::mouse_tick(s, held(uncalibrated(input(0.0f, 0.0f, ms, false, 1.0f, 1.0f))), ports);
  }
  CHECK_EQ(ports.count("auto_calibrated"), 0);
}

TEST(control_xac_self_calibration_finds_the_center_too) {
  FakePorts ports;
  oc::XacState s;
  const int window = oc::XAC_AUTOCAL_CONFIG.center_window;
  CHECK_EQ(window, 400); // 2 s of 5 ms polls
  int i = 0;
  const auto hold = [&](int ticks, float raw_x) {
    for (const int end = i + ticks; i < end && ports.count("auto_calibrated") == 0; ++i) {
      oc::xac_tick(s, uncalibrated(input(0.0f, 0.0f, 5 * i, false, raw_x, 2.5f)), ports);
    }
  };
  hold(window, -1.5f);
  hold(window / 4, 0.5f);
  CHECK_EQ(ports.count("auto_calibrated"), 0);
  hold(window / 2, -1.5f);
  CHECK_EQ(ports.count("auto_calibrated"), 1);
  CHECK_NEAR(s.common.center.effective_center_x(), -1.5f, 1e-5);
  CHECK_EQ(ports.xac.back().x, 0.0f);
}

TEST(control_self_calibration_grows_a_side_and_saves_after_rest) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  calibrate_state(s.common, 8.0f);
  // Pushed right to 12 degrees (three polls, so the median filter passes it).
  for (int ms = 10; ms <= 30; ms += 10) {
    oc::mouse_tick(s, input(1.0f, 0.0f, ms, false, 12.0f, 0.0f), ports);
  }
  CHECK(ports.count("apply_drift") >= 1);
  CHECK_NEAR(s.common.range.max_x, 12.0f, 1e-5);
  CHECK_NEAR(s.common.range.min_x, -8.0f, 0.0); // other sides untouched
  CHECK_NEAR(s.common.range.max_y, 8.0f, 0.0);
  CHECK_NEAR(ports.last_range.max_x, 12.0f, 1e-5);
  CHECK_EQ(ports.count("save"), 0); // not while moving

  // Released: saved once after the rest period, not before.
  const auto rest = Cal::AutoCalibrator::Config{}.save_after_rest;
  const int rest_ms = static_cast<int>(rest.count());
  for (int ms = 40; ms < 40 + rest_ms; ms += 10) {
    oc::mouse_tick(s, input(0.0f, 0.0f, ms), ports);
  }
  CHECK_EQ(ports.count("save"), 0);
  for (int ms = 40 + rest_ms; ms <= 1000 + rest_ms; ms += 10) {
    oc::mouse_tick(s, input(0.0f, 0.0f, ms), ports);
  }
  CHECK_EQ(ports.count("save"), 1);
}

TEST(control_self_calibration_shrinks_a_side_the_stick_falls_short_of) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  calibrate_state(s.common, 8.0f);
  int ms = 0;
  // Pushed left to only 5 degrees and back, as often as it takes.
  for (int push = 0; push < oc::MOUSE_AUTOCAL_CONFIG.shrink_after_pushes; ++push) {
    for (int i = 0; i < 3; ++i) {
      oc::mouse_tick(s, input(-0.6f, 0.0f, ms += 10, false, -5.0f, 0.0f), ports);
    }
    for (int i = 0; i < 3; ++i) {
      oc::mouse_tick(s, input(0.0f, 0.0f, ms += 10), ports);
    }
  }
  CHECK_NEAR(s.common.range.min_x, -5.0f, 1e-5);
  CHECK_NEAR(s.common.range.max_x, 8.0f, 0.0);     // other sides untouched
  CHECK_NEAR(ports.last_range.min_x, -5.0f, 1e-5); // the joystick has it
  CHECK(s.common.autocal.dirty());
}

// Let go of the stick and the output stops, even when the center was wrong: a
// hand kept going back to one spot, so that became the center.
TEST(control_a_wrong_self_found_center_is_given_up_once_the_stick_is_let_go) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  int ms = find_center_uncalibrated(s, ports, 10, 2.0f, 0.0f);
  CHECK_EQ(ports.count("auto_calibrated"), 1);
  // Let go, it rests at 0, which reads as a full push to the left.
  const int limit =
      oc::MOUSE_AUTOCAL_CONFIG.doubt_after * oc::MOUSE_AUTOCAL_CONFIG.center_window / 4;
  const auto rest = [](int t) { return (t / 10) % 2 ? 0.01f : -0.01f; };
  for (int i = 0; i < limit; ++i, ms += 10) {
    CHECK_EQ(ports.count("center_doubted"), 0);
    oc::mouse_tick(s, input(-1.0f, 0.0f, ms, false, rest(ms), 0.0f), ports);
  }
  CHECK_EQ(ports.count("center_doubted"), 1);
  CHECK_EQ(ports.count("save"), 0); // so a power cycle clears it as well
  // The adapter set the hold: neutral, and the real center is found next.
  oc::mouse_tick(s, uncalibrated(input(-1.0f, 0.0f, ms, false, 0.0f, 0.0f)), ports);
  CHECK_EQ(ports.mouse.back().dx, 0);
  find_center_uncalibrated(s, ports, ms + 10, 0.0f, 0.0f);
  CHECK_EQ(ports.count("auto_calibrated"), 2);
  CHECK_NEAR(s.common.center.effective_center_x(), 0.0f, 0.02);
}

TEST(control_xac_a_wrong_self_found_center_is_given_up_too) {
  FakePorts ports;
  oc::XacState s;
  calibrate_state(s.common, 1.0f, 0.02f);
  const auto &cfg = oc::XAC_AUTOCAL_CONFIG;
  // A calibration loaded from flash counts as proven, so this takes 15 s.
  for (int i = 0; i < cfg.doubt_proven_after * cfg.center_window / 4; ++i) {
    CHECK_EQ(ports.count("center_doubted"), 0);
    oc::xac_tick(s, input(0.8f, 0.0f, 5 * i, false, 0.8f + ((i % 2) ? 0.01f : -0.01f), 0.0f),
                 ports);
  }
  CHECK_EQ(ports.count("center_doubted"), 1);
}

TEST(control_a_failed_sweep_keeps_what_self_calibration_has_to_save) {
  FakePorts ports;
  ports.sweep_ok = false;
  oc::MouseState s = fresh_mouse();
  calibrate_state(s.common, 8.0f);
  s.common.autocal.mark_dirty();
  oc::mouse_tick(s, input(0.0f, 0.0f, 40, /*recal=*/true), ports);
  CHECK(s.common.autocal.dirty());
}

TEST(control_xac_self_calibration_grows_a_side) {
  FakePorts ports;
  oc::XacState s;
  calibrate_state(s.common, 8.0f);
  for (int ms = 5; ms <= 15; ms += 5) {
    oc::xac_tick(s, input(0.0f, -1.0f, ms, false, 0.0f, -10.0f), ports);
  }
  CHECK_NEAR(s.common.range.min_y, -10.0f, 1e-5);
  CHECK(ports.count("apply_drift") >= 1);
}

TEST(control_a_sweep_resets_self_calibration_learning) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  calibrate_state(s.common, 8.0f);
  for (int ms = 10; ms <= 30; ms += 10) {
    oc::mouse_tick(s, input(1.0f, 0.0f, ms, false, 12.0f, 0.0f), ports);
  }
  CHECK(s.common.autocal.dirty());
  oc::CommonState swept;
  calibrate_state(swept, 8.0f, 0.1f, /*self_calibrated=*/false);
  ports.sweep_center = swept.center;
  ports.sweep_range = swept.range;
  oc::mouse_tick(s, input(0.0f, 0.0f, 40, /*recal=*/true), ports);
  // The sweep's range replaces what was learned, and it saved itself.
  CHECK_NEAR(s.common.range.max_x, 8.0f, 0.0);
  CHECK(!s.common.autocal.dirty());
  // From then on the reach stays as swept: a push past it teaches nothing.
  const int drift_before = ports.count("apply_drift");
  for (int ms = 50; ms <= 70; ms += 10) {
    oc::mouse_tick(s, input(1.0f, 0.0f, ms, false, 12.0f, 0.0f), ports);
  }
  CHECK_NEAR(s.common.range.max_x, 8.0f, 0.0);
  CHECK_EQ(ports.count("apply_drift"), drift_before);
}

TEST(control_a_sweeps_calibration_does_not_learn) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  calibrate_state(s.common, 4.0f, 0.1f, /*self_calibrated=*/false);
  int ms = 0;
  for (int push = 0; push < 4; ++push) {
    for (int i = 0; i < 3; ++i) {
      oc::mouse_tick(s, input(1.0f, 0.0f, ms += 10, false, 6.0f, 0.0f), ports);
    }
    for (int i = 0; i < 3; ++i) {
      oc::mouse_tick(s, input(0.0f, 0.0f, ms += 10), ports);
    }
  }
  CHECK_NEAR(s.common.range.max_x, 4.0f, 0.0);
  CHECK_EQ(ports.count("apply_drift"), 0);
  CHECK(!s.common.autocal.dirty());
}

// Rollback across the calibration schema change: an image pending
// verification must not replace the calibration file, or the image a
// rollback returns to (v0.1.x reads only schema 1) finds a file it refuses
// and holds its output neutral. Self-calibration still ends the hold.
TEST(control_self_calibration_is_not_saved_while_the_image_is_pending) {
  FakePorts ports;
  oc::MouseState s = fresh_mouse();
  const int window = oc::MOUSE_AUTOCAL_CONFIG.center_window;
  int ms = 10;
  const auto search = [&](int ticks, float raw_x) {
    for (int i = 0; i < ticks && ports.count("auto_calibrated") == 0; ++i, ms += 10) {
      oc::mouse_tick(s, pending(uncalibrated(input(0.0f, 0.0f, ms, false, raw_x, 1.0f))), ports);
    }
  };
  search(window, 1.0f);
  search(window / 4, 3.0f);
  search(window / 2, 1.0f);
  CHECK_EQ(ports.count("auto_calibrated"), 1);
  CHECK_EQ(ports.count("save"), 0);
  CHECK(s.common.autocal.dirty()); // kept for later

  // The hold has ended (the adapter cleared it). Pushes grow a side and,
  // each let go for longer than save_after_rest, prove the center: still
  // nothing is saved.
  const int rest_ms = static_cast<int>(oc::MOUSE_AUTOCAL_CONFIG.save_after_rest.count());
  // At rest the reading still wanders by the sensor's noise; a frozen one
  // would trip the stuck-sensor fault and hold the output instead.
  const auto rest = [](int t) { return 1.0f + ((t / 10) % 2 ? 0.01f : -0.01f); };
  for (int push = 0; push < oc::MOUSE_AUTOCAL_CONFIG.proven_after_returns; ++push) {
    for (int i = 0; i < 3; ++i, ms += 10) {
      oc::mouse_tick(s, pending(input(1.0f, 0.0f, ms, false, 6.0f, 1.0f)), ports);
    }
    for (int end = ms + 2 * rest_ms; ms < end; ms += 10) {
      oc::mouse_tick(s, pending(input(0.0f, 0.0f, ms, false, rest(ms), 1.0f)), ports);
    }
  }
  CHECK(s.common.range.max_x > 4.0f);
  CHECK(s.common.autocal.center_proven());
  CHECK_EQ(ports.count("save"), 0);

  // MARK_VALID: saved once the stick has rested, and only once.
  for (int end = ms + 2 * rest_ms; ms < end; ms += 10) {
    oc::mouse_tick(s, input(0.0f, 0.0f, ms, false, rest(ms), 1.0f), ports);
  }
  CHECK_EQ(ports.count("save"), 1);
  CHECK(!s.common.autocal.dirty());
}

TEST(control_xac_self_calibration_is_not_saved_while_the_image_is_pending) {
  FakePorts ports;
  oc::XacState s;
  const int window = oc::XAC_AUTOCAL_CONFIG.center_window;
  for (int i = 0; i < 2 * window && ports.count("auto_calibrated") == 0; ++i) {
    const bool pushed = i >= window && i < window + window / 4;
    oc::xac_tick(s,
                 pending(uncalibrated(input(0.0f, 0.0f, 5 * i, false, pushed ? 2.5f : 0.5f, 0.5f))),
                 ports);
  }
  CHECK_EQ(ports.count("auto_calibrated"), 1);
  CHECK_EQ(ports.count("save"), 0);
  CHECK(s.common.autocal.dirty());
}

TEST(recalibration_gate_refuses_a_second_request_until_the_sweep_finishes) {
  oc::RecalibrationGate gate;
  std::error_code ec;
  CHECK(!gate.take()); // nothing requested yet
  CHECK(gate.request(ec));
  CHECK(!ec);

  // Pending, not yet taken: refused.
  CHECK(!gate.request(ec));
  CHECK(ec == std::errc::device_or_resource_busy);

  // The loop takes it once; the sweep is now running and still busy.
  CHECK(gate.take());
  CHECK(!gate.take());
  ec.clear();
  CHECK(!gate.request(ec));
  CHECK(ec == std::errc::device_or_resource_busy);
  CHECK(!gate.take()); // the refused request did not queue a second sweep

  gate.finish();
  ec.clear();
  CHECK(gate.request(ec));
  CHECK(!ec);
  CHECK(gate.take());
}

TEST(recalibration_gate_accepts_a_finish_only_while_the_range_stage_samples) {
  using Stage = Cal::Stage;
  oc::RecalibrationGate gate;
  std::error_code ec;
  CHECK(!gate.request_finish()); // idle
  CHECK(gate.request(ec));
  CHECK(!gate.request_finish()); // requested, not running yet
  CHECK(gate.take());
  CHECK(!gate.request_finish()); // running, but the window is closed

  // The center stages keep the window closed.
  for (Stage s : {Stage::CENTER_SETTLE, Stage::CENTER_MEASURE, Stage::NOISE_SETTLE,
                  Stage::NOISE_MEASURE, Stage::RANGE_PREPARE}) {
    gate.sweep_stage(s);
    CHECK(!gate.request_finish());
  }
  CHECK(!gate.take_finish());

  gate.sweep_stage(Stage::RANGE_SWEEP);
  CHECK(!gate.take_finish()); // nothing asked yet
  CHECK(gate.request_finish());
  // A later report of the same stage keeps the request (only edges reset it).
  gate.sweep_stage(Stage::RANGE_SWEEP);
  CHECK(gate.take_finish());
  CHECK(!gate.take_finish()); // consumed once

  // Leaving the stage closes the window and drops an unconsumed request.
  CHECK(gate.request_finish());
  gate.sweep_stage(Stage::FINISHING);
  CHECK(!gate.take_finish());
  CHECK(!gate.request_finish());
}

TEST(recalibration_gate_finish_never_leaks_into_the_next_sweep) {
  oc::RecalibrationGate gate;
  std::error_code ec;
  CHECK(gate.request(ec));
  CHECK(gate.take());
  gate.set_finish_window(true);
  CHECK(gate.request_finish());
  gate.finish(); // the sweep ended (say it failed) before polling the request
  CHECK(!gate.take_finish());
  CHECK(!gate.request_finish()); // idle again

  CHECK(gate.request(ec));
  CHECK(gate.take());
  CHECK(!gate.request_finish()); // a new sweep starts with its window closed
  gate.sweep_stage(Cal::Stage::RANGE_SWEEP);
  CHECK(!gate.take_finish());
}
