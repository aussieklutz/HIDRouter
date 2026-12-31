#include <array>
#include <cstring>
#include <vector>

#include "check.hpp"
#include "router_core/dongle_link.hpp"
#include "router_core/dongle_protocol.hpp"
#include "router_core/rate_control.hpp"
#include "router_core/stall_recorder.hpp"
#include "router_core/link_controller.hpp"
#include "router_core/slot_palette.hpp"

using namespace router;
using namespace router::dongle;

namespace {

KeyboardState keys(uint8_t modifiers, uint8_t k0 = 0, uint8_t k1 = 0) {
    KeyboardState s;
    s.modifiers = modifiers;
    s.keys[0] = k0;
    s.keys[1] = k1;
    return s;
}

MouseSample motion(int32_t x, int32_t y, int32_t wheel = 0) {
    MouseSample m;
    m.x = x;
    m.y = y;
    m.wheel = wheel;
    return m;
}

// Sends and acknowledges whatever is due; returns the frames.
std::vector<StateMessage> pump(DongleSender& s, uint32_t now, bool delivered = true) {
    std::vector<StateMessage> frames;
    StateMessage m;
    while (s.poll(now, &m)) {
        frames.push_back(m);
        s.on_send_result(delivered, now);
        if (!delivered) {
            break;
        }
    }
    return frames;
}

}  // namespace

// ---- framing -------------------------------------------------------------------

TEST(dongle_header_round_trip) {
    Header h{Direction::kToRouter, 0x01020304u, 0xA0B0C0D0u};
    uint8_t frame[kHeaderSize + 1 + kTagSize] = {};
    encode_header(h, frame);
    Header out;
    CHECK(decode_header(frame, sizeof(frame), &out));
    CHECK(out.direction == Direction::kToRouter);
    CHECK_EQ(out.epoch, 0x01020304u);
    CHECK_EQ(out.counter, 0xA0B0C0D0u);
}

TEST(dongle_header_rejects_junk) {
    uint8_t frame[kHeaderSize + 1 + kTagSize] = {};
    encode_header(Header{}, frame);
    Header out;
    CHECK(!decode_header(frame, kHeaderSize + kTagSize, &out));  // no message byte
    frame[2] = kProtocolVersion + 1;
    CHECK(!decode_header(frame, sizeof(frame), &out));
    encode_header(Header{}, frame);
    frame[3] = 0x7F;
    CHECK(!decode_header(frame, sizeof(frame), &out));
}

TEST(dongle_nonce_differs_by_direction_and_counter) {
    uint8_t a[kNonceSize], b[kNonceSize], c[kNonceSize];
    make_nonce(Header{Direction::kToReceiver, 5, 9}, a);
    make_nonce(Header{Direction::kToRouter, 5, 9}, b);
    make_nonce(Header{Direction::kToReceiver, 5, 10}, c);
    CHECK(std::memcmp(a, b, kNonceSize) != 0);
    CHECK(std::memcmp(a, c, kNonceSize) != 0);
}

TEST(dongle_state_round_trip) {
    StateMessage s;
    s.selected = true;
    s.keyboard = keys(0x22, 0x04, 0x05);
    s.buttons = 0x1F;
    s.consumer = 0x00E9;
    s.dx = -1234;
    s.dy = 32767;
    s.wheel = -3;
    s.pan = 2;
    uint8_t buf[kMaxMessage];
    const size_t n = encode_state(s, buf, sizeof(buf));
    CHECK_EQ(n, kStateSize);
    MessageType type;
    CHECK(message_type(buf, n, &type));
    CHECK(type == MessageType::kState);
    StateMessage out;
    CHECK(decode_state(buf, n, &out));
    CHECK(out.selected);
    CHECK(out.keyboard == s.keyboard);
    CHECK_EQ(out.buttons, 0x1F);
    CHECK_EQ(out.consumer, 0x00E9);
    CHECK_EQ(out.dx, -1234);
    CHECK_EQ(out.dy, 32767);
    CHECK_EQ(out.wheel, -3);
    CHECK_EQ(out.pan, 2);
}

TEST(dongle_status_round_trip) {
    StatusMessage s;
    s.leds = 0x03;
    s.usb_mounted = true;
    s.remote_wakeup = true;
    s.hold_releases = 513;
    s.fw_major = 3;
    uint8_t buf[kMaxMessage];
    const size_t n = encode_status(s, buf, sizeof(buf));
    StatusMessage out;
    CHECK(decode_status(buf, n, &out));
    CHECK_EQ(out.leds, 0x03);
    CHECK(out.usb_mounted);
    CHECK(!out.usb_suspended);
    CHECK(out.remote_wakeup);
    CHECK_EQ(out.hold_releases, 513);
    CHECK_EQ(out.fw_major, 3);
    StateMessage not_state;
    CHECK(!decode_state(buf, n, &not_state));
}

