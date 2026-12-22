#include <vector>

#include "check.hpp"
#include "router_core/link_controller.hpp"

using namespace router;

namespace {

std::vector<LinkAction> drain(LinkController& c) {
    std::vector<LinkAction> out;
    LinkAction a;
    while (c.poll_action(&a)) {
        out.push_back(a);
    }
    return out;
}

int count(const std::vector<LinkAction>& actions, LinkActionType type) {
    int n = 0;
    for (const auto& a : actions) {
        if (a.type == type) {
            ++n;
        }
    }
    return n;
}

const LinkAction* find(const std::vector<LinkAction>& actions, LinkActionType type) {
    for (const auto& a : actions) {
        if (a.type == type) {
            return &a;
        }
    }
    return nullptr;
}

int index_of(const std::vector<LinkAction>& actions, LinkActionType type) {
    for (size_t i = 0; i < actions.size(); ++i) {
        if (actions[i].type == type) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

std::array<bool, kSlotCount> paired(std::initializer_list<int> slots) {
    std::array<bool, kSlotCount> p = {};
    for (int s : slots) {
        p[static_cast<size_t>(s)] = true;
    }
    return p;
}

// Controller connected and encrypted on `slot`.
LinkController connected_on(int slot, uint32_t* now) {
    LinkController c;
    c.restore(slot, paired({0, 1, 2, 3, 4, 5}));
    c.on_stack_ready(*now);
    c.on_connected(7, *now);
    c.on_encryption(7, true, *now);
    drain(c);
    return c;
}

}  // namespace

TEST(boot_on_paired_slot_applies_identity_then_advertises_fast) {
    LinkController c;
    c.restore(2, paired({2}));
    c.on_stack_ready(0);
    const auto a = drain(c);
    CHECK_EQ(a.size(), 2u);
    CHECK(a[0].type == LinkActionType::kApplyIdentity && a[0].slot == 2);
    CHECK(a[1].type == LinkActionType::kStartAdvertising && a[1].slot == 2 && !a[1].pairing && a[1].fast);
    CHECK(c.snapshot(0).phase == LinkPhase::kAdvertising);
}

TEST(unpaired_slot_does_not_advertise) {
    LinkController c;
    c.restore(0, paired({}));
    c.on_stack_ready(0);
    const auto a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kStartAdvertising), 0);
    CHECK(c.snapshot(0).phase == LinkPhase::kIdle);
}

TEST(pairing_flow_keeps_connection_after_bond) {
    LinkController c;
    c.restore(0, paired({}));
    c.on_stack_ready(0);
    drain(c);
    c.request_pair(10);
    auto a = drain(c);
    CHECK(find(a, LinkActionType::kPairingWindow) && find(a, LinkActionType::kPairingWindow)->slot == 0);
    const auto* adv = find(a, LinkActionType::kStartAdvertising);
    CHECK(adv && adv->pairing);
    c.on_connected(3, 100);
    c.on_passkey_requested(3, 200);
    a = drain(c);
    CHECK(find(a, LinkActionType::kPasskeyCapture) && find(a, LinkActionType::kPasskeyCapture)->enabled);
    c.on_encryption(3, true, 5000);
    c.on_bond_stored(0, 5000);
    a = drain(c);
    CHECK(find(a, LinkActionType::kPairingWindow) && find(a, LinkActionType::kPairingWindow)->slot == -1);
    CHECK_EQ(count(a, LinkActionType::kReleaseInputs), 0);
    CHECK(c.slot_paired(0));
    c.tick(200000);  // long after the pairing window would have expired
    a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kTerminate), 0);
    CHECK(c.snapshot(200000).phase == LinkPhase::kConnected);
}

