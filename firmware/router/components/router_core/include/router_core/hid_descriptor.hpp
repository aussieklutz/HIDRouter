#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "router_core/hid_types.hpp"

namespace router {

// One main item (Input or Output) from a HID report descriptor.
struct HidField {
    enum class Kind : uint8_t { kInput, kOutput };

    Kind kind = Kind::kInput;
    uint8_t report_id = 0;
    uint16_t usage_page = 0;
    // Element i's usage is usages[min(i, size-1)] when usages is non-empty,
    // otherwise usage_min + i (clamped to usage_max).
    std::vector<uint16_t> usages;
    uint16_t usage_min = 0;
    uint16_t usage_max = 0;
    uint32_t bit_offset = 0;  // offset inside the payload, after any report-ID byte
    uint8_t bit_size = 0;
    uint16_t count = 0;
    int32_t logical_min = 0;
    int32_t logical_max = 0;
    bool is_constant = false;
    bool is_array = false;
    bool is_relative = false;

    uint16_t usage_for_element(uint16_t index) const;
};

struct HidReportInfo {
    uint8_t report_id = 0;
    uint32_t input_bits = 0;
    uint32_t output_bits = 0;
};

class HidDescriptor {
public:
    // Parses a report descriptor. Returns false on malformed input; the object
    // is then empty.
    bool parse(const uint8_t* data, size_t length);

    const std::vector<HidField>& fields() const { return fields_; }
    const std::vector<HidReportInfo>& reports() const { return reports_; }
    bool uses_report_ids() const { return uses_report_ids_; }

    bool has_keyboard() const;
    bool has_mouse() const;
    bool has_consumer() const;

    // Payload size of the input report with this ID, in bytes (excluding the ID byte).
    size_t input_size(uint8_t report_id) const;

    // Decodes one raw input report as received from the device (including the
    // report-ID byte when the descriptor declares report IDs). Returns false if
    // the report ID is unknown.
    bool decode_input(const uint8_t* data, size_t length, DecodedInput* out) const;

    // Lock-LED output support.
    bool has_led_output() const { return led_report_found_; }
    uint8_t led_report_id() const { return led_report_id_; }
    // Builds the LED output report payload (without the report-ID byte) for the
    // given boot-style LED bits. Returns the payload size.
    size_t build_led_output(uint8_t boot_leds, uint8_t* out, size_t capacity) const;

private:
    HidReportInfo& report_info(uint8_t report_id);

    std::vector<HidField> fields_;
    std::vector<HidReportInfo> reports_;
    bool uses_report_ids_ = false;
    bool led_report_found_ = false;
    uint8_t led_report_id_ = 0;
};

// Standard boot-protocol descriptors (HID 1.11 Appendix B). Used when an
// interface is switched to boot protocol or its descriptor is unusable.
extern const uint8_t kBootKeyboardDescriptor[];
extern const size_t kBootKeyboardDescriptorSize;
extern const uint8_t kBootMouseDescriptor[];
extern const size_t kBootMouseDescriptorSize;

}  // namespace router
