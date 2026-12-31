//! Host tests ported from `tests/host/*.cpp`.

use alloc::vec::Vec;

use crate::key_watch::{KeyEvent, KeyWatch};
use crate::ble_report_map as ble;
use crate::dongle::*;
use crate::hid::{page, usage, DecodedInput, KeyboardState, MouseSample};
use crate::hid_descriptor::{HidDescriptor, HidFieldKind, BOOT_KEYBOARD_DESCRIPTOR};
use crate::input_pipeline::*;
use crate::link_controller::*;
use crate::palette;
use crate::report_scheduler::*;

// ---- helpers -----------------------------------------------------------------

fn kstate(modifiers: u8, k0: u8, k1: u8) -> KeyboardState {
    let mut s = KeyboardState::default();
    s.modifiers = modifiers;
    s.keys[0] = k0;
    s.keys[1] = k1;
    s
}

fn motion(x: i32, y: i32, wheel: i32) -> MouseSample {
    MouseSample {
        x,
        y,
        wheel,
        ..Default::default()
    }
}

fn pump(s: &mut DongleSender, now: u32, delivered: bool) -> Vec<StateMessage> {
    let mut frames = Vec::new();
    while let Some(m) = s.poll(now) {
        frames.push(m);
        s.on_send_result(delivered, now);
        if !delivered {
            break;
        }
    }
    frames
}

fn input_keys(modifiers: u8, keys: &[u8]) -> DecodedInput {
    let mut d = DecodedInput::default();
    d.has_keyboard = true;
    d.keyboard.modifiers = modifiers;
    for (i, &k) in keys.iter().enumerate() {
        d.keyboard.keys[i] = k;
    }
    d
}

fn input_mouse(buttons: u8, x: i32, y: i32) -> DecodedInput {
    let mut d = DecodedInput::default();
    d.has_mouse = true;
    d.mouse.buttons = buttons;
    d.mouse.x = x;
    d.mouse.y = y;
    d
}

fn kb_state(modifiers: u8, key: u8) -> KeyboardState {
    let mut s = KeyboardState::default();
    s.modifiers = modifiers;
    s.keys[0] = key;
    s
}

fn mouse_sample(buttons: u8, x: i32, y: i32) -> MouseSample {
    MouseSample {
        buttons,
        x,
        y,
        ..Default::default()
    }
}

// ---- framing -----------------------------------------------------------------

#[test]
fn dongle_header_round_trip() {
    let h = Header::new(Direction::ToRouter, 0x0102_0304, 0xA0B0_C0D0);
    let mut frame = [0u8; HEADER_SIZE + 1 + TAG_SIZE];
    frame[..HEADER_SIZE].copy_from_slice(&encode_header(&h));
    let out = decode_header(&frame).unwrap();
    assert_eq!(out.dir(), Some(Direction::ToRouter));
    assert_eq!(out.epoch, 0x0102_0304);
    assert_eq!(out.counter, 0xA0B0_C0D0);
}

#[test]
fn dongle_header_rejects_junk() {
    let mut frame = [0u8; HEADER_SIZE + 1 + TAG_SIZE];
    frame[..HEADER_SIZE].copy_from_slice(&encode_header(&Header::default()));
    assert!(decode_header(&frame[..HEADER_SIZE + TAG_SIZE]).is_none()); // no message byte
    frame[2] = PROTOCOL_VERSION + 1;
    assert!(decode_header(&frame).is_none());
    frame[..HEADER_SIZE].copy_from_slice(&encode_header(&Header::default()));
    frame[3] = 0x7F;
    assert!(decode_header(&frame).is_none());
}

#[test]
fn dongle_nonce_differs_by_direction_and_counter() {
    let a = make_nonce(&Header::new(Direction::ToReceiver, 5, 9));
    let b = make_nonce(&Header::new(Direction::ToRouter, 5, 9));
    let c = make_nonce(&Header::new(Direction::ToReceiver, 5, 10));
    assert_ne!(a, b);
    assert_ne!(a, c);
}

#[test]
fn dongle_state_round_trip() {
    let s = StateMessage {
        selected: true,
        keyboard: kstate(0x22, 0x04, 0x05),
        buttons: 0x1F,
        consumer: 0x00E9,
        dx: -1234,
        dy: 32767,
        wheel: -3,
        pan: 2,
        ..Default::default()
    };
    let buf = encode_state(&s);
    assert_eq!(buf.len(), STATE_SIZE);
    assert_eq!(message_type(&buf), Some(MessageType::State));
    let out = decode_state(&buf).unwrap();
    assert!(out.selected);
    assert_eq!(out.keyboard, s.keyboard);
    assert_eq!(out.buttons, 0x1F);
    assert_eq!(out.consumer, 0x00E9);
    assert_eq!(out.dx, -1234);
    assert_eq!(out.dy, 32767);
    assert_eq!(out.wheel, -3);
    assert_eq!(out.pan, 2);
}

#[test]
fn dongle_status_round_trip() {
    let s = StatusMessage {
        leds: 0x03,
        usb_mounted: true,
        remote_wakeup: true,
        hold_releases: 513,
        fw_major: 3,
        ..Default::default()
    };
    let buf = encode_status(&s);
    let out = decode_status(&buf).unwrap();
    assert_eq!(out.leds, 0x03);
    assert!(out.usb_mounted);
    assert!(!out.usb_suspended);
    assert!(out.remote_wakeup);
    assert_eq!(out.hold_releases, 513);
    assert_eq!(out.fw_major, 3);
    assert!(decode_state(&buf).is_none());
}

#[test]
fn dongle_bind_and_identity_round_trip() {
    let mut b = BindRequest::default();
    for i in 0..6 {
        b.router_mac[i] = 0x10 + i as u8;
    }
    for i in 0..KEY_SIZE {
        b.key[i] = (i * 7) as u8;
    }
    b.channel = 6;
    b.slot = 4;
    b.router_epoch = 77;
    let mut buf = encode_bind(&b);
    let out = decode_bind(&buf).unwrap();
    assert_eq!(out.key, b.key);
    assert_eq!(out.router_mac, b.router_mac);
    assert_eq!(out.channel, 6);
    assert_eq!(out.slot, 4);
    assert_eq!(out.router_epoch, 77);

    buf[10] = 14; // channel out of range
    assert!(decode_bind(&buf).is_none());

    let mut id = Identity::default();
    id.mac[5] = 0xAB;
    id.bound = true;
    id.slot = 2;
    id.channel = 1;
    let idbuf = encode_identity(&id);
    let id_out = decode_identity(&idbuf).unwrap();
    assert!(id_out.bound);
    assert_eq!(id_out.mac[5], 0xAB);
    assert_eq!(id_out.slot, 2);
    assert!(decode_bind(&idbuf).is_none()); // an identity is not a bind

    let ub = encode_unbind_request();
    assert_eq!(ub.len(), UNBIND_REPORT_SIZE);
    assert!(decode_unbind_request(&ub));
}

#[test]
fn dongle_replay_guard() {
    let mut g = ReplayGuard::default();
    g.reset(5);
    assert!(!g.would_accept(4, 100)); // older epoch
    assert!(g.would_accept(5, 1));
    g.commit(5, 1);
    assert!(!g.would_accept(5, 1)); // duplicate
    assert!(g.would_accept(5, 3));
    g.commit(5, 3);
    assert!(!g.would_accept(5, 2)); // reordered/replayed
    assert!(g.would_accept(6, 1)); // sender rebooted
}

// ---- router side -------------------------------------------------------------

#[test]
fn sender_unselected_sends_only_released_heartbeats() {
    let mut s = DongleSender::default();
    s.set_keyboard(kstate(0, 0x04, 0)); // ignored: not selected
    s.add_motion(&motion(10, 0, 0));
    let frames = pump(&mut s, 0, true);
    assert_eq!(frames.len(), 1);
    assert!(!frames[0].selected);
    assert!(!frames[0].held());
    assert!(!frames[0].has_motion());
    assert!(pump(&mut s, 500, true).is_empty());
    assert_eq!(pump(&mut s, 1000, true).len(), 1);
}

#[test]
fn sender_one_frame_in_flight_coalesces() {
    let mut s = DongleSender::default();
    s.set_selected(true);
    assert!(s.poll(0).is_some());
    s.add_motion(&motion(3, 4, 0));
    s.add_motion(&motion(5, -1, 0));
    s.set_keyboard(kstate(0x02, 0x04, 0));
    assert!(s.poll(1).is_none()); // waiting for the radio
    s.on_send_result(true, 1);
    let m = s.poll(1).unwrap();
    assert_eq!(m.dx, 8);
    assert_eq!(m.dy, 3);
    assert_eq!(m.keyboard, kstate(0x02, 0x04, 0));
}

#[test]
fn sender_refreshes_held_state_every_20ms_and_idle_every_second() {
    let mut s = DongleSender::default();
    s.set_selected(true);
    pump(&mut s, 0, true);
    s.set_keyboard(kstate(0, 0x04, 0));
    assert_eq!(pump(&mut s, 1, true).len(), 1);
    assert!(pump(&mut s, 20, true).is_empty());
    assert_eq!(pump(&mut s, 21, true).len(), 1);
    assert_eq!(pump(&mut s, 41, true).len(), 1);
    s.set_keyboard(KeyboardState::default());
    assert_eq!(pump(&mut s, 42, true).len(), 1);
    assert!(pump(&mut s, 100, true).is_empty());
    assert!(pump(&mut s, 1041, true).is_empty());
    assert_eq!(pump(&mut s, 1042, true).len(), 1);
}

#[test]
fn sender_idle_mouse_sends_nothing_extra() {
    let mut s = DongleSender::default();
    s.set_selected(true);
    pump(&mut s, 0, true);
    s.add_motion(&motion(1, 1, 0));
    assert_eq!(pump(&mut s, 5, true).len(), 1);
    assert!(pump(&mut s, 6, true).is_empty());
    assert!(pump(&mut s, 500, true).is_empty());
}

#[test]
fn sender_lost_frame_motion_is_resent_once() {
    let mut s = DongleSender::default();
    s.set_selected(true);
    pump(&mut s, 0, true);
    s.add_motion(&motion(10, -5, 0));
    assert!(s.poll(1).is_some());
    s.on_send_result(false, 1);
    assert!(s.poll(2).is_none()); // retry backoff (4 ms)
    s.add_motion(&motion(1, 0, 0));
    let m = s.poll(5).unwrap();
    assert_eq!(m.dx, 11);
    assert_eq!(m.dy, -5);
    s.on_send_result(true, 5);
    assert!(pump(&mut s, 6, true).is_empty());
    assert_eq!(s.stats().lost, 1);
}

#[test]
fn sender_drops_stale_motion_after_repeated_losses() {
    let mut s = DongleSender::default();
    s.set_selected(true);
    pump(&mut s, 0, true);
    s.add_motion(&motion(100, 0, 0));
    let mut now = 1u32;
    for _ in 0..8 {
        while s.poll(now).is_none() {
            now += 1;
        }
        s.on_send_result(false, now);
    }
    let m = loop {
        if let Some(msg) = s.poll(now) {
            break msg;
        }
        now += 1;
    };
    assert!(!m.has_motion());
    assert_eq!(s.stats().motion_dropped, 1);
}