TEST(bond_stored_before_encryption_event_keeps_the_link) {
    // NimBLE writes the keys before it reports encryption, and typing the
    // passkey can take longer than the unencrypted grace period.
    LinkController c;
    c.restore(0, paired({}));
    c.on_stack_ready(0);
    drain(c);
    c.request_pair(10);
    drain(c);
    c.on_connected(3, 100);
    c.on_passkey_requested(3, 200);
    drain(c);
    c.on_bond_stored(0, 20000);
    auto a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kReleaseInputs), 0);
    CHECK_EQ(count(a, LinkActionType::kTerminate), 0);
    c.on_encryption(3, true, 20001);
    c.tick(20100);
    a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kTerminate), 0);
    CHECK(c.snapshot(20100).phase == LinkPhase::kConnected);
}

TEST(switch_while_connected_releases_terminates_cools_down_then_switches) {
    uint32_t now = 0;
    LinkController c = connected_on(0, &now);
    c.request_select(1, false, 100);
    auto a = drain(c);
    CHECK(index_of(a, LinkActionType::kMaskInputs) >= 0);
    CHECK(index_of(a, LinkActionType::kPersistActiveSlot) >= 0);
    CHECK(index_of(a, LinkActionType::kReleaseInputs) >= 0);
    CHECK_EQ(count(a, LinkActionType::kTerminate), 0);
    c.tick(130);
    CHECK_EQ(count(drain(c), LinkActionType::kTerminate), 0);
    c.tick(170);
    a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kTerminate), 1);
    CHECK_EQ(count(a, LinkActionType::kApplyIdentity), 0);
    c.on_disconnected(7, 200);
    a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kApplyIdentity), 0);  // still cooling down
    c.tick(460);
    a = drain(c);
    CHECK(a.size() == 2 && a[0].type == LinkActionType::kApplyIdentity && a[0].slot == 1);
    CHECK(a[1].type == LinkActionType::kStartAdvertising && a[1].slot == 1);
}

TEST(latest_selection_wins_during_transition) {
    uint32_t now = 0;
    LinkController c = connected_on(0, &now);
    c.request_select(1, false, 0);
    c.tick(100);
    c.request_select(2, false, 110);
    c.on_disconnected(7, 120);
    c.request_select(3, false, 130);
    c.tick(1000);
    const auto a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kApplyIdentity), 1);
    CHECK_EQ(find(a, LinkActionType::kApplyIdentity)->slot, 3);
    CHECK_EQ(count(a, LinkActionType::kStartAdvertising), 1);
}

TEST(settled_cycling_commits_once) {
    uint32_t now = 0;
    LinkController c = connected_on(0, &now);
    c.request_next(true, 0);
    c.request_next(true, 200);
    c.request_next(true, 400);
    auto a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kReleaseInputs), 0);
    CHECK_EQ(c.snapshot(400).ui_slot, 3);
    CHECK_EQ(c.snapshot(400).active_slot, 0);
    c.tick(899);
    CHECK_EQ(count(drain(c), LinkActionType::kMaskInputs), 0);
    c.tick(900);
    a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kMaskInputs), 1);
    CHECK_EQ(c.snapshot(900).active_slot, 3);
}

TEST(clearing_active_slot_while_connected) {
    uint32_t now = 0;
    LinkController c = connected_on(0, &now);
    c.request_clear(0, 0);
    auto a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kReleaseInputs), 1);
    CHECK_EQ(count(a, LinkActionType::kClearSlot), 0);  // not while the identity is in use
    c.tick(100);
    c.on_disconnected(7, 150);
    c.tick(500);
    a = drain(c);
    CHECK(index_of(a, LinkActionType::kClearSlot) >= 0);
    CHECK(index_of(a, LinkActionType::kApplyIdentity) > index_of(a, LinkActionType::kClearSlot));
    CHECK_EQ(count(a, LinkActionType::kStartAdvertising), 0);
    CHECK(!c.slot_paired(0));
}