TEST(dongle_bind_and_identity_round_trip) {
    BindRequest b;
    for (int i = 0; i < 6; ++i) {
        b.router_mac[i] = static_cast<uint8_t>(0x10 + i);
    }
    for (size_t i = 0; i < kKeySize; ++i) {
        b.key[i] = static_cast<uint8_t>(i * 7);
    }
    b.channel = 6;
    b.slot = 4;
    b.router_epoch = 77;
    uint8_t buf[64];
    CHECK_EQ(encode_bind(b, buf, sizeof(buf)), kBindReportSize);
    BindRequest out;
    CHECK(decode_bind(buf, kBindReportSize, &out));
    CHECK(std::memcmp(out.key, b.key, kKeySize) == 0);
    CHECK(std::memcmp(out.router_mac, b.router_mac, 6) == 0);
    CHECK_EQ(out.channel, 6);
    CHECK_EQ(out.slot, 4);
    CHECK_EQ(out.router_epoch, 77u);

    buf[10] = 14;  // channel out of range
    CHECK(!decode_bind(buf, kBindReportSize, &out));

    Identity id;
    id.mac[5] = 0xAB;
    id.bound = true;
    id.slot = 2;
    id.channel = 1;
    CHECK_EQ(encode_identity(id, buf, sizeof(buf)), kIdentityReportSize);
    Identity id_out;
    CHECK(decode_identity(buf, kIdentityReportSize, &id_out));
    CHECK(id_out.bound);
    CHECK_EQ(id_out.mac[5], 0xAB);
    CHECK_EQ(id_out.slot, 2);
    CHECK(!decode_bind(buf, kIdentityReportSize, &out));  // an identity is not a bind

    CHECK_EQ(encode_unbind_request(buf, sizeof(buf)), kUnbindReportSize);
    CHECK(decode_unbind_request(buf, kUnbindReportSize));
}

TEST(dongle_replay_guard) {
    ReplayGuard g;
    g.reset(5);
    CHECK(!g.would_accept(4, 100));  // older epoch
    CHECK(g.would_accept(5, 1));
    g.commit(5, 1);
    CHECK(!g.would_accept(5, 1));  // duplicate
    CHECK(g.would_accept(5, 3));
    g.commit(5, 3);
    CHECK(!g.would_accept(5, 2));  // reordered/replayed
    CHECK(g.would_accept(6, 1));   // sender rebooted
}

// ---- router side ----------------------------------------------------------------

TEST(sender_unselected_sends_only_released_heartbeats) {
    DongleSender s;
    s.set_keyboard(keys(0, 0x04));  // ignored: not selected
    s.add_motion(motion(10, 0));
    auto frames = pump(s, 0);
    CHECK_EQ(frames.size(), 1u);
    CHECK(!frames[0].selected);
    CHECK(!frames[0].held());
    CHECK(!frames[0].has_motion());
    CHECK(pump(s, 500).empty());
    CHECK_EQ(pump(s, 1000).size(), 1u);
}

TEST(sender_one_frame_in_flight_coalesces) {
    DongleSender s;
    s.set_selected(true);
    StateMessage m;
    CHECK(s.poll(0, &m));
    s.add_motion(motion(3, 4));
    s.add_motion(motion(5, -1));
    s.set_keyboard(keys(0x02, 0x04));
    CHECK(!s.poll(1, &m));  // waiting for the radio
    s.on_send_result(true, 1);
    CHECK(s.poll(1, &m));
    CHECK_EQ(m.dx, 8);
    CHECK_EQ(m.dy, 3);
    CHECK(m.keyboard == keys(0x02, 0x04));
}

TEST(sender_refreshes_held_state_every_20ms_and_idle_every_second) {
    DongleSender s;
    s.set_selected(true);
    pump(s, 0);
    s.set_keyboard(keys(0, 0x04));
    CHECK_EQ(pump(s, 1).size(), 1u);
    CHECK(pump(s, 20).empty());
    CHECK_EQ(pump(s, 21).size(), 1u);
    CHECK_EQ(pump(s, 41).size(), 1u);
    s.set_keyboard(KeyboardState{});
    CHECK_EQ(pump(s, 42).size(), 1u);
    CHECK(pump(s, 100).empty());
    CHECK(pump(s, 1041).empty());
    CHECK_EQ(pump(s, 1042).size(), 1u);
}

TEST(sender_idle_mouse_sends_nothing_extra) {
    DongleSender s;
    s.set_selected(true);
    pump(s, 0);
    s.add_motion(motion(1, 1));
    CHECK_EQ(pump(s, 5).size(), 1u);
    CHECK(pump(s, 6).empty());
    CHECK(pump(s, 500).empty());
}

TEST(sender_lost_frame_motion_is_resent_once) {
    DongleSender s;
    s.set_selected(true);
    pump(s, 0);
    s.add_motion(motion(10, -5));
    StateMessage m;
    CHECK(s.poll(1, &m));
    s.on_send_result(false, 1);
    CHECK(!s.poll(2, &m));  // retry backoff (4 ms)
    s.add_motion(motion(1, 0));
    CHECK(s.poll(5, &m));
    CHECK_EQ(m.dx, 11);
    CHECK_EQ(m.dy, -5);
    s.on_send_result(true, 5);
    CHECK(pump(s, 6).empty());
    CHECK_EQ(s.stats().lost, 1u);
}

TEST(sender_drops_stale_motion_after_repeated_losses) {
    DongleSender s;
    s.set_selected(true);
    pump(s, 0);
    s.add_motion(motion(100, 0));
    uint32_t now = 1;
    for (int i = 0; i < 8; ++i) {
        StateMessage m;
        while (!s.poll(now, &m)) {
            ++now;
        }
        s.on_send_result(false, now);
    }
    StateMessage m;
    while (!s.poll(now, &m)) {
        ++now;
    }
    CHECK(!m.has_motion());
    CHECK_EQ(s.stats().motion_dropped, 1u);
}

TEST(sender_missing_callback_times_out) {
    DongleSender s;
    s.set_selected(true);
    StateMessage m;
    CHECK(s.poll(0, &m));
    CHECK(!s.poll(249, &m));
    CHECK(!s.poll(250, &m));  // written off, then backoff
    CHECK_EQ(s.stats().ack_timeouts, 1u);
    CHECK(s.poll(254, &m));
}