#[test]
fn sender_missing_callback_times_out() {
    let mut s = DongleSender::default();
    s.set_selected(true);
    assert!(s.poll(0).is_some());
    assert!(s.poll(249).is_none());
    assert!(s.poll(250).is_none()); // written off, then backoff
    assert_eq!(s.stats().ack_timeouts, 1);
    assert!(s.poll(254).is_some());
}

#[test]
fn sender_deselect_releases_everything() {
    let mut s = DongleSender::default();
    s.set_selected(true);
    pump(&mut s, 0, true);
    s.set_keyboard(kstate(0x01, 0x04, 0));
    s.set_buttons(1);
    s.add_motion(&motion(50, 50, 0));
    s.set_selected(false);
    let frames = pump(&mut s, 1, true);
    assert_eq!(frames.len(), 1);
    assert!(!frames[0].selected);
    assert!(!frames[0].held());
    assert!(!frames[0].has_motion());
}

#[test]
fn sender_large_motion_is_split_not_truncated() {
    let mut s = DongleSender::default();
    s.set_selected(true);
    pump(&mut s, 0, true);
    s.add_motion(&motion(40000, 0, 200));
    let frames = pump(&mut s, 1, true);
    assert_eq!(frames.len(), 2);
    assert_eq!(frames[0].dx, 32767);
    assert_eq!(frames[1].dx, (40000 - 32767) as i16);
    assert_eq!(frames[0].wheel, 127);
    assert_eq!(frames[1].wheel, 73);
}

#[test]
fn sender_online_tracks_status() {
    let mut s = DongleSender::default();
    assert!(!s.online(0));
    s.on_status(StatusMessage::default(), 100);
    assert!(s.online(3099));
    assert!(!s.online(3100));
}

// ---- receiver side -----------------------------------------------------------

#[test]
fn receiver_applies_state_and_splits_motion() {
    let mut r = ReceiverCore::default();
    let mut m = StateMessage::default();
    m.selected = true;
    m.keyboard = kstate(0x02, 0x04, 0);
    m.dx = 300;
    m.buttons = 1;
    assert!(r.on_state(&m, 0));
    let kb = r.pending_keyboard().unwrap();
    assert_eq!(kb, kstate(0x02, 0x04, 0));
    r.keyboard_sent(kb);
    assert!(r.pending_keyboard().is_none());

    let out = r.pending_mouse(127).unwrap(); // boot protocol limit
    assert_eq!(out.x, 127);
    assert_eq!(out.buttons, 1);
    r.mouse_sent(&out);
    let out = r.pending_mouse(127).unwrap();
    assert_eq!(out.x, 127);
    r.mouse_sent(&out);
    let out = r.pending_mouse(127).unwrap();
    assert_eq!(out.x, 46);
    r.mouse_sent(&out);
    assert!(r.pending_mouse(127).is_none());
}

#[test]
fn receiver_releases_when_refreshes_stop() {
    let mut r = ReceiverCore::default();
    let mut m = StateMessage::default();
    m.selected = true;
    m.keyboard = kstate(0, 0x04, 0);
    r.on_state(&m, 0);
    let kb = r.pending_keyboard().unwrap();
    r.keyboard_sent(kb);
    r.tick(149);
    assert!(r.pending_keyboard().is_none());
    r.tick(150);
    let kb = r.pending_keyboard().unwrap();
    assert!(kb.empty());
    assert_eq!(r.hold_releases(), 1);
    r.tick(400); // nothing held any more: counted once
    assert_eq!(r.hold_releases(), 1);
}

#[test]
fn receiver_refresh_keeps_key_held() {
    let mut r = ReceiverCore::default();
    let mut m = StateMessage::default();
    m.selected = true;
    m.keyboard = kstate(0, 0x04, 0);
    let mut t = 0u32;
    while t <= 1000 {
        r.on_state(&m, t);
        r.tick(t + 19);
        t += 20;
    }
    assert_eq!(r.hold_releases(), 0);
}

#[test]
fn receiver_unselected_frame_releases() {
    let mut r = ReceiverCore::default();
    let mut m = StateMessage::default();
    m.selected = true;
    m.keyboard = kstate(0, 0x04, 0);
    r.on_state(&m, 0);
    let kb = r.pending_keyboard().unwrap();
    r.keyboard_sent(kb);
    let mut off = m; // a stale "selected = false" frame still carrying keys
    off.selected = false;
    r.on_state(&off, 5);
    let kb = r.pending_keyboard().unwrap();
    assert!(kb.empty());
    assert!(!r.selected());
}

#[test]
fn receiver_wake_only_on_new_press() {
    let mut r = ReceiverCore::default();
    let mut m = StateMessage::default();
    m.selected = true;
    m.dx = 5;
    r.on_state(&m, 0);
    assert!(!r.take_wake_request()); // motion never wakes
    m.dx = 0;
    m.keyboard = kstate(0, 0x04, 0);
    r.on_state(&m, 1);
    assert!(r.take_wake_request());
    r.on_state(&m, 21); // refresh of the same key
    assert!(!r.take_wake_request());
    m.buttons = 2;
    r.on_state(&m, 22);
    assert!(r.take_wake_request());
}

#[test]
fn receiver_status_on_change_and_interval() {
    let mut r = ReceiverCore::default();
    assert!(r.poll_status(0).is_some());
    assert!(r.poll_status(5).is_none());
    r.set_usb(0x02, true, false, false);
    assert!(r.poll_status(9).is_none());
    let s = r.poll_status(10).unwrap();
    assert_eq!(s.leds, 0x02);
    assert!(r.poll_status(500).is_none());
    assert!(r.poll_status(1010).is_some());
}

// ---- link controller with receivers -----------------------------------------

#[test]
fn link_receiver_slot_never_advertises() {
    let mut c = LinkController::default();
    let paired = [false; 6];
    let mut receivers = [false; 6];
    receivers[1] = true;
    c.restore(1, paired, receivers);
    c.on_stack_ready(0);
    let mut advertised = false;
    while let Some(a) = c.poll_action() {
        advertised = advertised || a.typ == LinkActionType::StartAdvertising;
    }
    assert!(!advertised);
    assert!(c.snapshot(0).active_receiver);
    assert!(c.slot_occupied(1));
}

#[test]
fn link_pair_on_receiver_slot_unbinds_first() {
    let mut c = LinkController::default();
    let paired = [false; 6];
    let mut receivers = [false; 6];
    receivers[0] = true;
    c.restore(0, paired, receivers);
    c.on_stack_ready(0);
    while c.poll_action().is_some() {}
    c.request_pair(10);
    let a = drain_link(&mut c);
    let clear = index_link(&a, LinkActionType::ClearSlot);
    let adv = index_link(&a, LinkActionType::StartAdvertising);
    assert!(clear.is_some());
    assert!(adv.unwrap() > clear.unwrap());
    assert!(a[adv.unwrap()].pairing);
    assert!(!c.slot_receiver(0));
}

#[test]
fn link_switch_from_ble_to_receiver_drops_ble() {
    let mut c = LinkController::default();
    let mut paired = [false; 6];
    paired[0] = true;
    let mut receivers = [false; 6];
    receivers[1] = true;
    c.restore(0, paired, receivers);
    c.on_stack_ready(0);
    c.on_connected(3, 0);
    c.on_encryption(3, true, 0);
    while c.poll_action().is_some() {}
    c.request_select(1, false, 100);
    let mut released = false;
    while let Some(a) = c.poll_action() {
        released = released || a.typ == LinkActionType::ReleaseInputs;
    }
    assert!(released);
    c.tick(200);
    let mut terminated = false;
    while let Some(a) = c.poll_action() {
        terminated = terminated || a.typ == LinkActionType::Terminate;
    }
    assert!(terminated);
    c.on_disconnected(3, 210);
    c.tick(1000);
    let mut advertised = false;
    while let Some(a) = c.poll_action() {
        advertised = advertised || a.typ == LinkActionType::StartAdvertising;
    }
    assert!(!advertised);
    assert_eq!(c.snapshot(1000).phase, LinkPhase::Idle);
}

// ---- freshness ----------------------------------------------------------------

#[test]
fn receiver_ignores_state_without_its_epoch() {
    let mut r = ReceiverCore::default();
    r.set_epoch(7);
    let mut m = StateMessage::default();
    m.selected = true;
    m.keyboard = kstate(0, 0x04, 0);
    m.echo_epoch = 6; // recorded before the receiver rebooted
    assert!(!r.on_state(&m, 0));
    assert!(r.pending_keyboard().is_none());
    assert!(!r.router_online(0));
    m.echo_epoch = 7;
    assert!(r.on_state(&m, 1));
    assert!(r.pending_keyboard().is_some());
}

#[test]
fn receiver_status_echoes_router_epoch() {
    let mut r = ReceiverCore::default();
    assert!(r.poll_status(0).is_some());
    r.note_router_epoch(42);
    let s = r.poll_status(10).unwrap(); // a new router epoch is reported promptly
    assert_eq!(s.echo_epoch, 42);
}

#[test]
fn sender_echoes_receiver_epoch_promptly() {
    let mut s = DongleSender::default();
    s.set_selected(true);
    pump(&mut s, 0, true);
    s.set_peer_epoch(9);
    let frames = pump(&mut s, 1, true);
    assert_eq!(frames.len(), 1);
    assert_eq!(frames[0].echo_epoch, 9);
}

#[test]
fn dongle_echo_survives_encoding() {
    let mut m = StateMessage::default();
    m.echo_epoch = 0xDEAD_BEEF;
    let buf = encode_state(&m);
    let out = decode_state(&buf).unwrap();
    assert_eq!(out.echo_epoch, 0xDEAD_BEEF);
    let st = StatusMessage {
        echo_epoch: 123456,
        ..Default::default()
    };
    let sb = encode_status(&st);
    let st_out = decode_status(&sb).unwrap();
    assert_eq!(st_out.echo_epoch, 123456);
}

#[test]
fn receiver_reset_releases_what_the_host_holds() {
    let mut r = ReceiverCore::default();
    let mut m = StateMessage::default();
    m.selected = true;
    m.keyboard = kstate(0, 0x04, 0);
    m.buttons = 1;
    r.on_state(&m, 0);
    let kb = r.pending_keyboard().unwrap();
    r.keyboard_sent(kb);
    let mouse = r.pending_mouse(32767).unwrap();
    r.mouse_sent(&mouse);
    r.reset(); // unbind while a key and a button are down
    let kb = r.pending_keyboard().unwrap();
    assert!(kb.empty());
    let mouse = r.pending_mouse(32767).unwrap();
    assert_eq!(mouse.buttons, 0);
}

#[test]
fn sender_tap_during_flight_is_not_lost() {
    let mut s = DongleSender::default();
    s.set_selected(true);
    assert!(s.poll(0).is_some());
    // A whole tap of 'a', then of 'b', while the first frame is outstanding.
    s.set_keyboard(kstate(0, 0x04, 0));
    s.set_keyboard(kstate(0, 0, 0));
    s.set_keyboard(kstate(0, 0x05, 0));
    s.set_keyboard(kstate(0, 0, 0));
    s.on_send_result(true, 1);
    let frames = pump(&mut s, 1, true);
    assert_eq!(frames.len(), 4);
    assert_eq!(frames[0].keyboard, kstate(0, 0x04, 0));
    assert!(frames[1].keyboard.empty());
    assert_eq!(frames[2].keyboard, kstate(0, 0x05, 0));
    assert!(frames[3].keyboard.empty());
    assert_eq!(s.queued(), 0);
}

