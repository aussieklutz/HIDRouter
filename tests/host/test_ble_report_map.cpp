// The BLE report map is a contract: these tests parse it with the USB-side
// parser and check every constant the GATT service and encoders rely on.

#include <vector>

#include "check.hpp"
#include "router_core/ble_report_map.hpp"
#include "router_core/hid_descriptor.hpp"

using namespace router;

namespace {

HidDescriptor parsed_map() {
    HidDescriptor d;
    CHECK(d.parse(ble_hid::kReportMap, ble_hid::kReportMapSize));
    return d;
}

}  // namespace

TEST(report_map_sizes_match_constants) {
    const auto d = parsed_map();
    CHECK(d.uses_report_ids());
    CHECK_EQ(d.input_size(ble_hid::kKeyboardReportId), ble_hid::kKeyboardInputSize);
    CHECK_EQ(d.input_size(ble_hid::kMouseReportId), ble_hid::kMouseInputSize);
    CHECK_EQ(d.input_size(ble_hid::kConsumerReportId), ble_hid::kConsumerInputSize);
    CHECK(d.has_keyboard());
    CHECK(d.has_mouse());
    CHECK(d.has_consumer());
    CHECK(d.has_led_output());
    CHECK_EQ(d.led_report_id(), ble_hid::kKeyboardReportId);
    uint8_t led[4] = {};
    CHECK_EQ(d.build_led_output(led::kCapsLock, led, sizeof(led)), ble_hid::kKeyboardOutputSize);
    CHECK_EQ(led[0], led::kCapsLock);
}

TEST(report_map_keyboard_covers_full_usage_range) {
    const auto d = parsed_map();
    bool found = false;
    for (const auto& f : d.fields()) {
        if (f.kind == HidField::Kind::kInput && f.usage_page == page::kKeyboard && f.is_array && !f.is_constant) {
            found = true;
            CHECK_EQ(f.logical_max, 255);
            CHECK_EQ(f.usage_max, 255);
            CHECK_EQ(f.count, 6);
        }
    }
    CHECK(found);
}

TEST(keyboard_encoding_round_trips) {
    const auto d = parsed_map();
    KeyboardState state;
    state.modifiers = 0x22;
    state.keys = {0x04, 0x68, 0x90, 0, 0, 0};
    std::vector<uint8_t> report(1 + ble_hid::kKeyboardInputSize);
    report[0] = ble_hid::kKeyboardReportId;
    ble_hid::encode_keyboard(state, &report[1]);
    DecodedInput in;
    CHECK(d.decode_input(report.data(), report.size(), &in));
    CHECK_EQ(in.keyboard.modifiers, 0x22);
    CHECK(in.keyboard.contains(0x04));
    CHECK(in.keyboard.contains(0x68));
    CHECK(in.keyboard.contains(0x90));
}

TEST(mouse_encoding_round_trips_and_clamps) {
    const auto d = parsed_map();
    MouseSample sample;
    sample.buttons = 0x05;
    sample.x = -1234;
    sample.y = 40000;
    sample.wheel = -3;
    sample.pan = 200;
    std::vector<uint8_t> report(1 + ble_hid::kMouseInputSize);
    report[0] = ble_hid::kMouseReportId;
    const MouseSample rest = ble_hid::encode_mouse(sample, &report[1]);
    DecodedInput in;
    CHECK(d.decode_input(report.data(), report.size(), &in));
    CHECK_EQ(in.mouse.buttons, 0x05);
    CHECK_EQ(in.mouse.x, -1234);
    CHECK_EQ(in.mouse.y, 32767);
    CHECK_EQ(in.mouse.wheel, -3);
    CHECK_EQ(in.mouse.pan, 127);
    CHECK_EQ(rest.y, 40000 - 32767);
    CHECK_EQ(rest.pan, 200 - 127);
    CHECK_EQ(rest.x, 0);
}

TEST(consumer_encoding_round_trips) {
    const auto d = parsed_map();
    std::vector<uint8_t> report(1 + ble_hid::kConsumerInputSize);
    report[0] = ble_hid::kConsumerReportId;
    ble_hid::encode_consumer(usage::kAcBack, &report[1]);
    DecodedInput in;
    CHECK(d.decode_input(report.data(), report.size(), &in));
    CHECK_EQ(in.consumer, usage::kAcBack);
}

TEST(boot_mouse_encoding_clamps_to_8_bits) {
    MouseSample sample;
    sample.buttons = 0x1F;
    sample.x = 300;
    sample.y = -10;
    uint8_t out[ble_hid::kBootMouseInputSize] = {};
    const MouseSample rest = ble_hid::encode_boot_mouse(sample, out);
    CHECK_EQ(out[0], 0x07);
    CHECK_EQ(static_cast<int8_t>(out[1]), 127);
    CHECK_EQ(static_cast<int8_t>(out[2]), -10);
    CHECK_EQ(rest.x, 173);
}