TEST(clearing_other_slot_does_not_touch_the_link) {
    uint32_t now = 0;
    LinkController c = connected_on(0, &now);
    c.request_clear(4, 0);
    const auto a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kClearSlot), 1);
    CHECK_EQ(find(a, LinkActionType::kClearSlot)->slot, 4);
    CHECK_EQ(count(a, LinkActionType::kReleaseInputs), 0);
}

TEST(pairing_a_paired_slot_clears_and_rotates_first) {
    LinkController c;
    c.restore(1, paired({1}));
    c.on_stack_ready(0);
    drain(c);
    c.request_pair(10);
    const auto a = drain(c);
    const int stop = index_of(a, LinkActionType::kStopAdvertising);
    const int clear = index_of(a, LinkActionType::kClearSlot);
    const int apply = index_of(a, LinkActionType::kApplyIdentity);
    const int adv = index_of(a, LinkActionType::kStartAdvertising);
    CHECK(stop >= 0 && clear > stop && apply > clear && adv > apply);
    CHECK(a[static_cast<size_t>(adv)].pairing);
}

TEST(pairing_requested_while_connected_drops_existing_host) {
    uint32_t now = 0;
    LinkController c = connected_on(0, &now);
    c.request_pair(0);
    auto a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kReleaseInputs), 1);
    c.tick(100);
    c.on_disconnected(7, 120);
    c.tick(400);
    a = drain(c);
    CHECK(index_of(a, LinkActionType::kClearSlot) >= 0);
    const auto* adv = find(a, LinkActionType::kStartAdvertising);
    CHECK(adv && adv->pairing);
}

TEST(pairing_window_expiry_drops_unbonded_connection) {
    LinkController c;
    c.restore(0, paired({}));
    c.on_stack_ready(0);
    c.request_pair(0);
    c.on_connected(5, 1000);
    drain(c);
    c.tick(119999);
    CHECK_EQ(count(drain(c), LinkActionType::kReleaseInputs), 0);
    c.tick(120000);
    const auto a = drain(c);
    CHECK(find(a, LinkActionType::kPairingWindow) && find(a, LinkActionType::kPairingWindow)->slot == -1);
    CHECK_EQ(count(a, LinkActionType::kReleaseInputs), 1);
    CHECK(c.snapshot(120000).last_drop == DropReason::kPairingExpired);
}

TEST(pairing_failure_drops_and_readvertises_for_pairing) {
    LinkController c;
    c.restore(0, paired({}));
    c.on_stack_ready(0);
    c.request_pair(0);
    c.on_connected(5, 1000);
    c.on_pairing_failed(5, 31000);
    drain(c);
    CHECK(c.snapshot(31000).last_drop == DropReason::kPairingFailed);
    c.tick(31100);
    c.on_disconnected(5, 31110);
    c.tick(31400);
    const auto a = drain(c);
    const auto* adv = find(a, LinkActionType::kStartAdvertising);
    CHECK(adv && adv->pairing && adv->slot == 0);
}

TEST(unencrypted_connection_is_kicked_on_paired_slot) {
    LinkController c;
    c.restore(0, paired({0}));
    c.on_stack_ready(0);
    c.on_connected(9, 100);
    drain(c);
    c.tick(10099);
    CHECK_EQ(count(drain(c), LinkActionType::kReleaseInputs), 0);
    c.tick(10100);
    CHECK_EQ(count(drain(c), LinkActionType::kReleaseInputs), 1);
    CHECK(c.snapshot(10100).last_drop == DropReason::kNotEncrypted);
}

TEST(encryption_failure_on_reconnect_drops) {
    LinkController c;
    c.restore(0, paired({0}));
    c.on_stack_ready(0);
    c.on_connected(9, 100);
    c.on_encryption(9, false, 200);
    const auto a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kReleaseInputs), 1);
    CHECK(c.snapshot(200).last_drop == DropReason::kEncryptionFailed);
}