#[test]
fn sender_lost_transition_is_resent_before_the_next() {
    let mut s = DongleSender::default();
    s.set_selected(true);
    pump(&mut s, 0, true);
    s.set_keyboard(kstate(0, 0x04, 0));
    s.set_keyboard(kstate(0, 0, 0));
    let m = s.poll(1).unwrap();
    assert_eq!(m.keyboard, kstate(0, 0x04, 0));
    s.on_send_result(false, 1); // the press is lost
    assert!(s.poll(2).is_none()); // backing off
    let m = s.poll(10).unwrap();
    assert_eq!(m.keyboard, kstate(0, 0x04, 0)); // the press again, not the release
    s.on_send_result(true, 10);
    let m = s.poll(10).unwrap();
    assert!(m.keyboard.empty());
}

#[test]
fn sender_deselect_discards_queued_transitions() {
    let mut s = DongleSender::default();
    s.set_selected(true);
    pump(&mut s, 0, true);
    s.set_keyboard(kstate(0, 0x04, 0));
    assert!(s.poll(1).is_some()); // in flight
    s.set_keyboard(kstate(0, 0, 0));
    s.set_keyboard(kstate(0, 0x05, 0));
    s.set_selected(false);
    s.on_send_result(true, 2);
    let frames = pump(&mut s, 2, true);
    assert_eq!(frames.len(), 1);
    assert!(!frames[0].selected);
    assert!(frames[0].keyboard.empty());
}

#[test]
fn receiver_delivers_every_transition_in_order() {
    let mut r = ReceiverCore::default();
    let mut m = StateMessage::default();
    m.selected = true;
    // Press and release arrive before USB took either.
    m.keyboard = kstate(0, 0x04, 0);
    r.on_state(&m, 0);
    m.keyboard = kstate(0, 0, 0);
    r.on_state(&m, 1);
    let kb = r.pending_keyboard().unwrap();
    assert_eq!(kb, kstate(0, 0x04, 0));
    r.keyboard_sent(kb);
    let kb = r.pending_keyboard().unwrap();
    assert!(kb.empty());
    r.keyboard_sent(kb);
    assert!(r.pending_keyboard().is_none());

    // A click: both edges reach the computer.
    m.buttons = 1;
    r.on_state(&m, 2);
    m.buttons = 0;
    r.on_state(&m, 3);
    let out = r.pending_mouse(32767).unwrap();
    assert_eq!(out.buttons, 1);
    r.mouse_sent(&out);
    let out = r.pending_mouse(32767).unwrap();
    assert_eq!(out.buttons, 0);
    r.mouse_sent(&out);
    assert!(r.pending_mouse(32767).is_none());
}

#[test]
fn held_queue_merges_newest_when_full() {
    let mut q = HeldQueue::<2>::default();
    let mut a = HeldState::default();
    let mut b = HeldState::default();
    let mut c = HeldState::default();
    a.buttons = 1;
    b.buttons = 2;
    c.buttons = 3;
    q.push(a);
    q.push(b);
    q.push(c);
    assert_eq!(q.size(), 2);
    assert_eq!(*q.front(), a);
    q.pop();
    assert_eq!(*q.front(), c);
}

#[test]
fn dongle_status_carries_dozing() {
    let s = StatusMessage {
        dozing: true,
        usb_mounted: true,
        ..Default::default()
    };
    let buf = encode_status(&s);
    let d = decode_status(&buf).unwrap();
    assert!(d.dozing);
    assert!(d.usb_mounted);
}

fn engaged_receiver(now: u32) -> ReceiverCore {
    let mut r = ReceiverCore::default();
    r.set_usb(0, true, false, false);
    let mut m = StateMessage::default();
    m.selected = true;
    r.on_state(&m, now);
    r.tick(now);
    r
}

#[test]
fn receiver_stays_awake_while_selected_on_an_awake_computer() {
    let mut r = engaged_receiver(0);
    let mut m = StateMessage::default();
    m.selected = true;
    let mut t = 0u32;
    while t <= 10000 {
        r.on_state(&m, t); // heartbeats
        r.tick(t);
        assert!(!r.wants_doze(t));
        t += 500;
    }
}

#[test]
fn receiver_dozes_once_deselected_and_wakes_on_selection() {
    let mut r = engaged_receiver(0);
    let mut m = StateMessage::default();
    m.selected = false;
    r.on_state(&m, 100);
    r.tick(100);
    assert!(!r.wants_doze(1000)); // grace period
    r.tick(2200);
    assert!(r.wants_doze(2200));
    m.selected = true;
    r.on_state(&m, 2300);
    r.tick(2300);
    assert!(!r.wants_doze(2300));
}

#[test]
fn receiver_dozes_when_the_computer_sleeps_or_router_goes_quiet() {
    let mut r = engaged_receiver(0);
    r.set_usb(0, true, true, true); // computer suspended
    r.tick(500);
    assert!(r.wants_doze(2100));
    let mut q = engaged_receiver(0);
    q.tick(1000);
    assert!(!q.wants_doze(1000));
    // No frames at all: the router is offline after router_lost_ms.
    q.tick(3100);
    assert!(q.wants_doze(5200));
}

#[test]
fn receiver_does_not_doze_with_input_still_to_deliver() {
    let mut r = engaged_receiver(0);
    let mut m = StateMessage::default();
    m.selected = true;
    m.keyboard = kstate(0, 0x04, 0);
    r.on_state(&m, 10);
    let kb = r.pending_keyboard().unwrap();
    r.keyboard_sent(kb); // the computer holds the key
    // The router goes quiet: the hold timeout releases the key, and that
    // release has to reach USB before the radio may sleep.
    r.tick(5000);
    let kb = r.pending_keyboard().unwrap();
    assert!(kb.empty());
    assert!(!r.wants_doze(5000));
    r.keyboard_sent(kb);
    r.tick(5100);
    assert!(!r.wants_doze(5100)); // engaged until just now
    r.tick(7200);
    assert!(r.wants_doze(7200));
}

#[test]
fn status_reports_dozing_change_promptly() {
    let mut r = engaged_receiver(0);
    assert!(r.poll_status(0).is_some());
    assert!(r.poll_status(5).is_none());
    r.set_dozing(true);
    let s = r.poll_status(20).unwrap();
    assert!(s.dozing);
}

#[test]
fn sender_retries_fast_and_keeps_motion_while_receiver_dozes() {
    let mut s = DongleSender::default();
    s.set_selected(true);
    pump(&mut s, 0, true);
    let mut st = StatusMessage::default();
    st.dozing = true;
    s.on_status(st, 0);
    for _ in 0..20 {
        s.add_motion(&motion(1, 0, 0));
    }
    let mut now = 10u32;
    for _attempt in 0..15 {
        let _ = s.poll(now).unwrap();
        s.on_send_result(false, now);
        assert!(s.poll(now + SenderTiming::default().doze_retry_ms - 1).is_none());
        now += SenderTiming::default().doze_retry_ms;
    }
    let m = s.poll(now).unwrap();
    assert_eq!(m.dx, 20); // nothing dropped
    assert_eq!(s.stats().motion_dropped, 0);
}

#[test]
fn dongle_state_carries_slot_and_colour() {
    let s = StateMessage {
        selected: true,
        slot: 3,
        color: 6,
        ..Default::default()
    };
    let buf = encode_state(&s);
    let d = decode_state(&buf).unwrap();
    assert_eq!(d.slot, 3);
    assert_eq!(d.color, 6);
}

#[test]
fn receiver_follows_slot_and_colour_from_the_router() {
    let mut sender = DongleSender::default();
    sender.set_selected(true);
    sender.set_identity(2, 2);
    let frames = pump(&mut sender, 0, true);
    let mut r = ReceiverCore::default();
    r.on_state(frames.last().unwrap(), 0);
    assert_eq!(r.slot(), 2);
    assert_eq!(r.color(), 2);
    sender.set_identity(5, 7); // swapped to slot 5, colour magenta
    let frames = pump(&mut sender, 10, true);
    assert_eq!(frames.len(), 1); // goes out at once, not with the next heartbeat
    r.on_state(frames.last().unwrap(), 10);
    assert_eq!(r.slot(), 5);
    assert_eq!(r.color(), 7);
}

#[test]
fn palette_names_round_trip_any_case() {
    assert_eq!(palette::find("blue"), 2);
    assert_eq!(palette::find("MAGENTA"), 7);
    assert_eq!(palette::find("Orange"), 5);
    assert_eq!(palette::find("yellow"), palette::NONE);
    assert_eq!(palette::find(""), palette::NONE);
    for slot in 0..6 {
        assert!(palette::valid(palette::DEFAULTS[slot]));
    }
}

fn heartbeats(r: &mut ReceiverCore, from: u32, to: u32) {
    let mut m = StateMessage::default();
    m.selected = true;
    let mut t = from;
    while t <= to {
        r.on_state(&m, t);
        r.tick(t);
        t += 1000;
    }
}

#[test]
fn selected_receiver_dozes_only_after_five_idle_minutes() {
    let mut r = engaged_receiver(0);
    heartbeats(&mut r, 1000, 299000);
    assert!(!r.wants_doze(299000));
    heartbeats(&mut r, 300000, 303000);
    assert!(r.wants_doze(303000));
    // A key press wakes it, and it stays awake while in use.
    let mut m = StateMessage::default();
    m.selected = true;
    m.keyboard = kstate(0, 0x04, 0);
    r.on_state(&m, 303500);
    r.tick(303500);
    assert!(!r.wants_doze(303500));
    let kb = r.pending_keyboard().unwrap();
    r.keyboard_sent(kb);
    m.keyboard = kstate(0, 0, 0);
    r.on_state(&m, 303550);
    let kb = r.pending_keyboard().unwrap();
    r.keyboard_sent(kb);
    heartbeats(&mut r, 304000, 363000);
    assert!(!r.wants_doze(363000));
}

#[test]
fn selected_receiver_mouse_motion_counts_as_activity() {
    let mut r = engaged_receiver(0);
    heartbeats(&mut r, 1000, 299000);
    let mut m = StateMessage::default();
    m.selected = true;
    m.dx = 3;
    r.on_state(&m, 299500); // motion just before the 5 minutes run out
    let out = r.pending_mouse(32767).unwrap();
    r.mouse_sent(&out);
    heartbeats(&mut r, 300000, 310000);
    assert!(!r.wants_doze(310000));
}