TEST(sender_deselect_releases_everything) {
    DongleSender s;
    s.set_selected(true);
    pump(s, 0);
    s.set_keyboard(keys(0x01, 0x04));
    s.set_buttons(1);
    s.add_motion(motion(50, 50));
    s.set_selected(false);
    auto frames = pump(s, 1);
    CHECK_EQ(frames.size(), 1u);
    CHECK(!frames[0].selected);
    CHECK(!frames[0].held());
    CHECK(!frames[0].has_motion());
}

TEST(sender_large_motion_is_split_not_truncated) {
    DongleSender s;
    s.set_selected(true);
    pump(s, 0);
    s.add_motion(motion(40000, 0, 200));
    auto frames = pump(s, 1);
    CHECK_EQ(frames.size(), 2u);
    CHECK_EQ(frames[0].dx, 32767);
    CHECK_EQ(frames[1].dx, 40000 - 32767);
    CHECK_EQ(frames[0].wheel, 127);
    CHECK_EQ(frames[1].wheel, 73);
}

TEST(sender_online_tracks_status) {
    DongleSender s;
    CHECK(!s.online(0));
    s.on_status(StatusMessage{}, 100);
    CHECK(s.online(3099));
    CHECK(!s.online(3100));
}

// ---- receiver side ----------------------------------------------------------------

TEST(receiver_applies_state_and_splits_motion) {
    ReceiverCore r;
    StateMessage m;
    m.selected = true;
    m.keyboard = keys(0x02, 0x04);
    m.dx = 300;
    m.buttons = 1;
    r.on_state(m, 0);
    KeyboardState kb;
    CHECK(r.pending_keyboard(&kb));
    CHECK(kb == keys(0x02, 0x04));
    r.keyboard_sent(kb);
    CHECK(!r.pending_keyboard(&kb));

    MouseOut out;
    CHECK(r.pending_mouse(127, &out));  // boot protocol limit
    CHECK_EQ(out.x, 127);
    CHECK_EQ(out.buttons, 1);
    r.mouse_sent(out);
    CHECK(r.pending_mouse(127, &out));
    CHECK_EQ(out.x, 127);
    r.mouse_sent(out);
    CHECK(r.pending_mouse(127, &out));
    CHECK_EQ(out.x, 46);
    r.mouse_sent(out);
    CHECK(!r.pending_mouse(127, &out));
}

TEST(receiver_releases_when_refreshes_stop) {
    ReceiverCore r;
    StateMessage m;
    m.selected = true;
    m.keyboard = keys(0, 0x04);
    r.on_state(m, 0);
    KeyboardState kb;
    r.pending_keyboard(&kb);
    r.keyboard_sent(kb);
    r.tick(149);
    CHECK(!r.pending_keyboard(&kb));
    r.tick(150);
    CHECK(r.pending_keyboard(&kb));
    CHECK(kb.empty());
    CHECK_EQ(r.hold_releases(), 1);
    r.tick(400);  // nothing held any more: counted once
    CHECK_EQ(r.hold_releases(), 1);
}

TEST(receiver_refresh_keeps_key_held) {
    ReceiverCore r;
    StateMessage m;
    m.selected = true;
    m.keyboard = keys(0, 0x04);
    for (uint32_t t = 0; t <= 1000; t += 20) {
        r.on_state(m, t);
        r.tick(t + 19);
    }
    CHECK_EQ(r.hold_releases(), 0);
}

TEST(receiver_unselected_frame_releases) {
    ReceiverCore r;
    StateMessage m;
    m.selected = true;
    m.keyboard = keys(0, 0x04);
    r.on_state(m, 0);
    KeyboardState kb;
    r.pending_keyboard(&kb);
    r.keyboard_sent(kb);
    StateMessage off = m;  // a stale "selected = false" frame still carrying keys
    off.selected = false;
    r.on_state(off, 5);
    CHECK(r.pending_keyboard(&kb));
    CHECK(kb.empty());
    CHECK(!r.selected());
}

TEST(receiver_wake_only_on_new_press) {
    ReceiverCore r;
    StateMessage m;
    m.selected = true;
    m.dx = 5;
    r.on_state(m, 0);
    CHECK(!r.take_wake_request());  // motion never wakes
    m.dx = 0;
    m.keyboard = keys(0, 0x04);
    r.on_state(m, 1);
    CHECK(r.take_wake_request());
    r.on_state(m, 21);  // refresh of the same key
    CHECK(!r.take_wake_request());
    m.buttons = 2;
    r.on_state(m, 22);
    CHECK(r.take_wake_request());
}

TEST(receiver_status_on_change_and_interval) {
    ReceiverCore r;
    StatusMessage s;
    CHECK(r.poll_status(0, &s));
    CHECK(!r.poll_status(5, &s));
    r.set_usb(0x02, true, false, false);
    CHECK(!r.poll_status(9, &s));
    CHECK(r.poll_status(10, &s));
    CHECK_EQ(s.leds, 0x02);
    CHECK(!r.poll_status(500, &s));
    CHECK(r.poll_status(1010, &s));
}

// ---- link controller with receivers ----------------------------------------------

TEST(link_receiver_slot_never_advertises) {
    LinkController c;
    std::array<bool, kSlotCount> paired = {};
    std::array<bool, kSlotCount> receivers = {};
    receivers[1] = true;
    c.restore(1, paired, receivers);
    c.on_stack_ready(0);
    LinkAction a;
    bool advertised = false;
    while (c.poll_action(&a)) {
        advertised = advertised || a.type == LinkActionType::kStartAdvertising;
    }
    CHECK(!advertised);
    CHECK(c.snapshot(0).active_receiver);
    CHECK(c.slot_occupied(1));
}

