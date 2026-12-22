#include <cstdint>
#include <vector>

#include "check.hpp"
#include "router_core/ble_report_map.hpp"
#include "router_core/hid_descriptor.hpp"

using namespace router;

namespace {

DecodedInput decode(const HidDescriptor& d, std::vector<uint8_t> report) {
    DecodedInput out;
    CHECK(d.decode_input(report.data(), report.size(), &out));
    return out;
}

}  // namespace

TEST(boot_keyboard_decodes_modifiers_and_keys) {
    HidDescriptor d;
    CHECK(d.parse(kBootKeyboardDescriptor, kBootKeyboardDescriptorSize));
    CHECK(d.has_keyboard());
    CHECK(!d.uses_report_ids());
    const auto in = decode(d, {0x02, 0x00, 0x04, 0x05, 0, 0, 0, 0});
    CHECK(in.has_keyboard);
    CHECK_EQ(in.keyboard.modifiers, 0x02);
    CHECK(in.keyboard.contains(0x04));
    CHECK(in.keyboard.contains(0x05));
    CHECK(!in.keyboard_rollover);
}

TEST(boot_keyboard_flags_rollover) {
    HidDescriptor d;
    CHECK(d.parse(kBootKeyboardDescriptor, kBootKeyboardDescriptorSize));
    const auto in = decode(d, {0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01});
    CHECK(in.keyboard_rollover);
}

TEST(boot_keyboard_decodes_high_usages) {
    HidDescriptor d;
    CHECK(d.parse(kBootKeyboardDescriptor, kBootKeyboardDescriptorSize));
    // F13 (0x68) and LANG1 (0x90) were lost by the old 0x65 logical maximum.
    const auto in = decode(d, {0, 0, 0x68, 0x90, 0, 0, 0, 0});
    CHECK(in.keyboard.contains(0x68));
    CHECK(in.keyboard.contains(0x90));
}

TEST(nkro_bitmap_keyboard_with_report_id) {
    const uint8_t desc[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x04,                          //
        0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,              //
        0x75, 0x01, 0x95, 0x08, 0x81, 0x02,                                      // modifiers
        0x19, 0x00, 0x29, 0x77, 0x95, 0x78, 0x81, 0x02,                          // bitmap 0..0x77
        0xC0,
    };
    HidDescriptor d;
    CHECK(d.parse(desc, sizeof(desc)));
    CHECK(d.uses_report_ids());
    CHECK_EQ(d.input_size(4), 16u);
    std::vector<uint8_t> report(17, 0);
    report[0] = 0x04;
    report[1] = 0x01;                          // left control
    report[2 + 0x04 / 8] |= 1u << (0x04 % 8);  // 'a'
    report[2 + 0x2C / 8] |= 1u << (0x2C % 8);  // space
    const auto in = decode(d, report);
    CHECK_EQ(in.keyboard.modifiers, 0x01);
    CHECK(in.keyboard.contains(0x04));
    CHECK(in.keyboard.contains(0x2C));
}

TEST(nkro_bitmap_more_than_six_keys_is_rollover) {
    const uint8_t desc[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x15, 0x00, 0x25, 0x01,
        0x75, 0x01, 0x19, 0x00, 0x29, 0x3F, 0x95, 0x40, 0x81, 0x02, 0xC0,
    };
    HidDescriptor d;
    CHECK(d.parse(desc, sizeof(desc)));
    std::vector<uint8_t> report(8, 0);
    report[0] = 0xF0;  // usages 4..7
    report[1] = 0x0F;  // usages 8..11
    const auto in = decode(d, report);
    CHECK(in.keyboard_rollover);
}

TEST(mouse_with_report_id_and_16bit_axes) {
    const uint8_t desc[] = {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x85, 0x02, 0x09, 0x01, 0xA1, 0x00,
        0x05, 0x09, 0x19, 0x01, 0x29, 0x10, 0x15, 0x00, 0x25, 0x01, 0x95, 0x10, 0x75, 0x01, 0x81, 0x02,
        0x05, 0x01, 0x16, 0x01, 0xF8, 0x26, 0xFF, 0x07, 0x75, 0x0C, 0x95, 0x02, 0x09, 0x30, 0x09, 0x31, 0x81, 0x06,
        0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x01, 0x09, 0x38, 0x81, 0x06,
        0x05, 0x0C, 0x0A, 0x38, 0x02, 0x95, 0x01, 0x81, 0x06,
        0xC0, 0xC0,
    };
    HidDescriptor d;
    CHECK(d.parse(desc, sizeof(desc)));
    CHECK(d.has_mouse());
    CHECK(!d.has_consumer());
    // buttons: left + button 4; X = -5 (12-bit), Y = +300; wheel -1; pan +2
    const int x = -5 & 0xFFF;
    const int y = 300;
    std::vector<uint8_t> report = {
        0x02,
        0x09, 0x00,
        static_cast<uint8_t>(x & 0xFF),
        static_cast<uint8_t>(((x >> 8) & 0x0F) | ((y & 0x0F) << 4)),
        static_cast<uint8_t>(y >> 4),
        0xFF,
        0x02,
    };
    const auto in = decode(d, report);
    CHECK(in.has_mouse);
    CHECK_EQ(in.mouse.buttons, 0x09);
    CHECK_EQ(in.mouse.x, -5);
    CHECK_EQ(in.mouse.y, 300);
    CHECK_EQ(in.mouse.wheel, -1);
    CHECK_EQ(in.mouse.pan, 2);
}