#[test]
fn sender_marks_heartbeats_as_not_urgent() {
    let mut s = DongleSender::default();
    s.set_selected(false);
    assert!(s.urgent()); // the first frame (and any selection change) matters
    pump(&mut s, 0, true);
    assert!(!s.urgent());
    assert!(s.poll(1000).is_some()); // heartbeat
    assert!(!s.urgent());
    s.on_send_result(false, 1000); // lost: still only a heartbeat
    assert!(!s.urgent());
    s.set_selected(true);
    assert!(s.urgent());
    pump(&mut s, 1010, true);
    assert!(!s.urgent());
    s.set_keyboard(kstate(0, 0x04, 0));
    assert!(s.urgent());
    assert!(s.poll(1020).is_some());
    s.on_send_result(false, 1020); // lost input stays urgent
    assert!(s.urgent());
}

#[test]
fn dozing_receiver_tolerates_a_quieter_router() {
    let mut r = engaged_receiver(0);
    r.set_dozing(true);
    assert!(r.router_online(9000)); // heartbeats may be held back while it dozes
    assert!(!r.router_online(10500));
    r.set_dozing(false);
    assert!(!r.router_online(3500));
}

#[test]
fn sender_heartbeats_a_dozing_unselected_receiver_every_4s() {
    let mut s = DongleSender::default();
    s.set_selected(false);
    pump(&mut s, 0, true);
    let mut st = StatusMessage::default();
    st.dozing = true;
    s.on_status(st, 0);
    assert!(s.poll(1500).is_none());
    assert!(s.poll(3900).is_none());
    assert!(s.poll(4000).is_some());
}

#[test]
fn sender_stops_hammering_a_receiver_that_vanished_while_dozing() {
    let mut s = DongleSender::default();
    pump(&mut s, 0, true);
    let mut st = StatusMessage::default();
    st.dozing = true;
    s.on_status(st, 0); // then it is unplugged
    let mut late = 0;
    for t in 1..60000 {
        if s.poll(t).is_some() {
            s.on_send_result(false, t);
            if t >= 30000 {
                late += 1;
            }
        }
    }
    assert!((1..=7).contains(&late)); // one every 5 s, not one every 9 ms
    assert!(s.next_deadline_ms(60000) > 0);
    s.note_heard(60000); // back: its first frame ends the back-off
    assert!(s.poll(60000).is_some());
}

#[test]
fn sender_selecting_an_offline_receiver_tries_at_once() {
    let mut s = DongleSender::default();
    for t in 0..30000 {
        if s.poll(t).is_some() {
            s.on_send_result(false, t);
        }
    }
    s.set_selected(true);
    assert!(s.poll(30000).unwrap().selected);
    s.on_send_result(false, 30000);
    assert!(s.poll(30004).is_some());
}

#[test]
fn sender_in_background_leaves_a_dozing_receiver_alone() {
    let mut s = DongleSender::default();
    pump(&mut s, 0, true);
    let mut st = StatusMessage::default();
    st.dozing = true;
    s.set_background(true);
    let mut tries = 0;
    for t in 1..30000 {
        if t % 1000 == 500 {
            s.on_status(st, t); // it reports every second
        }
        if s.poll(t).is_some() {
            tries += 1;
        }
        assert!(s.next_deadline_ms(t) > 0); // never a busy loop
    }
    assert_eq!(tries, 0);
    s.set_identity(3, 3); // real content does not wait
    assert!(s.poll(30000).is_some());
}

#[test]
fn sender_in_background_leaves_an_offline_receiver_alone() {
    let mut s = DongleSender::default();
    s.set_background(true);
    for t in 0..30000 {
        assert!(s.poll(t).is_none());
        assert!(s.next_deadline_ms(t) > 0);
    }
    s.note_heard(30000); // plugged in
    assert!(s.poll(30000).is_some());
    s.on_send_result(true, 30000);
    // Gone again; probed once the active slot is quiet.
    assert!(s.poll(40000).is_none());
    s.set_background(false);
    assert!(s.poll(40000).is_some());
}

#[test]
fn router_sets_receiver_power_and_receiver_reports_it() {
    assert_eq!(STATE_SIZE, 25);
    let mut sender = DongleSender::default();
    sender.set_selected(true);
    sender.set_tx_dbm(TX_LEVEL_DBM[0]);
    let frames = pump(&mut sender, 0, true);
    let buf = encode_state(frames.last().unwrap());
    let decoded = decode_state(&buf).unwrap();
    assert_eq!(decoded.tx_dbm, 9);
    let mut r = ReceiverCore::default();
    r.on_state(&decoded, 0);
    assert_eq!(r.tx_dbm(), 9);
    sender.set_tx_dbm(TX_LEVEL_DBM[2]);
    let frames = pump(&mut sender, 10, true);
    assert_eq!(frames.len(), 1); // a power change goes out at once
    r.on_state(frames.last().unwrap(), 10);
    assert_eq!(r.tx_dbm(), 15);

    r.set_radio_info(41, 15);
    let st = r.poll_status(20).unwrap();
    let sb = encode_status(&st);
    let back = decode_status(&sb).unwrap();
    assert_eq!(back.temp_c, 41);
    assert_eq!(back.tx_dbm, 15);
}

#[test]
fn tx_level_names() {
    assert_eq!(parse_tx_level("high"), Some(2));
    assert_eq!(parse_tx_level("max"), None);
    assert_eq!(tx_level_name(0), "low");
}

// ---- key watch ---------------------------------------------------------------

#[test]
fn key_watch_reports_a_repeat_too_quick_for_a_finger() {
    let mut w = KeyWatch::default();
    let a = kstate(0, 0x04, 0);
    let none = KeyboardState::default();
    assert_eq!(w.on_report(2, &a, 1000), None);
    assert_eq!(w.on_report(2, &none, 1080), None);
    assert_eq!(w.on_report(2, &a, 1098), Some(KeyEvent::Repeat { gap_ms: 18 }));
    assert_eq!(w.on_report(2, &none, 1200), None);
    assert_eq!(w.on_report(2, &a, 1300), None); // a real double tap
    // Another key, or another keyboard, is not a repeat.
    assert_eq!(w.on_report(2, &none, 1400), None);
    assert_eq!(w.on_report(2, &kstate(0, 0x05, 0), 1405), None);
    assert_eq!(w.on_report(3, &a, 1406), None);
}

#[test]
fn key_watch_reports_a_long_hold_once_and_its_end() {
    let mut w = KeyWatch::default();
    w.on_report(1, &kstate(0x02, 0, 0), 0); // a modifier counts too
    assert_eq!(w.tick(29999), None);
    assert_eq!(w.tick(30000), Some((1, KeyEvent::LongHold { ms: 30000 })));
    assert_eq!(w.tick(31000), None);
    let released = w.on_report(1, &KeyboardState::default(), 45000);
    assert_eq!(released, Some(KeyEvent::LongHoldEnd { ms: 45000 }));
}

#[test]
fn key_watch_reports_keys_held_when_the_keyboard_goes() {
    let mut w = KeyWatch::default();
    w.on_report(0, &kstate(0, 0x04, 0), 1000);
    w.on_report(0, &kstate(0, 0x04, 0x05), 2000);
    let gone = w.on_removed(0, 9000);
    assert_eq!(gone, Some(KeyEvent::HeldAtUnplug { keys: 2, ms: 8000, quiet_ms: 7000 }));
    assert_eq!(w.on_removed(0, 9001), None);
    assert_eq!(w.tick(60000), None);
}

// ---- input pipeline ----------------------------------------------------------

#[test]
fn release_report_is_forwarded() {
    let mut p = InputPipeline::new();
    let out = p.on_input(0, &input_keys(0, &[0x04]), 0);
    assert!(out.keyboard_changed);
    assert!(out.keyboard.contains(0x04));
    let out = p.on_input(0, &input_keys(0, &[]), 0);
    assert!(out.keyboard_changed);
    assert!(out.keyboard.empty());
}

#[test]
fn two_keyboards_merge_and_detach_releases() {
    let mut p = InputPipeline::new();
    p.on_input(0, &input_keys(0, &[0x04]), 0);
    let out = p.on_input(1, &input_keys(0x02, &[0x05]), 0);
    assert!(out.keyboard.contains(0x04));
    assert!(out.keyboard.contains(0x05));
    assert_eq!(out.keyboard.modifiers, 0x02);
    let out = p.on_source_removed(1);
    assert!(out.keyboard_changed);
    assert!(out.keyboard.contains(0x04));
    assert!(!out.keyboard.contains(0x05));
    assert_eq!(out.keyboard.modifiers, 0);
}

#[test]
fn rollover_report_holds_previous_state() {
    let mut p = InputPipeline::new();
    p.on_input(0, &input_keys(0, &[0x04]), 0);
    let mut rollover = input_keys(0, &[]);
    rollover.keyboard_rollover = true;
    let out = p.on_input(0, &rollover, 0);
    assert!(!out.keyboard_changed);
    assert!(p.forwarded_keyboard().contains(0x04));
}

#[test]
fn scroll_lock_tap_goes_back_after_the_double_tap_window() {
    let mut p = InputPipeline::new();
    let out = p.on_input(0, &input_keys(0, &[usage::SCROLL_LOCK]), 1000);
    assert!(!out.keyboard_changed);
    assert_eq!(out.control.action, ControlAction::None);
    let out = p.on_input(0, &input_keys(0, &[]), 1080);
    assert!(!out.keyboard_changed);
    assert_eq!(out.control.action, ControlAction::None); // might be a double tap
    assert_eq!(p.next_deadline_ms(1080), InputPipeline::DOUBLE_TAP_MS);
    let out = p.tick(1300);
    assert_eq!(out.control.action, ControlAction::None);
    let out = p.tick(1380);
    assert_eq!(out.control.action, ControlAction::PreviousSlot);
    let out = p.tick(2000);
    assert_eq!(out.control.action, ControlAction::None);
}

#[test]
fn pause_instant_make_break_is_a_tap() {
    let mut p = InputPipeline::new();
    p.on_input(0, &input_keys(0, &[usage::PAUSE]), 0);
    p.on_input(0, &input_keys(0, &[]), 0);
    let out = p.tick(InputPipeline::DOUBLE_TAP_MS);
    assert_eq!(out.control.action, ControlAction::PreviousSlot);
}

#[test]
fn scroll_lock_double_tap_is_next_slot() {
    let mut p = InputPipeline::new();
    p.on_input(0, &input_keys(0, &[usage::SCROLL_LOCK]), 0);
    p.on_input(0, &input_keys(0, &[]), 60);
    let out = p.on_input(0, &input_keys(0, &[usage::SCROLL_LOCK]), 250);
    assert_eq!(out.control.action, ControlAction::None);
    let out = p.on_input(0, &input_keys(0, &[]), 310);
    assert_eq!(out.control.action, ControlAction::NextSlot);
    assert!(!out.keyboard_changed);
    let out = p.tick(1000);
    assert_eq!(out.control.action, ControlAction::None); // the first tap was part of it
}