TEST(link_pair_on_receiver_slot_unbinds_first) {
    LinkController c;
    std::array<bool, kSlotCount> paired = {};
    std::array<bool, kSlotCount> receivers = {};
    receivers[0] = true;
    c.restore(0, paired, receivers);
    c.on_stack_ready(0);
    LinkAction a;
    while (c.poll_action(&a)) {
    }
    c.request_pair(10);
    int clear_index = -1;
    int adv_index = -1;
    bool adv_pairing = false;
    for (int i = 0; c.poll_action(&a); ++i) {
        if (a.type == LinkActionType::kClearSlot && a.slot == 0) {
            clear_index = i;
        }
        if (a.type == LinkActionType::kStartAdvertising) {
            adv_index = i;
            adv_pairing = a.pairing;
        }
    }
    CHECK(clear_index >= 0);
    CHECK(adv_index > clear_index);
    CHECK(adv_pairing);
    CHECK(!c.slot_receiver(0));
}

TEST(link_switch_from_ble_to_receiver_drops_ble) {
    LinkController c;
    std::array<bool, kSlotCount> paired = {};
    paired[0] = true;
    std::array<bool, kSlotCount> receivers = {};
    receivers[1] = true;
    c.restore(0, paired, receivers);
    c.on_stack_ready(0);
    c.on_connected(3, 0);
    c.on_encryption(3, true, 0);
    LinkAction a;
    while (c.poll_action(&a)) {
    }
    c.request_select(1, false, 100);
    bool released = false;
    while (c.poll_action(&a)) {
        released = released || a.type == LinkActionType::kReleaseInputs;
    }
    CHECK(released);
    c.tick(200);
    bool terminated = false;
    while (c.poll_action(&a)) {
        terminated = terminated || a.type == LinkActionType::kTerminate;
    }
    CHECK(terminated);
    c.on_disconnected(3, 210);
    c.tick(1000);
    bool advertised = false;
    while (c.poll_action(&a)) {
        advertised = advertised || a.type == LinkActionType::kStartAdvertising;
    }
    CHECK(!advertised);
    CHECK(c.snapshot(1000).phase == LinkPhase::kIdle);
}

// ---- freshness ---------------------------------------------------------------------

TEST(receiver_ignores_state_without_its_epoch) {
    ReceiverCore r;
    r.set_epoch(7);
    StateMessage m;
    m.selected = true;
    m.keyboard = keys(0, 0x04);
    m.echo_epoch = 6;  // recorded before the receiver rebooted
    CHECK(!r.on_state(m, 0));
    KeyboardState kb;
    CHECK(!r.pending_keyboard(&kb));
    CHECK(!r.router_online(0));
    m.echo_epoch = 7;
    CHECK(r.on_state(m, 1));
    CHECK(r.pending_keyboard(&kb));
}

TEST(receiver_status_echoes_router_epoch) {
    ReceiverCore r;
    StatusMessage s;
    r.poll_status(0, &s);
    r.note_router_epoch(42);
    CHECK(r.poll_status(10, &s));  // a new router epoch is reported promptly
    CHECK_EQ(s.echo_epoch, 42u);
}

TEST(sender_echoes_receiver_epoch_promptly) {
    DongleSender s;
    s.set_selected(true);
    pump(s, 0);
    s.set_peer_epoch(9);
    auto frames = pump(s, 1);
    CHECK_EQ(frames.size(), 1u);
    CHECK_EQ(frames[0].echo_epoch, 9u);
}

TEST(dongle_echo_survives_encoding) {
    StateMessage m;
    m.echo_epoch = 0xDEADBEEF;
    uint8_t buf[kMaxMessage];
    StateMessage out;
    CHECK(decode_state(buf, encode_state(m, buf, sizeof(buf)), &out));
    CHECK_EQ(out.echo_epoch, 0xDEADBEEFu);
    StatusMessage st;
    st.echo_epoch = 123456;
    StatusMessage st_out;
    CHECK(decode_status(buf, encode_status(st, buf, sizeof(buf)), &st_out));
    CHECK_EQ(st_out.echo_epoch, 123456u);
}

TEST(receiver_reset_releases_what_the_host_holds) {
    ReceiverCore r;
    StateMessage m;
    m.selected = true;
    m.keyboard = keys(0, 0x04);
    m.buttons = 1;
    r.on_state(m, 0);
    KeyboardState kb;
    r.pending_keyboard(&kb);
    r.keyboard_sent(kb);
    MouseOut mouse;
    r.pending_mouse(32767, &mouse);
    r.mouse_sent(mouse);
    r.reset();  // unbind while a key and a button are down
    CHECK(r.pending_keyboard(&kb));
    CHECK(kb.empty());
    CHECK(r.pending_mouse(32767, &mouse));
    CHECK_EQ(mouse.buttons, 0);
}

TEST(sender_tap_during_flight_is_not_lost) {
    DongleSender s;
    s.set_selected(true);
    StateMessage m;
    CHECK(s.poll(0, &m));
    // A whole tap of 'a', then of 'b', while the first frame is outstanding.
    s.set_keyboard(keys(0, 0x04));
    s.set_keyboard(keys(0));
    s.set_keyboard(keys(0, 0x05));
    s.set_keyboard(keys(0));
    s.on_send_result(true, 1);
    const std::vector<StateMessage> frames = pump(s, 1);
    CHECK_EQ(frames.size(), 4u);
    CHECK(frames[0].keyboard == keys(0, 0x04));
    CHECK(frames[1].keyboard.empty());
    CHECK(frames[2].keyboard == keys(0, 0x05));
    CHECK(frames[3].keyboard.empty());
    CHECK_EQ(s.queued(), 0u);
}

