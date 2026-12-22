#include <vector>

#include "check.hpp"
#include "router_core/report_scheduler.hpp"

using namespace router;

namespace {

KeyboardState kb(uint8_t modifiers, uint8_t key = 0) {
    KeyboardState s;
    s.modifiers = modifiers;
    s.keys[0] = key;
    return s;
}

MouseSample ms(uint8_t buttons, int32_t x = 0, int32_t y = 0) {
    MouseSample m;
    m.buttons = buttons;
    m.x = x;
    m.y = y;
    return m;
}

std::vector<OutgoingReport> drain(ReportScheduler& s, uint32_t now_us) {
    std::vector<OutgoingReport> out;
    OutgoingReport r;
    while (s.pop(now_us, &r)) {
        out.push_back(r);
    }
    return out;
}

}  // namespace

TEST(idle_scheduler_sends_nothing) {
    ReportScheduler s;
    s.reset(0);
    OutgoingReport r;
    CHECK(!s.pop(1000000, &r));
}

TEST(order_is_preserved_across_kinds) {
    ReportScheduler s;
    s.set_reports_per_interval(20);
    s.reset(0);
    s.push_keyboard(kb(0x01), 10);  // ctrl down
    s.push_mouse(ms(0x01), 20);     // click down
    s.push_mouse(ms(0x00), 30);     // click up
    s.push_keyboard(kb(0x00), 40);  // ctrl up
    const auto out = drain(s, 50);
    CHECK_EQ(out.size(), 4u);
    CHECK(out[0].kind == ReportKind::kKeyboard && out[0].keyboard.modifiers == 0x01);
    CHECK(out[1].kind == ReportKind::kMouse && out[1].mouse.buttons == 0x01);
    CHECK(out[2].kind == ReportKind::kMouse && out[2].mouse.buttons == 0x00);
    CHECK(out[3].kind == ReportKind::kKeyboard && out[3].keyboard.modifiers == 0x00);
}

TEST(mouse_motion_accumulates_until_button_change) {
    ReportScheduler s;
    s.set_reports_per_interval(20);
    s.reset(0);
    for (int i = 0; i < 10; ++i) {
        s.push_mouse(ms(0x00, 2, -1), static_cast<uint32_t>(i));
    }
    s.push_mouse(ms(0x01, 1, 0), 20);
    const auto out = drain(s, 25);
    CHECK_EQ(out.size(), 2u);
    CHECK_EQ(out[0].mouse.x, 20);
    CHECK_EQ(out[0].mouse.y, -10);
    CHECK_EQ(out[1].mouse.buttons, 0x01);
    CHECK_EQ(out[1].mouse.x, 1);
}

TEST(token_bucket_limits_burst_and_refills) {
    ReportScheduler s;
    s.set_interval_us(15000);
    s.set_reports_per_interval(3);
    s.reset(0);
    for (int i = 0; i < 20; ++i) {
        s.push_keyboard(kb(0, static_cast<uint8_t>(4 + i)), 0);
    }
    const auto first = drain(s, 0);
    CHECK_EQ(first.size(), static_cast<size_t>(s.reports_per_interval()));
    const auto second = drain(s, 15000);
    CHECK_EQ(second.size(), static_cast<size_t>(s.reports_per_interval()));
}

TEST(keyboard_overflow_keeps_latest_state) {
    ReportScheduler s;
    s.reset(0);
    for (size_t i = 0; i < ReportScheduler::kKeyboardDepth + 5; ++i) {
        s.push_keyboard(kb(0, static_cast<uint8_t>(4 + i)), 0);
    }
    CHECK_EQ(s.stats().keyboard_overwritten, 5u);
    OutgoingReport r;
    uint8_t last = 0;
    uint32_t t = 0;
    while (s.pending()) {
        t += 15000;
        while (s.pop(t, &r)) {
            last = r.keyboard.keys[0];
        }
    }
    CHECK_EQ(last, static_cast<uint8_t>(4 + ReportScheduler::kKeyboardDepth + 4));
}

TEST(waiting_mouse_motion_jumps_keyboard_backlog) {
    ReportScheduler s;
    s.set_interval_us(15000);
    s.set_reports_per_interval(1);
    s.reset(0);
    OutgoingReport r;
    while (s.pop(0, &r)) {
    }
    for (int i = 0; i < 10; ++i) {
        s.push_keyboard(kb(0, static_cast<uint8_t>(4 + i)), 0);
    }
    s.push_mouse(ms(0, 5, 5), 1000);
    // 20 ms later one token is available; motion has waited > 16 ms.
    CHECK(s.pop(21000, &r));
    CHECK(r.kind == ReportKind::kMouse);
    CHECK_EQ(r.mouse.x, 5);
    CHECK_EQ(s.stats().mouse_deadline_sends, 1u);
}

TEST(budget_covers_60hz_mouse_on_slow_intervals) {
    ReportScheduler s;
    s.set_reports_per_interval(1);
    s.set_interval_us(30000);
    // 60 Hz needs 2 mouse frames per 30 ms interval, plus headroom.
    CHECK(s.reports_per_interval() >= 4u);
    s.set_interval_us(7500);
    CHECK(s.reports_per_interval() >= 3u);
}

TEST(large_motion_is_split_without_loss) {
    ReportScheduler s;
    s.set_reports_per_interval(10);
    s.set_mouse_limit(127);
    s.reset(0);
    s.push_mouse(ms(0, 300, -260), 0);
    const auto out = drain(s, 0);
    int32_t x = 0;
    int32_t y = 0;
    for (const auto& r : out) {
        CHECK(r.mouse.x <= 127 && r.mouse.x >= -127);
        x += r.mouse.x;
        y += r.mouse.y;
    }
    CHECK_EQ(x, 300);
    CHECK_EQ(y, -260);
}

TEST(unpop_returns_report_to_front) {
    ReportScheduler s;
    s.set_reports_per_interval(10);
    s.reset(0);
    s.push_keyboard(kb(0, 4), 0);
    s.push_keyboard(kb(0, 5), 0);
    OutgoingReport r;
    CHECK(s.pop(0, &r));
    s.unpop(r);
    CHECK(s.pop(0, &r));
    CHECK_EQ(r.keyboard.keys[0], 4);
}