#[test]
fn scroll_lock_hold_bypasses_hotkeys_for_30s() {
    let mut p = InputPipeline::new();
    p.on_input(0, &input_keys(0, &[usage::SCROLL_LOCK]), 0);
    assert_eq!(p.next_deadline_ms(0), InputPipeline::HOLD_MS);
    let out = p.tick(999);
    assert_eq!(out.control.action, ControlAction::None);
    let out = p.tick(1000);
    assert_eq!(out.control.action, ControlAction::HotkeysOff);
    assert!(p.hotkeys_bypassed());
    let out = p.on_input(0, &input_keys(0, &[]), 1200);
    assert!(!out.keyboard_changed); // the holding press itself never reached the host
    let out = p.tick(1600);
    assert_eq!(out.control.action, ControlAction::None); // and was not a tap

    // Bypassed: Scroll Lock, Pause and Scroll Lock + digit reach the host.
    let out = p.on_input(0, &input_keys(0, &[usage::SCROLL_LOCK]), 5000);
    assert!(out.keyboard.contains(usage::SCROLL_LOCK));
    let out = p.on_input(0, &input_keys(0, &[usage::SCROLL_LOCK, 0x1F]), 5010);
    assert_eq!(out.control.action, ControlAction::None);
    assert!(out.keyboard.contains(0x1F));
    // Held when the bypass ends: the host sees it released.
    let out = p.tick(1000 + InputPipeline::BYPASS_MS);
    assert_eq!(out.control.action, ControlAction::HotkeysOn);
    assert!(out.keyboard_changed);
    assert!(!out.keyboard.contains(usage::SCROLL_LOCK));
    p.on_input(0, &input_keys(0, &[]), 32000);
    let out = p.tick(33000);
    assert_eq!(out.control.action, ControlAction::None);
    assert!(!p.hotkeys_bypassed());
}

#[test]
fn hotkeys_are_configurable() {
    let mut p = InputPipeline::new();
    let mut config = HotkeyConfig::default();
    config.tap = HotkeyAction::NextSlot;
    config.double_tap = HotkeyAction::None;
    config.hold = HotkeyAction::PairOrClear;
    p.set_hotkeys(config);
    // No double tap configured: a tap fires on release, without waiting.
    p.on_input(0, &input_keys(0, &[usage::SCROLL_LOCK]), 0);
    let out = p.on_input(0, &input_keys(0, &[]), 50);
    assert_eq!(out.control.action, ControlAction::NextSlot);
    p.on_input(0, &input_keys(0, &[usage::SCROLL_LOCK]), 1000);
    let out = p.tick(2000);
    assert_eq!(out.control.action, ControlAction::PairOrClear);
    let out = p.on_input(0, &input_keys(0, &[]), 2100);
    assert_eq!(out.control.action, ControlAction::None);

    // Pause no longer a hotkey; chords off: both reach the host.
    config.pause = false;
    config.digit_select = false;
    p.set_hotkeys(config);
    let out = p.on_input(0, &input_keys(0, &[usage::PAUSE]), 3000);
    assert!(out.keyboard.contains(usage::PAUSE));
    let out = p.on_input(0, &input_keys(0, &[]), 3010);
    assert_eq!(out.control.action, ControlAction::None);
    p.on_input(0, &input_keys(0, &[usage::SCROLL_LOCK]), 4000);
    let out = p.on_input(0, &input_keys(0, &[usage::SCROLL_LOCK, 0x1F]), 4010);
    assert_eq!(out.control.action, ControlAction::None);
    assert!(out.keyboard.contains(0x1F));
    let out = p.on_input(0, &input_keys(0, &[]), 4050);
    assert_eq!(out.control.action, ControlAction::None); // a chord, not a tap

    // Hold set to nothing: a long press does nothing at all.
    config.hold = HotkeyAction::None;
    p.set_hotkeys(config);
    p.on_input(0, &input_keys(0, &[usage::SCROLL_LOCK]), 5000);
    let out = p.tick(6500);
    assert_eq!(out.control.action, ControlAction::None);
    let out = p.on_input(0, &input_keys(0, &[]), 6600);
    assert_eq!(out.control.action, ControlAction::None);
}

#[test]
fn hotkey_action_names_round_trip() {
    for action in [
        HotkeyAction::None,
        HotkeyAction::PreviousSlot,
        HotkeyAction::NextSlot,
        HotkeyAction::Bypass,
        HotkeyAction::PairOrClear,
    ] {
        assert_eq!(parse_hotkey_action(hotkey_action_name(action)), Some(action));
    }
    assert_eq!(parse_hotkey_action("explode"), None);
}

#[test]
fn scroll_lock_chord_selects_and_swallows_digit() {
    let mut p = InputPipeline::new();
    p.on_input(0, &input_keys(0, &[usage::SCROLL_LOCK]), 0);
    let out = p.on_input(0, &input_keys(0, &[usage::SCROLL_LOCK, 0x1F]), 0);
    assert_eq!(out.control.action, ControlAction::SelectSlot);
    assert_eq!(out.control.slot, 1);
    assert!(!out.keyboard_changed);
    // Scroll Lock released first, digit still held: no cycle, digit not leaked.
    let out = p.on_input(0, &input_keys(0, &[0x1F]), 0);
    assert_eq!(out.control.action, ControlAction::None);
    assert!(!out.keyboard_changed);
    assert!(p.forwarded_keyboard().empty());
    let out = p.on_input(0, &input_keys(0, &[]), 0);
    assert!(!out.keyboard_changed);
    // A fresh press of the digit is ordinary typing again.
    let out = p.on_input(0, &input_keys(0, &[0x1F]), 0);
    assert!(out.keyboard_changed);
    assert!(out.keyboard.contains(0x1F));
}

#[test]
fn held_keys_are_masked_after_context_switch() {
    let mut p = InputPipeline::new();
    p.on_input(0, &input_keys(0x02, &[0x04]), 0);
    let out = p.mask_held_inputs();
    assert!(out.keyboard_changed);
    assert!(out.keyboard.empty());
    // Still holding both: nothing forwarded.
    p.on_input(0, &input_keys(0x02, &[0x04]), 0);
    assert!(p.forwarded_keyboard().empty());
    // Release 'a' and press it again: 'a' flows, shift is still masked.
    p.on_input(0, &input_keys(0x02, &[]), 0);
    let out = p.on_input(0, &input_keys(0x02, &[0x04]), 0);
    assert!(out.keyboard.contains(0x04));
    assert_eq!(out.keyboard.modifiers, 0);
    p.on_input(0, &input_keys(0, &[0x04]), 0);
    let out = p.on_input(0, &input_keys(0x02, &[0x04]), 0);
    assert_eq!(out.keyboard.modifiers, 0x02);
}

#[test]
fn held_mouse_button_is_masked_after_context_switch() {
    let mut p = InputPipeline::new();
    let out = p.on_input(2, &input_mouse(0x01, 0, 0), 0);
    assert_eq!(out.mouse.buttons, 0x01);
    let out = p.mask_held_inputs();
    assert!(out.mouse_changed);
    assert_eq!(out.mouse.buttons, 0);
    let out = p.on_input(2, &input_mouse(0x01, 5, 0), 0);
    assert_eq!(out.mouse.buttons, 0);
    assert_eq!(out.mouse.x, 5);
    p.on_input(2, &input_mouse(0x00, 0, 0), 0);
    let out = p.on_input(2, &input_mouse(0x01, 0, 0), 0);
    assert_eq!(out.mouse.buttons, 0x01);
}

#[test]
fn passkey_capture_collects_digits_and_submits_on_enter() {
    let mut p = InputPipeline::new();
    p.set_passkey_capture(true);
    let digits = [0x1E, 0x1F, 0x20, 0x59, 0x27, 0x26]; // 1 2 3 kp1 0 9
    for &d in digits.iter() {
        let out = p.on_input(0, &input_keys(0, &[d]), 0);
        assert!(!out.keyboard_changed);
        p.on_input(0, &input_keys(0, &[]), 0);
    }
    assert_eq!(p.passkey_digits(), 6);
    let out = p.on_input(0, &input_keys(0, &[usage::ENTER]), 0);
    assert_eq!(out.passkey.action, PasskeyAction::Submit);
    assert_eq!(out.passkey.value, 123109);
    assert!(!out.keyboard_changed);
    // Capture ends while Enter is still held: it must not reach the host.
    p.set_passkey_capture(false);
    p.on_input(0, &input_keys(0, &[usage::ENTER]), 0);
    assert!(p.forwarded_keyboard().empty());
}

#[test]
fn passkey_partial_code_is_not_submitted_and_backspace_works() {
    let mut p = InputPipeline::new();
    p.set_passkey_capture(true);
    p.on_input(0, &input_keys(0, &[0x1E]), 0);
    p.on_input(0, &input_keys(0, &[]), 0);
    p.on_input(0, &input_keys(0, &[0x1F]), 0);
    p.on_input(0, &input_keys(0, &[]), 0);
    let out = p.on_input(0, &input_keys(0, &[usage::BACKSPACE]), 0);
    assert_eq!(out.passkey.action, PasskeyAction::Edited);
    assert_eq!(out.passkey.digits, 1);
    p.on_input(0, &input_keys(0, &[]), 0);
    let out = p.on_input(0, &input_keys(0, &[usage::ENTER]), 0);
    assert_eq!(out.passkey.action, PasskeyAction::None);
    p.on_input(0, &input_keys(0, &[]), 0);
    let out = p.on_input(0, &input_keys(0, &[usage::ESCAPE]), 0);
    assert_eq!(out.passkey.action, PasskeyAction::Cancel);
}

#[test]
fn extra_mouse_buttons_become_consumer_back_forward() {
    let mut p = InputPipeline::new();
    let out = p.on_input(2, &input_mouse(0x08, 0, 0), 0);
    assert!(out.consumer_changed);
    assert_eq!(out.consumer, usage::AC_BACK);
    assert_eq!(out.mouse.buttons, 0);
    let out = p.on_input(2, &input_mouse(0x00, 0, 0), 0);
    assert!(out.consumer_changed);
    assert_eq!(out.consumer, 0);
    let out = p.on_input(2, &input_mouse(0x10, 0, 0), 0);
    assert_eq!(out.consumer, usage::AC_FORWARD);
    p.on_input(2, &input_mouse(0x00, 0, 0), 0);

    p.set_extra_button_mode(ExtraButtonMode::Mouse);
    let out = p.on_input(2, &input_mouse(0x08, 0, 0), 0);
    assert!(!out.consumer_changed);
    assert_eq!(out.mouse.buttons, 0x08);
}

#[test]
fn keyboard_power_is_blocked() {
    let mut p = InputPipeline::new();
    let out = p.on_input(0, &input_keys(0, &[usage::KEYBOARD_POWER, 0x04]), 0);
    assert!(out.keyboard.contains(0x04));
    assert!(!out.keyboard.contains(usage::KEYBOARD_POWER));
}

#[test]
fn mouse_motion_without_button_change_reports_motion() {
    let mut p = InputPipeline::new();
    let out = p.on_input(2, &input_mouse(0x00, 3, -4), 0);
    assert!(out.mouse_changed);
    assert_eq!(out.mouse.x, 3);
    assert_eq!(out.mouse.y, -4);
    let out = p.on_input(2, &input_mouse(0x00, 0, 0), 0);
    assert!(!out.mouse_changed);
}

// ---- link controller ---------------------------------------------------------

fn drain_link(c: &mut LinkController) -> Vec<LinkAction> {
    let mut out = Vec::new();
    while let Some(a) = c.poll_action() {
        out.push(a);
    }
    out
}

fn count_link(actions: &[LinkAction], typ: LinkActionType) -> usize {
    actions.iter().filter(|a| a.typ == typ).count()
}