TEST(sender_lost_transition_is_resent_before_the_next) {
    DongleSender s;
    s.set_selected(true);
    pump(s, 0);
    s.set_keyboard(keys(0, 0x04));
    s.set_keyboard(keys(0));
    StateMessage m;
    CHECK(s.poll(1, &m));
    CHECK(m.keyboard == keys(0, 0x04));
    s.on_send_result(false, 1);  // the press is lost
    CHECK(!s.poll(2, &m));       // backing off
    CHECK(s.poll(10, &m));
    CHECK(m.keyboard == keys(0, 0x04));  // the press again, not the release
    s.on_send_result(true, 10);
    CHECK(s.poll(10, &m));
    CHECK(m.keyboard.empty());
}

TEST(sender_deselect_discards_queued_transitions) {
    DongleSender s;
    s.set_selected(true);
    pump(s, 0);
    StateMessage m;
    s.set_keyboard(keys(0, 0x04));
    CHECK(s.poll(1, &m));  // in flight
    s.set_keyboard(keys(0));
    s.set_keyboard(keys(0, 0x05));
    s.set_selected(false);
    s.on_send_result(true, 2);
    const std::vector<StateMessage> frames = pump(s, 2);
    CHECK_EQ(frames.size(), 1u);
    CHECK(!frames[0].selected);
    CHECK(frames[0].keyboard.empty());
}

TEST(receiver_delivers_every_transition_in_order) {
    ReceiverCore r;
    StateMessage m;
    m.selected = true;
    // Press and release arrive before USB took either.
    m.keyboard = keys(0, 0x04);
    r.on_state(m, 0);
    m.keyboard = keys(0);
    r.on_state(m, 1);
    KeyboardState kb;
    CHECK(r.pending_keyboard(&kb));
    CHECK(kb == keys(0, 0x04));
    r.keyboard_sent(kb);
    CHECK(r.pending_keyboard(&kb));
    CHECK(kb.empty());
    r.keyboard_sent(kb);
    CHECK(!r.pending_keyboard(&kb));

    // A click: both edges reach the computer.
    m.buttons = 1;
    r.on_state(m, 2);
    m.buttons = 0;
    r.on_state(m, 3);
    MouseOut out;
    CHECK(r.pending_mouse(32767, &out));
    CHECK_EQ(out.buttons, 1);
    r.mouse_sent(out);
    CHECK(r.pending_mouse(32767, &out));
    CHECK_EQ(out.buttons, 0);
    r.mouse_sent(out);
    CHECK(!r.pending_mouse(32767, &out));
}

TEST(held_queue_merges_newest_when_full) {
    HeldQueue<2> q;
    HeldState a, b, c;
    a.buttons = 1;
    b.buttons = 2;
    c.buttons = 3;
    q.push(a);
    q.push(b);
    q.push(c);
    CHECK_EQ(q.size(), 2u);
    CHECK(q.front() == a);
    q.pop();
    CHECK(q.front() == c);
}

TEST(dongle_status_carries_dozing) {
    StatusMessage s;
    s.dozing = true;
    s.usb_mounted = true;
    uint8_t buf[kStatusSize];
    CHECK_EQ(encode_status(s, buf, sizeof(buf)), kStatusSize);
    StatusMessage d;
    CHECK(decode_status(buf, sizeof(buf), &d));
    CHECK(d.dozing);
    CHECK(d.usb_mounted);
}

namespace {
ReceiverCore engaged_receiver(uint32_t now) {
    ReceiverCore r;
    r.set_usb(0, true, false, false);
    StateMessage m;
    m.selected = true;
    r.on_state(m, now);
    r.tick(now);
    return r;
}
}  // namespace

TEST(receiver_stays_awake_while_selected_on_an_awake_computer) {
    ReceiverCore r = engaged_receiver(0);
    StateMessage m;
    m.selected = true;
    for (uint32_t t = 0; t <= 10000; t += 500) {
        r.on_state(m, t);  // heartbeats
        r.tick(t);
        CHECK(!r.wants_doze(t));
    }
}

TEST(receiver_dozes_once_deselected_and_wakes_on_selection) {
    ReceiverCore r = engaged_receiver(0);
    StateMessage m;
    m.selected = false;
    r.on_state(m, 100);
    r.tick(100);
    CHECK(!r.wants_doze(1000));  // grace period
    r.tick(2200);
    CHECK(r.wants_doze(2200));
    m.selected = true;
    r.on_state(m, 2300);
    r.tick(2300);
    CHECK(!r.wants_doze(2300));
}

TEST(receiver_dozes_when_the_computer_sleeps_or_router_goes_quiet) {
    ReceiverCore r = engaged_receiver(0);
    r.set_usb(0, true, true, true);  // computer suspended
    r.tick(500);
    CHECK(r.wants_doze(2100));
    ReceiverCore q = engaged_receiver(0);
    q.tick(1000);
    CHECK(!q.wants_doze(1000));
    // No frames at all: the router is offline after router_lost_ms.
    q.tick(3100);
    CHECK(q.wants_doze(5200));
}