TEST(unknown_report_id_is_rejected) {
    HidDescriptor d;
    CHECK(d.parse(ble_hid::kReportMap, ble_hid::kReportMapSize));
    DecodedInput out;
    const uint8_t report[] = {0x09, 0, 0};
    CHECK(!d.decode_input(report, sizeof(report), &out));
}

TEST(consumer_array_and_bitmap) {
    const uint8_t desc[] = {
        0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x03,
        0x15, 0x00, 0x26, 0xFF, 0x03, 0x19, 0x00, 0x2A, 0xFF, 0x03, 0x75, 0x10, 0x95, 0x01, 0x81, 0x00,
        0xC0,
        0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x05,
        0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x09, 0xE9, 0x09, 0xEA, 0x09, 0xE2, 0x81, 0x02,
        0x95, 0x05, 0x81, 0x01,
        0xC0,
    };
    HidDescriptor d;
    CHECK(d.parse(desc, sizeof(desc)));
    CHECK(d.has_consumer());
    auto in = decode(d, {0x03, 0xCD, 0x00});
    CHECK(in.has_consumer);
    CHECK_EQ(in.consumer, 0x00CD);
    in = decode(d, {0x05, 0x02});
    CHECK_EQ(in.consumer, 0x00EA);
    in = decode(d, {0x05, 0x00});
    CHECK(in.has_consumer);
    CHECK_EQ(in.consumer, 0);
}

TEST(led_output_honours_report_id_and_bit_positions) {
    const uint8_t desc[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x85, 0x01,
        0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02,
        0x05, 0x08, 0x09, 0x02, 0x09, 0x01, 0x95, 0x02, 0x91, 0x02,  // Caps at bit 0, Num at bit 1
        0x95, 0x06, 0x91, 0x01,
        0xC0,
    };
    HidDescriptor d;
    CHECK(d.parse(desc, sizeof(desc)));
    CHECK(d.has_led_output());
    CHECK_EQ(d.led_report_id(), 1);
    uint8_t out[4] = {};
    CHECK_EQ(d.build_led_output(led::kCapsLock, out, sizeof(out)), 1u);
    CHECK_EQ(out[0], 0x01);
    CHECK_EQ(d.build_led_output(led::kNumLock | led::kCapsLock, out, sizeof(out)), 1u);
    CHECK_EQ(out[0], 0x03);
}

TEST(logical_max_written_as_negative_byte) {
    // "25 FF" with an 8-bit field: meant 255.
    const uint8_t desc[] = {
        0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x15, 0x00, 0x25, 0xFF,
        0x19, 0x00, 0x29, 0xFF, 0x75, 0x08, 0x95, 0x06, 0x81, 0x00, 0xC0,
    };
    HidDescriptor d;
    CHECK(d.parse(desc, sizeof(desc)));
    const auto in = decode(d, {0x90, 0x04, 0, 0, 0, 0});
    CHECK(in.keyboard.contains(0x90));
    CHECK(in.keyboard.contains(0x04));
}

TEST(absolute_pointer_is_ignored) {
    const uint8_t desc[] = {
        0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31,
        0x15, 0x00, 0x26, 0xFF, 0x7F, 0x75, 0x10, 0x95, 0x02, 0x81, 0x02, 0xC0,
    };
    HidDescriptor d;
    CHECK(d.parse(desc, sizeof(desc)));
    const auto in = decode(d, {0x10, 0x00, 0x20, 0x00});
    CHECK_EQ(in.mouse.x, 0);
    CHECK_EQ(in.mouse.y, 0);
}

TEST(truncated_descriptor_fails_cleanly) {
    const uint8_t desc[] = {0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x26, 0xFF};
    HidDescriptor d;
    CHECK(!d.parse(desc, sizeof(desc)));
    CHECK(d.fields().empty());
}