fn find_link(actions: &[LinkAction], typ: LinkActionType) -> Option<&LinkAction> {
    actions.iter().find(|a| a.typ == typ)
}

fn index_link(actions: &[LinkAction], typ: LinkActionType) -> Option<usize> {
    actions.iter().position(|a| a.typ == typ)
}

fn paired_slots(slots: &[i32]) -> [bool; 6] {
    let mut p = [false; 6];
    for &s in slots {
        p[s as usize] = true;
    }
    p
}

fn connected_on(slot: i32) -> LinkController {
    let mut c = LinkController::default();
    c.restore(slot, paired_slots(&[0, 1, 2, 3, 4, 5]), [false; 6]);
    c.on_stack_ready(0);
    c.on_connected(7, 0);
    c.on_encryption(7, true, 0);
    drain_link(&mut c);
    c
}

#[test]
fn boot_on_paired_slot_applies_identity_then_advertises_fast() {
    let mut c = LinkController::default();
    c.restore(2, paired_slots(&[2]), [false; 6]);
    c.on_stack_ready(0);
    let a = drain_link(&mut c);
    assert_eq!(a.len(), 2);
    assert_eq!(a[0].typ, LinkActionType::ApplyIdentity);
    assert_eq!(a[0].slot, 2);
    assert_eq!(a[1].typ, LinkActionType::StartAdvertising);
    assert_eq!(a[1].slot, 2);
    assert!(!a[1].pairing);
    assert!(a[1].fast);
    assert_eq!(c.snapshot(0).phase, LinkPhase::Advertising);
}

#[test]
fn unpaired_slot_does_not_advertise() {
    let mut c = LinkController::default();
    c.restore(0, [false; 6], [false; 6]);
    c.on_stack_ready(0);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::StartAdvertising), 0);
    assert_eq!(c.snapshot(0).phase, LinkPhase::Idle);
}

#[test]
fn pairing_flow_keeps_connection_after_bond() {
    let mut c = LinkController::default();
    c.restore(0, [false; 6], [false; 6]);
    c.on_stack_ready(0);
    drain_link(&mut c);
    c.request_pair(10);
    let a = drain_link(&mut c);
    assert_eq!(find_link(&a, LinkActionType::PairingWindow).unwrap().slot, 0);
    let adv = find_link(&a, LinkActionType::StartAdvertising);
    assert!(adv.unwrap().pairing);
    c.on_connected(3, 100);
    c.on_passkey_requested(3, 200);
    let a = drain_link(&mut c);
    assert!(find_link(&a, LinkActionType::PasskeyCapture).unwrap().enabled);
    c.on_encryption(3, true, 5000);
    c.on_bond_stored(0, 5000);
    let a = drain_link(&mut c);
    assert_eq!(find_link(&a, LinkActionType::PairingWindow).unwrap().slot, -1);
    assert_eq!(count_link(&a, LinkActionType::ReleaseInputs), 0);
    assert!(c.slot_paired(0));
    c.tick(200000); // long after the pairing window would have expired
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::Terminate), 0);
    assert_eq!(c.snapshot(200000).phase, LinkPhase::Connected);
}

#[test]
fn bond_stored_before_encryption_event_keeps_the_link() {
    let mut c = LinkController::default();
    c.restore(0, [false; 6], [false; 6]);
    c.on_stack_ready(0);
    drain_link(&mut c);
    c.request_pair(10);
    drain_link(&mut c);
    c.on_connected(3, 100);
    c.on_passkey_requested(3, 200);
    drain_link(&mut c);
    c.on_bond_stored(0, 20000);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::ReleaseInputs), 0);
    assert_eq!(count_link(&a, LinkActionType::Terminate), 0);
    c.on_encryption(3, true, 20001);
    c.tick(20100);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::Terminate), 0);
    assert_eq!(c.snapshot(20100).phase, LinkPhase::Connected);
}

#[test]
fn switch_while_connected_releases_terminates_cools_down_then_switches() {
    let mut c = connected_on(0);
    c.request_select(1, false, 100);
    let a = drain_link(&mut c);
    assert!(index_link(&a, LinkActionType::MaskInputs).is_some());
    assert!(index_link(&a, LinkActionType::PersistActiveSlot).is_some());
    assert!(index_link(&a, LinkActionType::ReleaseInputs).is_some());
    assert_eq!(count_link(&a, LinkActionType::Terminate), 0);
    c.tick(130);
    assert_eq!(count_link(&drain_link(&mut c), LinkActionType::Terminate), 0);
    c.tick(170);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::Terminate), 1);
    assert_eq!(count_link(&a, LinkActionType::ApplyIdentity), 0);
    c.on_disconnected(7, 200);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::ApplyIdentity), 0); // still cooling down
    c.tick(460);
    let a = drain_link(&mut c);
    assert_eq!(a.len(), 2);
    assert_eq!(a[0].typ, LinkActionType::ApplyIdentity);
    assert_eq!(a[0].slot, 1);
    assert_eq!(a[1].typ, LinkActionType::StartAdvertising);
    assert_eq!(a[1].slot, 1);
}

#[test]
fn latest_selection_wins_during_transition() {
    let mut c = connected_on(0);
    c.request_select(1, false, 0);
    c.tick(100);
    c.request_select(2, false, 110);
    c.on_disconnected(7, 120);
    c.request_select(3, false, 130);
    c.tick(1000);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::ApplyIdentity), 1);
    assert_eq!(find_link(&a, LinkActionType::ApplyIdentity).unwrap().slot, 3);
    assert_eq!(count_link(&a, LinkActionType::StartAdvertising), 1);
}

#[test]
fn settled_cycling_commits_once() {
    let mut c = connected_on(0);
    c.request_next(true, 0);
    c.request_next(true, 200);
    c.request_next(true, 400);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::ReleaseInputs), 0);
    assert_eq!(c.snapshot(400).ui_slot, 3);
    assert_eq!(c.snapshot(400).active_slot, 0);
    c.tick(899);
    assert_eq!(count_link(&drain_link(&mut c), LinkActionType::MaskInputs), 0);
    c.tick(900);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::MaskInputs), 1);
    assert_eq!(c.snapshot(900).active_slot, 3);
}

#[test]
fn clearing_active_slot_while_connected() {
    let mut c = connected_on(0);
    c.request_clear(0, 0);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::ReleaseInputs), 1);
    assert_eq!(count_link(&a, LinkActionType::ClearSlot), 0); // not while the identity is in use
    c.tick(100);
    c.on_disconnected(7, 150);
    c.tick(500);
    let a = drain_link(&mut c);
    let clear = index_link(&a, LinkActionType::ClearSlot).unwrap();
    let apply = index_link(&a, LinkActionType::ApplyIdentity).unwrap();
    assert!(apply > clear);
    assert_eq!(count_link(&a, LinkActionType::StartAdvertising), 0);
    assert!(!c.slot_paired(0));
}

#[test]
fn clearing_other_slot_does_not_touch_the_link() {
    let mut c = connected_on(0);
    c.request_clear(4, 0);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::ClearSlot), 1);
    assert_eq!(find_link(&a, LinkActionType::ClearSlot).unwrap().slot, 4);
    assert_eq!(count_link(&a, LinkActionType::ReleaseInputs), 0);
}

#[test]
fn pairing_a_paired_slot_clears_and_rotates_first() {
    let mut c = LinkController::default();
    c.restore(1, paired_slots(&[1]), [false; 6]);
    c.on_stack_ready(0);
    drain_link(&mut c);
    c.request_pair(10);
    let a = drain_link(&mut c);
    let stop = index_link(&a, LinkActionType::StopAdvertising).unwrap();
    let clear = index_link(&a, LinkActionType::ClearSlot).unwrap();
    let apply = index_link(&a, LinkActionType::ApplyIdentity).unwrap();
    let adv = index_link(&a, LinkActionType::StartAdvertising).unwrap();
    assert!(clear > stop && apply > clear && adv > apply);
    assert!(a[adv].pairing);
}

#[test]
fn pairing_requested_while_connected_drops_existing_host() {
    let mut c = connected_on(0);
    c.request_pair(0);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::ReleaseInputs), 1);
    c.tick(100);
    c.on_disconnected(7, 120);
    c.tick(400);
    let a = drain_link(&mut c);
    assert!(index_link(&a, LinkActionType::ClearSlot).is_some());
    let adv = find_link(&a, LinkActionType::StartAdvertising);
    assert!(adv.unwrap().pairing);
}

#[test]
fn pairing_window_expiry_drops_unbonded_connection() {
    let mut c = LinkController::default();
    c.restore(0, [false; 6], [false; 6]);
    c.on_stack_ready(0);
    c.request_pair(0);
    c.on_connected(5, 1000);
    drain_link(&mut c);
    c.tick(119999);
    assert_eq!(count_link(&drain_link(&mut c), LinkActionType::ReleaseInputs), 0);
    c.tick(120000);
    let a = drain_link(&mut c);
    assert_eq!(find_link(&a, LinkActionType::PairingWindow).unwrap().slot, -1);
    assert_eq!(count_link(&a, LinkActionType::ReleaseInputs), 1);
    assert_eq!(c.snapshot(120000).last_drop, DropReason::PairingExpired);
}

#[test]
fn pairing_failure_drops_and_readvertises_for_pairing() {
    let mut c = LinkController::default();
    c.restore(0, [false; 6], [false; 6]);
    c.on_stack_ready(0);
    c.request_pair(0);
    c.on_connected(5, 1000);
    c.on_pairing_failed(5, 31000);
    drain_link(&mut c);
    assert_eq!(c.snapshot(31000).last_drop, DropReason::PairingFailed);
    c.tick(31100);
    c.on_disconnected(5, 31110);
    c.tick(31400);
    let a = drain_link(&mut c);
    let adv = find_link(&a, LinkActionType::StartAdvertising);
    assert!(adv.unwrap().pairing);
    assert_eq!(adv.unwrap().slot, 0);
}

#[test]
fn unencrypted_connection_is_kicked_on_paired_slot() {
    let mut c = LinkController::default();
    c.restore(0, paired_slots(&[0]), [false; 6]);
    c.on_stack_ready(0);
    c.on_connected(9, 100);
    drain_link(&mut c);
    c.tick(10099);
    assert_eq!(count_link(&drain_link(&mut c), LinkActionType::ReleaseInputs), 0);
    c.tick(10100);
    assert_eq!(count_link(&drain_link(&mut c), LinkActionType::ReleaseInputs), 1);
    assert_eq!(c.snapshot(10100).last_drop, DropReason::NotEncrypted);
}

#[test]
fn encryption_failure_on_reconnect_drops() {
    let mut c = LinkController::default();
    c.restore(0, paired_slots(&[0]), [false; 6]);
    c.on_stack_ready(0);
    c.on_connected(9, 100);
    c.on_encryption(9, false, 200);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::ReleaseInputs), 1);
    assert_eq!(c.snapshot(200).last_drop, DropReason::EncryptionFailed);
}