TEST(receiver_does_not_doze_with_input_still_to_deliver) {
    ReceiverCore r = engaged_receiver(0);
    StateMessage m;
    m.selected = true;
    m.keyboard = keys(0, 0x04);
    r.on_state(m, 10);
    KeyboardState kb;
    CHECK(r.pending_keyboard(&kb));
    r.keyboard_sent(kb);  // the computer holds the key
    // The router goes quiet: the hold timeout releases the key, and that
    // release has to reach USB before the radio may sleep.
    r.tick(5000);
    CHECK(r.pending_keyboard(&kb));
    CHECK(kb.empty());
    CHECK(!r.wants_doze(5000));
    r.keyboard_sent(kb);
    r.tick(5100);
    CHECK(!r.wants_doze(5100));  // engaged until just now
    r.tick(7200);
    CHECK(r.wants_doze(7200));
}

TEST(status_reports_dozing_change_promptly) {
    ReceiverCore r = engaged_receiver(0);
    StatusMessage s;
    CHECK(r.poll_status(0, &s));
    CHECK(!r.poll_status(5, &s));
    r.set_dozing(true);
    CHECK(r.poll_status(20, &s));
    CHECK(s.dozing);
}

TEST(sender_retries_fast_and_keeps_motion_while_receiver_dozes) {
    DongleSender s;
    s.set_selected(true);
    pump(s, 0);
    StatusMessage st;
    st.dozing = true;
    s.on_status(st, 0);
    for (int i = 0; i < 20; ++i) {
        s.add_motion(motion(1, 0));
    }
    StateMessage m;
    uint32_t now = 10;
    for (int attempt = 0; attempt < 15; ++attempt) {  // 15 misses, more than drop_motion_after
        CHECK(s.poll(now, &m));
        s.on_send_result(false, now);
        CHECK(!s.poll(now + SenderTiming{}.doze_retry_ms - 1, &m));
        now += SenderTiming{}.doze_retry_ms;
    }
    CHECK(s.poll(now, &m));
    CHECK_EQ(m.dx, 20);  // nothing dropped
    CHECK_EQ(s.stats().motion_dropped, 0u);
}

TEST(dongle_state_carries_slot_and_colour) {
    StateMessage s;
    s.selected = true;
    s.slot = 3;
    s.color = 6;
    uint8_t buf[kStateSize];
    CHECK_EQ(encode_state(s, buf, sizeof(buf)), kStateSize);
    StateMessage d;
    CHECK(decode_state(buf, sizeof(buf), &d));
    CHECK_EQ(d.slot, 3);
    CHECK_EQ(d.color, 6);
}

TEST(receiver_follows_slot_and_colour_from_the_router) {
    DongleSender sender;
    sender.set_selected(true);
    sender.set_identity(2, 2);
    std::vector<StateMessage> frames = pump(sender, 0);
    ReceiverCore r;
    r.on_state(frames.back(), 0);
    CHECK_EQ(r.slot(), 2);
    CHECK_EQ(r.color(), 2);
    sender.set_identity(5, 7);  // swapped to slot 5, colour magenta
    frames = pump(sender, 10);
    CHECK_EQ(frames.size(), 1u);  // goes out at once, not with the next heartbeat
    r.on_state(frames.back(), 10);
    CHECK_EQ(r.slot(), 5);
    CHECK_EQ(r.color(), 7);
}

TEST(palette_names_round_trip_any_case) {
    CHECK_EQ(palette::find("blue"), 2);
    CHECK_EQ(palette::find("MAGENTA"), 7);
    CHECK_EQ(palette::find("Orange"), 5);
    CHECK_EQ(palette::find("yellow"), palette::kNone);
    CHECK_EQ(palette::find(""), palette::kNone);
    for (int slot = 0; slot < kSlotCount; ++slot) {
        CHECK(palette::valid(palette::kDefaults[slot]));
    }
}

namespace {
// The router's heartbeats: selected, nothing new.
void heartbeats(ReceiverCore& r, uint32_t from, uint32_t to) {
    StateMessage m;
    m.selected = true;
    for (uint32_t t = from; t <= to; t += 1000) {
        r.on_state(m, t);
        r.tick(t);
    }
}
}  // namespace

TEST(selected_receiver_dozes_only_after_five_idle_minutes) {
    ReceiverCore r = engaged_receiver(0);
    heartbeats(r, 1000, 299000);
    CHECK(!r.wants_doze(299000));
    heartbeats(r, 300000, 303000);
    CHECK(r.wants_doze(303000));
    // A key press wakes it, and it stays awake while in use.
    StateMessage m;
    m.selected = true;
    m.keyboard = keys(0, 0x04);
    r.on_state(m, 303500);
    r.tick(303500);
    CHECK(!r.wants_doze(303500));
    KeyboardState kb;
    r.pending_keyboard(&kb);
    r.keyboard_sent(kb);
    m.keyboard = keys(0);
    r.on_state(m, 303550);
    r.pending_keyboard(&kb);
    r.keyboard_sent(kb);
    heartbeats(r, 304000, 363000);
    CHECK(!r.wants_doze(363000));
}

TEST(selected_receiver_mouse_motion_counts_as_activity) {
    ReceiverCore r = engaged_receiver(0);
    heartbeats(r, 1000, 299000);
    StateMessage m;
    m.selected = true;
    m.dx = 3;
    r.on_state(m, 299500);  // motion just before the 5 minutes run out
    MouseOut out;
    r.pending_mouse(32767, &out);
    r.mouse_sent(out);
    heartbeats(r, 300000, 310000);
    CHECK(!r.wants_doze(310000));
}