TEST(disconnect_watchdog_unwedges_transition) {
    uint32_t now = 0;
    LinkController c = connected_on(0, &now);
    c.request_select(1, false, 0);
    c.tick(100);
    drain(c);
    c.tick(3099);
    CHECK(c.snapshot(3099).phase == LinkPhase::kDisconnecting);
    c.tick(3100);
    c.tick(3400);
    const auto a = drain(c);
    CHECK(find(a, LinkActionType::kApplyIdentity) && find(a, LinkActionType::kApplyIdentity)->slot == 1);
}

TEST(fast_advertising_drops_to_slow_after_30s) {
    LinkController c;
    c.restore(0, paired({0}));
    c.on_stack_ready(0);
    drain(c);
    c.tick(29999);
    CHECK(drain(c).empty());
    c.tick(30000);
    const auto a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kStopAdvertising), 1);
    const auto* adv = find(a, LinkActionType::kStartAdvertising);
    CHECK(adv && !adv->fast && adv->slot == 0);
}

TEST(conn_params_requested_after_encryption_settles) {
    LinkController c;
    c.restore(0, paired({0}));
    c.on_stack_ready(0);
    c.on_connected(9, 0);
    c.on_encryption(9, true, 500);
    drain(c);
    c.tick(2499);
    CHECK_EQ(count(drain(c), LinkActionType::kRequestConnParams), 0);
    c.tick(2500);
    CHECK_EQ(count(drain(c), LinkActionType::kRequestConnParams), 1);
    c.tick(9000);
    CHECK_EQ(count(drain(c), LinkActionType::kRequestConnParams), 0);
}

TEST(selecting_away_cancels_pairing_on_previous_slot) {
    LinkController c;
    c.restore(0, paired({}));
    c.on_stack_ready(0);
    c.request_pair(0);
    drain(c);
    c.request_select(2, false, 10);
    const auto a = drain(c);
    CHECK(find(a, LinkActionType::kPairingWindow) && find(a, LinkActionType::kPairingWindow)->slot == -1);
    CHECK_EQ(c.snapshot(10).pairing_slot, -1);
}

TEST(swap_slots_keeps_the_connection_under_the_new_number) {
    const uint32_t now = 0;
    LinkController c;
    c.restore(0, paired({0}));  // bonded host on S1 only
    c.on_stack_ready(now);
    c.on_connected(7, now);
    c.on_encryption(7, true, now);
    c.set_slot_receiver(3, true);
    drain(c);
    c.swap_slots(0, 2);
    CHECK(!c.slot_paired(0));
    CHECK(c.slot_paired(2));
    const LinkSnapshot s = c.snapshot(now);
    CHECK_EQ(s.active_slot, 2);
    CHECK_EQ(s.ui_slot, 2);
    CHECK_EQ(s.conn_slot, 2);
    CHECK(s.phase == LinkPhase::kConnected);
    c.tick(now + 60000);
    auto a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kTerminate), 0);
    CHECK_EQ(count(a, LinkActionType::kApplyIdentity), 0);

    c.swap_slots(3, 5);  // a receiver moves too
    CHECK(!c.slot_receiver(3));
    CHECK(c.slot_receiver(5));
    CHECK_EQ(c.snapshot(now).active_slot, 2);
}

TEST(swap_slots_while_advertising_continues_the_advertisement) {
    LinkController c;
    c.restore(1, paired({1}));
    c.on_stack_ready(0);
    auto a = drain(c);
    const auto* adv = find(a, LinkActionType::kStartAdvertising);
    CHECK(adv && adv->slot == 1);
    c.swap_slots(1, 4);
    CHECK_EQ(c.snapshot(10).adv_slot, 4);
    CHECK_EQ(c.snapshot(10).active_slot, 4);
    c.tick(100);
    a = drain(c);
    CHECK_EQ(count(a, LinkActionType::kStopAdvertising), 0);
    CHECK_EQ(count(a, LinkActionType::kApplyIdentity), 0);
}