#[test]
fn disconnect_watchdog_unwedges_transition() {
    let mut c = connected_on(0);
    c.request_select(1, false, 0);
    c.tick(100);
    drain_link(&mut c);
    c.tick(3099);
    assert_eq!(c.snapshot(3099).phase, LinkPhase::Disconnecting);
    c.tick(3100);
    c.tick(3400);
    let a = drain_link(&mut c);
    assert_eq!(find_link(&a, LinkActionType::ApplyIdentity).unwrap().slot, 1);
}

#[test]
fn fast_advertising_drops_to_slow_after_30s() {
    let mut c = LinkController::default();
    c.restore(0, paired_slots(&[0]), [false; 6]);
    c.on_stack_ready(0);
    drain_link(&mut c);
    c.tick(29999);
    assert!(drain_link(&mut c).is_empty());
    c.tick(30000);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::StopAdvertising), 1);
    let adv = find_link(&a, LinkActionType::StartAdvertising).unwrap();
    assert!(!adv.fast);
    assert_eq!(adv.slot, 0);
}

#[test]
fn conn_params_requested_after_encryption_settles() {
    let mut c = LinkController::default();
    c.restore(0, paired_slots(&[0]), [false; 6]);
    c.on_stack_ready(0);
    c.on_connected(9, 0);
    c.on_encryption(9, true, 500);
    drain_link(&mut c);
    c.tick(2499);
    assert_eq!(count_link(&drain_link(&mut c), LinkActionType::RequestConnParams), 0);
    c.tick(2500);
    assert_eq!(count_link(&drain_link(&mut c), LinkActionType::RequestConnParams), 1);
    c.tick(9000);
    assert_eq!(count_link(&drain_link(&mut c), LinkActionType::RequestConnParams), 0);
}

#[test]
fn selecting_away_cancels_pairing_on_previous_slot() {
    let mut c = LinkController::default();
    c.restore(0, [false; 6], [false; 6]);
    c.on_stack_ready(0);
    c.request_pair(0);
    drain_link(&mut c);
    c.request_select(2, false, 10);
    let a = drain_link(&mut c);
    assert_eq!(find_link(&a, LinkActionType::PairingWindow).unwrap().slot, -1);
    assert_eq!(c.snapshot(10).pairing_slot, -1);
}

#[test]
fn swap_slots_keeps_the_connection_under_the_new_number() {
    let mut c = LinkController::default();
    c.restore(0, paired_slots(&[0]), [false; 6]); // bonded host on S1 only
    c.on_stack_ready(0);
    c.on_connected(7, 0);
    c.on_encryption(7, true, 0);
    c.set_slot_receiver(3, true);
    drain_link(&mut c);
    c.swap_slots(0, 2);
    assert!(!c.slot_paired(0));
    assert!(c.slot_paired(2));
    let s = c.snapshot(0);
    assert_eq!(s.active_slot, 2);
    assert_eq!(s.ui_slot, 2);
    assert_eq!(s.conn_slot, 2);
    assert_eq!(s.phase, LinkPhase::Connected);
    c.tick(60000);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::Terminate), 0);
    assert_eq!(count_link(&a, LinkActionType::ApplyIdentity), 0);

    c.swap_slots(3, 5); // a receiver moves too
    assert!(!c.slot_receiver(3));
    assert!(c.slot_receiver(5));
    assert_eq!(c.snapshot(0).active_slot, 2);
}

#[test]
fn swap_slots_while_advertising_continues_the_advertisement() {
    let mut c = LinkController::default();
    c.restore(1, paired_slots(&[1]), [false; 6]);
    c.on_stack_ready(0);
    let a = drain_link(&mut c);
    let adv = find_link(&a, LinkActionType::StartAdvertising).unwrap();
    assert_eq!(adv.slot, 1);
    c.swap_slots(1, 4);
    assert_eq!(c.snapshot(10).adv_slot, 4);
    assert_eq!(c.snapshot(10).active_slot, 4);
    c.tick(100);
    let a = drain_link(&mut c);
    assert_eq!(count_link(&a, LinkActionType::StopAdvertising), 0);
    assert_eq!(count_link(&a, LinkActionType::ApplyIdentity), 0);
}

// ---- HID descriptor ----------------------------------------------------------

fn decode_report(d: &HidDescriptor, report: &[u8]) -> DecodedInput {
    d.decode_input(report).unwrap()
}

#[test]
fn boot_keyboard_decodes_modifiers_and_keys() {
    let mut d = HidDescriptor::default();
    assert!(d.parse(&BOOT_KEYBOARD_DESCRIPTOR));
    assert!(d.has_keyboard());
    assert!(!d.uses_report_ids());
    let inp = decode_report(&d, &[0x02, 0x00, 0x04, 0x05, 0, 0, 0, 0]);
    assert!(inp.has_keyboard);
    assert_eq!(inp.keyboard.modifiers, 0x02);
    assert!(inp.keyboard.contains(0x04));
    assert!(inp.keyboard.contains(0x05));
    assert!(!inp.keyboard_rollover);
}

#[test]
fn boot_keyboard_flags_rollover() {
    let mut d = HidDescriptor::default();
    assert!(d.parse(&BOOT_KEYBOARD_DESCRIPTOR));
    let inp = decode_report(&d, &[0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01]);
    assert!(inp.keyboard_rollover);
}

#[test]
fn boot_keyboard_decodes_high_usages() {
    let mut d = HidDescriptor::default();
    assert!(d.parse(&BOOT_KEYBOARD_DESCRIPTOR));
    // F13 (0x68) and LANG1 (0x90) were lost by the old 0x65 logical maximum.
    let inp = decode_report(&d, &[0, 0, 0x68, 0x90, 0, 0, 0, 0]);
    assert!(inp.keyboard.contains(0x68));
    assert!(inp.keyboard.contains(0x90));
}

#[test]
fn nkro_bitmap_keyboard_with_report_id() {
    let desc = [
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x04, //
        0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, //
        0x75, 0x01, 0x95, 0x08, 0x81, 0x02, // modifiers
        0x19, 0x00, 0x29, 0x77, 0x95, 0x78, 0x81, 0x02, // bitmap 0..0x77
        0xC0,
    ];
    let mut d = HidDescriptor::default();
    assert!(d.parse(&desc));
    assert!(d.uses_report_ids());
    assert_eq!(d.input_size(4), 16);
    let mut report = [0u8; 17];
    report[0] = 0x04;
    report[1] = 0x01; // left control
    report[2 + 0x04 / 8] |= 1 << (0x04 % 8); // 'a'
    report[2 + 0x2C / 8] |= 1 << (0x2C % 8); // space
    let inp = decode_report(&d, &report);
    assert_eq!(inp.keyboard.modifiers, 0x01);
    assert!(inp.keyboard.contains(0x04));
    assert!(inp.keyboard.contains(0x2C));
}

#[test]
fn nkro_bitmap_more_than_six_keys_is_rollover() {
    let desc = [
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x19,
        0x00, 0x29, 0x3F, 0x95, 0x40, 0x81, 0x02, 0xC0,
    ];
    let mut d = HidDescriptor::default();
    assert!(d.parse(&desc));
    let mut report = [0u8; 8];
    report[0] = 0xF0; // usages 4..7
    report[1] = 0x0F; // usages 8..11
    let inp = decode_report(&d, &report);
    assert!(inp.keyboard_rollover);
}

#[test]
fn mouse_with_report_id_and_16bit_axes() {
    let desc = [
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x02, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19,
        0x01, 0x29, 0x10, 0x15, 0x00, 0x25, 0x01, 0x95, 0x10, 0x75, 0x01, 0x81, 0x02, 0x05, 0x01,
        0x16, 0x01, 0xF8, 0x26, 0xFF, 0x07, 0x75, 0x0C, 0x95, 0x02, 0x09, 0x30, 0x09, 0x31, 0x81,
        0x06, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x09, 0x38, 0x81, 0x06, 0x05, 0x0C,
        0x0A, 0x38, 0x02, 0x95, 0x01, 0x81, 0x06, 0xC0, 0xC0,
    ];
    let mut d = HidDescriptor::default();
    assert!(d.parse(&desc));
    assert!(d.has_mouse());
    assert!(!d.has_consumer());
    // buttons: left + button 4; X = -5 (12-bit), Y = +300; wheel -1; pan +2
    let x: i32 = -5 & 0xFFF;
    let y: i32 = 300;
    let report = [
        0x02,
        0x09,
        0x00,
        (x & 0xFF) as u8,
        (((x >> 8) & 0x0F) | ((y & 0x0F) << 4)) as u8,
        (y >> 4) as u8,
        0xFF,
        0x02,
    ];
    let inp = decode_report(&d, &report);
    assert!(inp.has_mouse);
    assert_eq!(inp.mouse.buttons, 0x09);
    assert_eq!(inp.mouse.x, -5);
    assert_eq!(inp.mouse.y, 300);
    assert_eq!(inp.mouse.wheel, -1);
    assert_eq!(inp.mouse.pan, 2);
}

#[test]
fn unknown_report_id_is_rejected() {
    let mut d = HidDescriptor::default();
    assert!(d.parse(ble::REPORT_MAP));
    assert!(d.decode_input(&[0x09, 0, 0]).is_none());
}

#[test]
fn consumer_array_and_bitmap() {
    let desc = [
        0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x03, //
        0x15, 0x00, 0x26, 0xFF, 0x03, 0x19, 0x00, 0x2A, 0xFF, 0x03, 0x75, 0x10, 0x95, 0x01, 0x81,
        0x00, 0xC0, //
        0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x05, //
        0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x09, 0xE9, 0x09, 0xEA, 0x09, 0xE2, 0x81,
        0x02, 0x95, 0x05, 0x81, 0x01, 0xC0,
    ];
    let mut d = HidDescriptor::default();
    assert!(d.parse(&desc));
    assert!(d.has_consumer());
    let inp = decode_report(&d, &[0x03, 0xCD, 0x00]);
    assert!(inp.has_consumer);
    assert_eq!(inp.consumer, 0x00CD);
    let inp = decode_report(&d, &[0x05, 0x02]);
    assert_eq!(inp.consumer, 0x00EA);
    let inp = decode_report(&d, &[0x05, 0x00]);
    assert!(inp.has_consumer);
    assert_eq!(inp.consumer, 0);
}

#[test]
fn led_output_honours_report_id_and_bit_positions() {
    let desc = [
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15,
        0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x05, 0x08, 0x09, 0x02, 0x09, 0x01,
        0x95, 0x02, 0x91, 0x02, // Caps at bit 0, Num at bit 1
        0x95, 0x06, 0x91, 0x01, 0xC0,
    ];
    let mut d = HidDescriptor::default();
    assert!(d.parse(&desc));
    assert!(d.has_led_output());
    assert_eq!(d.led_report_id(), 1);
    let mut out = [0u8; 4];
    assert_eq!(d.build_led_output(crate::hid::led::CAPS_LOCK, &mut out), 1);
    assert_eq!(out[0], 0x01);
    assert_eq!(
        d.build_led_output(crate::hid::led::NUM_LOCK | crate::hid::led::CAPS_LOCK, &mut out),
        1
    );
    assert_eq!(out[0], 0x03);
}