TEST(sender_marks_heartbeats_as_not_urgent) {
    DongleSender s;
    s.set_selected(false);
    CHECK(s.urgent());  // the first frame (and any selection change) matters
    pump(s, 0);
    CHECK(!s.urgent());
    StateMessage m;
    CHECK(s.poll(1000, &m));  // heartbeat
    CHECK(!s.urgent());
    s.on_send_result(false, 1000);  // lost: still only a heartbeat
    CHECK(!s.urgent());
    s.set_selected(true);
    CHECK(s.urgent());
    pump(s, 1010);
    CHECK(!s.urgent());
    s.set_keyboard(keys(0, 0x04));
    CHECK(s.urgent());
    CHECK(s.poll(1020, &m));
    s.on_send_result(false, 1020);  // lost input stays urgent
    CHECK(s.urgent());
}

TEST(dozing_receiver_tolerates_a_quieter_router) {
    ReceiverCore r = engaged_receiver(0);
    r.set_dozing(true);
    CHECK(r.router_online(9000));   // heartbeats may be held back while it dozes
    CHECK(!r.router_online(10500));
    r.set_dozing(false);
    CHECK(!r.router_online(3500));
}

TEST(sender_heartbeats_a_dozing_unselected_receiver_every_4s) {
    DongleSender s;
    s.set_selected(false);
    pump(s, 0);
    StatusMessage st;
    st.dozing = true;
    s.on_status(st, 0);
    StateMessage m;
    CHECK(!s.poll(1500, &m));
    CHECK(!s.poll(3900, &m));
    CHECK(s.poll(4000, &m));
}

TEST(sender_stops_hammering_a_receiver_that_vanished_while_dozing) {
    DongleSender s;
    pump(s, 0);
    StatusMessage st;
    st.dozing = true;
    s.on_status(st, 0);  // then it is unplugged
    StateMessage m;
    int late = 0;
    for (uint32_t t = 1; t < 60000; ++t) {
        if (s.poll(t, &m)) {
            s.on_send_result(false, t);
            late += t >= 30000 ? 1 : 0;
        }
    }
    CHECK(late >= 1 && late <= 7);  // one every 5 s, not one every 9 ms
    CHECK(s.next_deadline_ms(60000) > 0);
    s.note_heard(60000);  // back: its first frame ends the back-off
    CHECK(s.poll(60000, &m));
}

TEST(sender_selecting_an_offline_receiver_tries_at_once) {
    DongleSender s;
    StateMessage m;
    for (uint32_t t = 0; t < 30000; ++t) {
        if (s.poll(t, &m)) {
            s.on_send_result(false, t);
        }
    }
    s.set_selected(true);
    CHECK(s.poll(30000, &m));
    CHECK(m.selected);
    s.on_send_result(false, 30000);
    CHECK(s.poll(30004, &m));
}

TEST(sender_in_background_leaves_a_dozing_receiver_alone) {
    DongleSender s;
    pump(s, 0);
    StatusMessage st;
    st.dozing = true;
    s.set_background(true);
    StateMessage m;
    int tries = 0;
    for (uint32_t t = 1; t < 30000; ++t) {
        if (t % 1000 == 500) {
            s.on_status(st, t);  // it reports every second
        }
        tries += s.poll(t, &m) ? 1 : 0;
        CHECK(s.next_deadline_ms(t) > 0);  // never a busy loop
    }
    CHECK_EQ(tries, 0);
    s.set_identity(3, 3);  // real content does not wait
    CHECK(s.poll(30000, &m));
}

TEST(sender_in_background_leaves_an_offline_receiver_alone) {
    DongleSender s;
    s.set_background(true);
    StateMessage m;
    for (uint32_t t = 0; t < 30000; ++t) {
        CHECK(!s.poll(t, &m));
        CHECK(s.next_deadline_ms(t) > 0);
    }
    s.note_heard(30000);  // plugged in
    CHECK(s.poll(30000, &m));
    s.on_send_result(true, 30000);
    // Gone again; probed once the active slot is quiet.
    CHECK(!s.poll(40000, &m));
    s.set_background(false);
    CHECK(s.poll(40000, &m));
}

TEST(stall_recorder_blames_what_was_going_on) {
    StallRecorder r;
    // 2 ms delivery: not a stall.
    r.on_input(1000, 1100, true);
    r.on_active_sent(1200);
    r.on_active_result(true, 3000, 3050, 3);
    CHECK_EQ(r.count(), 0u);
    CHECK_EQ(r.bucket(0), 1u);
    // Lost once while slot 6 had a frame out; more input arrives meanwhile.
    r.on_other(5, true);
    r.on_input(10000, 10100, true);
    r.on_active_sent(10200);
    r.on_input(12000, 12100, true);
    r.on_active_result(false, 39000, 39100, 39);
    r.on_other(5, false);
    r.on_active_sent(43000);
    r.on_active_result(true, 45000, 48000, 48);
    CHECK_EQ(r.count(), 1u);
    CHECK_EQ(r.at(0).us, 35000u);  // from the first input, not the retry
    CHECK_EQ(r.at(0).lost, 1);
    CHECK_EQ(r.at(0).others, 1 << 5);
    CHECK_EQ(r.at(0).radio_us, 28800u);
    CHECK_EQ(r.at(0).loop_us, 3000u);
    // The next one starts clean.
    r.on_input(60000, 95000, true);
    r.on_active_sent(95000);
    r.on_active_result(true, 96000, 96000, 96);
    CHECK_EQ(r.count(), 2u);
    CHECK_EQ(r.at(1).loop_us, 35000u);
    CHECK_EQ(r.at(1).others, 0);
    CHECK_EQ(r.gap(1), 1u);  // 12 -> 60 ms between mouse reports
}

TEST(stall_recorder_survives_a_result_that_never_comes) {
    StallRecorder r;
    r.on_input(1000, 1000, true);
    r.on_active_sent(1000);
    r.on_input(30000, 30000, true);
    r.on_active_sent(251000);  // written off after 250 ms and sent again
    r.on_active_result(true, 253000, 253000, 253);
    CHECK_EQ(r.count(), 1u);
    CHECK_EQ(r.at(0).us, 252000u);  // still counted from the first input
    CHECK_EQ(r.at(0).lost, 1);
}

TEST(stall_recorder_keeps_the_newest) {
    StallRecorder r;
    for (uint32_t i = 0; i < 30; ++i) {
        r.on_input(i * 100000, i * 100000, false);
        r.on_active_sent(i * 100000);
        r.on_active_result(true, i * 100000 + 40000, i * 100000 + 40000, i);
    }
    CHECK_EQ(r.count(), 30u);
    CHECK_EQ(r.size(), StallRecorder::kDepth);
    CHECK_EQ(r.at(0).at_ms, 6u);
    CHECK_EQ(r.at(r.size() - 1).at_ms, 29u);
}

void frames(RateControl& r, uint32_t count, uint32_t us, uint32_t now = 0) {
    for (uint32_t i = 0; i < count; ++i) {
        r.on_result(true, us, now);
    }
}

TEST(rate_steps_up_while_cool_and_quicker) {
    RateControl r;
    frames(r, 1000, 4000);
    CHECK_EQ(r.mbps(), 1);  // temperature not known yet
    r.on_temperature(74, 0);
    frames(r, RateControl::kWindow, 4000);
    CHECK_EQ(r.mbps(), 6);
    frames(r, RateControl::kWindow, 2500);
    CHECK_EQ(r.mbps(), 12);
    frames(r, RateControl::kWindow, 2000);
    CHECK_EQ(r.mbps(), 24);
    frames(r, 5000, 1900);
    CHECK_EQ(r.mbps(), 24);
}

TEST(rate_step_that_is_no_quicker_is_undone_and_left_alone) {
    RateControl r;
    r.on_temperature(60, 0);
    frames(r, 1000, 4000);  // steps up, gains nothing, steps back
    CHECK_EQ(r.mbps(), 1);
    CHECK_EQ(r.steps_down(), 1u);
    frames(r, 5000, 4000, 59000);
    CHECK_EQ(r.steps_up(), 1u);
    frames(r, 300, 4000, 61000);
    CHECK_EQ(r.mbps(), 6);
    frames(r, 300, 4000, 61000);
    CHECK_EQ(r.mbps(), 1);
    frames(r, 5000, 4000, 170000);  // the second wait is twice as long
    CHECK_EQ(r.steps_up(), 2u);
}

TEST(rate_steps_down_on_losses) {
    RateControl r;
    r.on_temperature(60, 0);
    frames(r, RateControl::kWindow, 4000);
    CHECK_EQ(r.mbps(), 6);
    for (uint32_t i = 0; i <= RateControl::kMostLost; ++i) {
        r.on_result(false, 30000, 0);
    }
    CHECK_EQ(r.mbps(), 1);
    for (int i = 0; i < 100; ++i) {
        r.on_result(false, 30000, 0);  // nothing below the slowest
    }
    CHECK_EQ(r.mbps(), 1);
}

TEST(rate_follows_the_receivers_temperature) {
    RateControl r;
    r.on_temperature(79, 0);
    frames(r, RateControl::kWindow, 4000);
    CHECK_EQ(r.mbps(), 6);
    r.on_temperature(80, 0);  // warm: hold
    frames(r, 1000, 2000);
    CHECK_EQ(r.mbps(), 6);
    r.on_temperature(79, 0);
    frames(r, RateControl::kWindow, 2000);
    CHECK_EQ(r.mbps(), 12);
    r.on_temperature(85, 1000);
    CHECK_EQ(r.mbps(), 6);
    r.on_temperature(85, 2000);  // give it time to cool
    CHECK_EQ(r.mbps(), 6);
    r.on_temperature(86, 11000);
    CHECK_EQ(r.mbps(), 1);
}

TEST(router_sets_receiver_power_and_receiver_reports_it) {
    CHECK_EQ(kStateSize, 25u);
    DongleSender sender;
    sender.set_selected(true);
    sender.set_tx_dbm(kTxLevelDbm[0]);
    std::vector<StateMessage> frames = pump(sender, 0);
    uint8_t buf[kStateSize];
    encode_state(frames.back(), buf, sizeof(buf));
    StateMessage decoded;
    CHECK(decode_state(buf, sizeof(buf), &decoded));
    CHECK_EQ(decoded.tx_dbm, 9);
    ReceiverCore r;
    r.on_state(decoded, 0);
    CHECK_EQ(r.tx_dbm(), 9);
    sender.set_tx_dbm(kTxLevelDbm[2]);
    frames = pump(sender, 10);
    CHECK_EQ(frames.size(), 1u);  // a power change goes out at once
    r.on_state(frames.back(), 10);
    CHECK_EQ(r.tx_dbm(), 15);

    r.set_radio_info(41, 15);
    StatusMessage st;
    CHECK(r.poll_status(20, &st));
    uint8_t sb[kStatusSize];
    CHECK_EQ(encode_status(st, sb, sizeof(sb)), kStatusSize);
    StatusMessage back;
    CHECK(decode_status(sb, sizeof(sb), &back));
    CHECK_EQ(back.temp_c, 41);
    CHECK_EQ(back.tx_dbm, 15);
}

TEST(tx_level_names) {
    uint8_t level = 9;
    CHECK(parse_tx_level("high", &level));
    CHECK_EQ(level, 2);
    CHECK(!parse_tx_level("max", &level));
    CHECK_EQ(std::strcmp(tx_level_name(0), "low"), 0);
}