#[test]
fn logical_max_written_as_negative_byte() {
    // "25 FF" with an 8-bit field: meant 255.
    let desc = [
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x15, 0x00, 0x25, 0xFF, 0x19, 0x00, 0x29,
        0xFF, 0x75, 0x08, 0x95, 0x06, 0x81, 0x00, 0xC0,
    ];
    let mut d = HidDescriptor::default();
    assert!(d.parse(&desc));
    let inp = decode_report(&d, &[0x90, 0x04, 0, 0, 0, 0]);
    assert!(inp.keyboard.contains(0x90));
    assert!(inp.keyboard.contains(0x04));
}

#[test]
fn absolute_pointer_is_ignored() {
    let desc = [
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x00, 0x26,
        0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0xC0,
    ];
    let mut d = HidDescriptor::default();
    assert!(d.parse(&desc));
    let inp = decode_report(&d, &[0x10, 0x00, 0x20, 0x00]);
    assert_eq!(inp.mouse.x, 0);
    assert_eq!(inp.mouse.y, 0);
}

#[test]
fn truncated_descriptor_fails_cleanly() {
    let desc = [0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x26, 0xFF];
    let mut d = HidDescriptor::default();
    assert!(!d.parse(&desc));
    assert!(d.fields().is_empty());
}

// ---- report scheduler --------------------------------------------------------

fn drain_scheduler(s: &mut ReportScheduler, now_us: u32) -> Vec<OutgoingReport> {
    let mut out = Vec::new();
    while let Some(r) = s.pop(now_us) {
        out.push(r);
    }
    out
}

#[test]
fn idle_scheduler_sends_nothing() {
    let mut s = ReportScheduler::default();
    s.reset(0);
    assert!(s.pop(1_000_000).is_none());
}

#[test]
fn order_is_preserved_across_kinds() {
    let mut s = ReportScheduler::default();
    s.set_reports_per_interval(20);
    s.reset(0);
    s.push_keyboard(kb_state(0x01, 0), 10); // ctrl down
    s.push_mouse(mouse_sample(0x01, 0, 0), 20); // click down
    s.push_mouse(mouse_sample(0x00, 0, 0), 30); // click up
    s.push_keyboard(kb_state(0x00, 0), 40); // ctrl up
    let out = drain_scheduler(&mut s, 50);
    assert_eq!(out.len(), 4);
    assert_eq!(out[0].kind, ReportKind::Keyboard);
    assert_eq!(out[0].keyboard.modifiers, 0x01);
    assert_eq!(out[1].kind, ReportKind::Mouse);
    assert_eq!(out[1].mouse.buttons, 0x01);
    assert_eq!(out[2].kind, ReportKind::Mouse);
    assert_eq!(out[2].mouse.buttons, 0x00);
    assert_eq!(out[3].kind, ReportKind::Keyboard);
    assert_eq!(out[3].keyboard.modifiers, 0x00);
}

#[test]
fn mouse_motion_accumulates_until_button_change() {
    let mut s = ReportScheduler::default();
    s.set_reports_per_interval(20);
    s.reset(0);
    for i in 0..10 {
        s.push_mouse(mouse_sample(0x00, 2, -1), i);
    }
    s.push_mouse(mouse_sample(0x01, 1, 0), 20);
    let out = drain_scheduler(&mut s, 25);
    assert_eq!(out.len(), 2);
    assert_eq!(out[0].mouse.x, 20);
    assert_eq!(out[0].mouse.y, -10);
    assert_eq!(out[1].mouse.buttons, 0x01);
    assert_eq!(out[1].mouse.x, 1);
}

#[test]
fn token_bucket_limits_burst_and_refills() {
    let mut s = ReportScheduler::default();
    s.set_interval_us(15000);
    s.set_reports_per_interval(3);
    s.reset(0);
    for i in 0..20 {
        s.push_keyboard(kb_state(0, 4 + i as u8), 0);
    }
    let first = drain_scheduler(&mut s, 0);
    assert_eq!(first.len(), s.reports_per_interval() as usize);
    let second = drain_scheduler(&mut s, 15000);
    assert_eq!(second.len(), s.reports_per_interval() as usize);
}

#[test]
fn keyboard_overflow_keeps_latest_state() {
    let mut s = ReportScheduler::default();
    s.reset(0);
    for i in 0..(KEYBOARD_DEPTH + 5) {
        s.push_keyboard(kb_state(0, 4 + i as u8), 0);
    }
    assert_eq!(s.stats().keyboard_overwritten, 5);
    let mut last = 0u8;
    let mut t = 0u32;
    while s.pending() {
        t += 15000;
        while let Some(r) = s.pop(t) {
            last = r.keyboard.keys[0];
        }
    }
    assert_eq!(last, (4 + KEYBOARD_DEPTH + 4) as u8);
}

#[test]
fn waiting_mouse_motion_jumps_keyboard_backlog() {
    let mut s = ReportScheduler::default();
    s.set_interval_us(15000);
    s.set_reports_per_interval(1);
    s.reset(0);
    while s.pop(0).is_some() {}
    for i in 0..10 {
        s.push_keyboard(kb_state(0, 4 + i as u8), 0);
    }
    s.push_mouse(mouse_sample(0, 5, 5), 1000);
    // 20 ms later one token is available; motion has waited > 16 ms.
    let r = s.pop(21000).unwrap();
    assert_eq!(r.kind, ReportKind::Mouse);
    assert_eq!(r.mouse.x, 5);
    assert_eq!(s.stats().mouse_deadline_sends, 1);
}

#[test]
fn budget_covers_60hz_mouse_on_slow_intervals() {
    let mut s = ReportScheduler::default();
    s.set_reports_per_interval(1);
    s.set_interval_us(30000);
    // 60 Hz needs 2 mouse frames per 30 ms interval, plus headroom.
    assert!(s.reports_per_interval() >= 4);
    s.set_interval_us(7500);
    assert!(s.reports_per_interval() >= 3);
}

#[test]
fn large_motion_is_split_without_loss() {
    let mut s = ReportScheduler::default();
    s.set_reports_per_interval(10);
    s.set_mouse_limit(127);
    s.reset(0);
    s.push_mouse(mouse_sample(0, 300, -260), 0);
    let out = drain_scheduler(&mut s, 0);
    let mut x = 0;
    let mut y = 0;
    for r in out.iter() {
        assert!(r.mouse.x <= 127 && r.mouse.x >= -127);
        x += r.mouse.x;
        y += r.mouse.y;
    }
    assert_eq!(x, 300);
    assert_eq!(y, -260);
}

#[test]
fn unpop_returns_report_to_front() {
    let mut s = ReportScheduler::default();
    s.set_reports_per_interval(10);
    s.reset(0);
    s.push_keyboard(kb_state(0, 4), 0);
    s.push_keyboard(kb_state(0, 5), 0);
    let r = s.pop(0).unwrap();
    s.unpop(&r);
    let r = s.pop(0).unwrap();
    assert_eq!(r.keyboard.keys[0], 4);
}

// ---- BLE report map ----------------------------------------------------------

fn parsed_map() -> HidDescriptor {
    let mut d = HidDescriptor::default();
    assert!(d.parse(ble::REPORT_MAP));
    d
}

#[test]
fn report_map_sizes_match_constants() {
    let d = parsed_map();
    assert!(d.uses_report_ids());
    assert_eq!(d.input_size(ble::KEYBOARD_REPORT_ID), ble::KEYBOARD_INPUT_SIZE);
    assert_eq!(d.input_size(ble::MOUSE_REPORT_ID), ble::MOUSE_INPUT_SIZE);
    assert_eq!(d.input_size(ble::CONSUMER_REPORT_ID), ble::CONSUMER_INPUT_SIZE);
    assert!(d.has_keyboard());
    assert!(d.has_mouse());
    assert!(d.has_consumer());
    assert!(d.has_led_output());
    assert_eq!(d.led_report_id(), ble::KEYBOARD_REPORT_ID);
    let mut led = [0u8; 4];
    assert_eq!(
        d.build_led_output(crate::hid::led::CAPS_LOCK, &mut led),
        ble::KEYBOARD_OUTPUT_SIZE
    );
    assert_eq!(led[0], crate::hid::led::CAPS_LOCK);
}

#[test]
fn report_map_keyboard_covers_full_usage_range() {
    let d = parsed_map();
    let mut found = false;
    for f in d.fields() {
        if f.kind == HidFieldKind::Input
            && f.usage_page == page::KEYBOARD
            && f.is_array
            && !f.is_constant
        {
            found = true;
            assert_eq!(f.logical_max, 255);
            assert_eq!(f.usage_max, 255);
            assert_eq!(f.count, 6);
        }
    }
    assert!(found);
}

#[test]
fn keyboard_encoding_round_trips() {
    let d = parsed_map();
    let mut state = KeyboardState::default();
    state.modifiers = 0x22;
    state.keys = [0x04, 0x68, 0x90, 0, 0, 0];
    let mut report = [0u8; 1 + ble::KEYBOARD_INPUT_SIZE];
    report[0] = ble::KEYBOARD_REPORT_ID;
    ble::encode_keyboard(&state, (&mut report[1..]).try_into().unwrap());
    let inp = d.decode_input(&report).unwrap();
    assert_eq!(inp.keyboard.modifiers, 0x22);
    assert!(inp.keyboard.contains(0x04));
    assert!(inp.keyboard.contains(0x68));
    assert!(inp.keyboard.contains(0x90));
}

#[test]
fn mouse_encoding_round_trips_and_clamps() {
    let d = parsed_map();
    let sample = MouseSample {
        buttons: 0x05,
        x: -1234,
        y: 40000,
        wheel: -3,
        pan: 200,
    };
    let mut report = [0u8; 1 + ble::MOUSE_INPUT_SIZE];
    report[0] = ble::MOUSE_REPORT_ID;
    let rest = ble::encode_mouse(&sample, (&mut report[1..]).try_into().unwrap());
    let inp = d.decode_input(&report).unwrap();
    assert_eq!(inp.mouse.buttons, 0x05);
    assert_eq!(inp.mouse.x, -1234);
    assert_eq!(inp.mouse.y, 32767);
    assert_eq!(inp.mouse.wheel, -3);
    assert_eq!(inp.mouse.pan, 127);
    assert_eq!(rest.y, 40000 - 32767);
    assert_eq!(rest.pan, 200 - 127);
    assert_eq!(rest.x, 0);
}

#[test]
fn consumer_encoding_round_trips() {
    let d = parsed_map();
    let mut report = [0u8; 1 + ble::CONSUMER_INPUT_SIZE];
    report[0] = ble::CONSUMER_REPORT_ID;
    ble::encode_consumer(usage::AC_BACK, (&mut report[1..]).try_into().unwrap());
    let inp = d.decode_input(&report).unwrap();
    assert_eq!(inp.consumer, usage::AC_BACK);
}

#[test]
fn boot_mouse_encoding_clamps_to_8_bits() {
    let sample = MouseSample {
        buttons: 0x1F,
        x: 300,
        y: -10,
        ..Default::default()
    };
    let mut out = [0u8; ble::BOOT_MOUSE_INPUT_SIZE];
    let rest = ble::encode_boot_mouse(&sample, &mut out);
    assert_eq!(out[0], 0x07);
    assert_eq!(out[1] as i8, 127);
    assert_eq!(out[2] as i8, -10);
    assert_eq!(rest.x, 173);
}
