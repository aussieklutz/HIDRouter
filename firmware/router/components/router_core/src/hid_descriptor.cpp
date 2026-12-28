#include "router_core/hid_descriptor.hpp"

#include <algorithm>

namespace router {

namespace {

struct GlobalState {
    uint16_t usage_page = 0;
    int32_t logical_min = 0;
    int32_t logical_max = 0;
    uint8_t report_size = 0;
    uint8_t report_id = 0;
    uint16_t report_count = 0;
};

struct LocalState {
    std::vector<uint16_t> usages;
    uint32_t usage_min = 0;
    uint32_t usage_max = 0;
    bool has_range = false;
    uint16_t page_override = 0;
};

uint32_t read_unsigned(const uint8_t* data, uint8_t size) {
    uint32_t value = 0;
    for (uint8_t i = 0; i < size; ++i) {
        value |= static_cast<uint32_t>(data[i]) << (8 * i);
    }
    return value;
}

int32_t read_signed(const uint8_t* data, uint8_t size) {
    const uint32_t raw = read_unsigned(data, size);
    switch (size) {
        case 1:
            return static_cast<int8_t>(raw);
        case 2:
            return static_cast<int16_t>(raw);
        case 4:
            return static_cast<int32_t>(raw);
        default:
            return 0;
    }
}

uint32_t extract_bits(const uint8_t* data, size_t length, uint32_t bit_offset, uint8_t bit_size) {
    uint32_t value = 0;
    for (uint8_t i = 0; i < bit_size && i < 32; ++i) {
        const uint32_t bit = bit_offset + i;
        const size_t byte = bit / 8;
        if (byte >= length) {
            break;
        }
        if ((data[byte] >> (bit % 8)) & 1u) {
            value |= 1u << i;
        }
    }
    return value;
}

int32_t to_value(uint32_t raw, const HidField& field) {
    if (field.logical_min < 0 && field.bit_size > 0 && field.bit_size < 32) {
        const uint32_t sign = 1u << (field.bit_size - 1);
        if (raw & sign) {
            return static_cast<int32_t>(raw | ~((sign << 1) - 1));
        }
    }
    return static_cast<int32_t>(raw);
}

void add_key(DecodedInput* out, uint8_t key, int* key_count) {
    if (key == 0 || out->keyboard.contains(key)) {
        return;
    }
    if (*key_count >= kMaxKeys) {
        out->keyboard_rollover = true;
        return;
    }
    out->keyboard.keys[static_cast<size_t>(*key_count)] = key;
    ++*key_count;
}

void apply_keyboard_usage(DecodedInput* out, uint16_t usage, bool pressed, int* key_count) {
    out->has_keyboard = true;
    if (!pressed || usage == 0) {
        return;
    }
    if (usage >= usage::kLeftControl && usage <= usage::kRightGui) {
        out->keyboard.modifiers |= static_cast<uint8_t>(1u << (usage - usage::kLeftControl));
        return;
    }
    if (usage >= 0x01 && usage <= 0x03) {
        // ErrorRollOver / POSTFail / ErrorUndefined: the report carries no usable state.
        out->keyboard_rollover = true;
        return;
    }
    if (usage <= 0xFF) {
        add_key(out, static_cast<uint8_t>(usage), key_count);
    }
}

}  // namespace

const uint8_t kBootKeyboardDescriptor[] = {
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00,
    0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01,
    0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01,
    0x75, 0x03, 0x91, 0x01, 0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x05,
    0x07, 0x19, 0x00, 0x2A, 0xFF, 0x00, 0x81, 0x00, 0xC0,
};
const size_t kBootKeyboardDescriptorSize = sizeof(kBootKeyboardDescriptor);

const uint8_t kBootMouseDescriptor[] = {
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01,
    0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01,
    0x75, 0x05, 0x81, 0x01, 0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F,
    0x75, 0x08, 0x95, 0x02, 0x81, 0x06, 0xC0, 0xC0,
};
const size_t kBootMouseDescriptorSize = sizeof(kBootMouseDescriptor);

uint16_t HidField::usage_for_element(uint16_t index) const {
    if (!usages.empty()) {
        return usages[std::min<size_t>(index, usages.size() - 1)];
    }
    const uint32_t usage = static_cast<uint32_t>(usage_min) + index;
    return static_cast<uint16_t>(std::min<uint32_t>(usage, usage_max));
}

HidReportInfo& HidDescriptor::report_info(uint8_t report_id) {
    for (auto& info : reports_) {
        if (info.report_id == report_id) {
            return info;
        }
    }
    reports_.push_back(HidReportInfo{report_id, 0, 0});
    return reports_.back();
}

bool HidDescriptor::parse(const uint8_t* data, size_t length) {
    fields_.clear();
    reports_.clear();
    uses_report_ids_ = false;
    led_report_found_ = false;
    led_report_id_ = 0;

    GlobalState global;
    std::vector<GlobalState> global_stack;
    LocalState local;

    size_t pos = 0;
    while (pos < length) {
        const uint8_t prefix = data[pos];
        if (prefix == 0xFE) {
            // Long item: skip it entirely.
            if (pos + 2 >= length) {
                break;
            }
            pos += 3 + data[pos + 1];
            continue;
        }
        static constexpr uint8_t kSizes[4] = {0, 1, 2, 4};
        const uint8_t size = kSizes[prefix & 0x03];
        const uint8_t type = (prefix >> 2) & 0x03;
        const uint8_t tag = prefix >> 4;
        if (pos + 1 + size > length) {
            fields_.clear();
            reports_.clear();
            return false;
        }
        const uint8_t* item = data + pos + 1;
        const uint32_t uvalue = read_unsigned(item, size);
        pos += 1 + size;

        if (type == 1) {  // global
            switch (tag) {
                case 0x0:
                    global.usage_page = static_cast<uint16_t>(uvalue);
                    break;
                case 0x1:
                    global.logical_min = read_signed(item, size);
                    break;
                case 0x2:
                    global.logical_max = read_signed(item, size);
                    break;
                case 0x7:
                    global.report_size = static_cast<uint8_t>(uvalue);
                    break;
                case 0x8:
                    global.report_id = static_cast<uint8_t>(uvalue);
                    uses_report_ids_ = true;
                    break;
                case 0x9:
                    global.report_count = static_cast<uint16_t>(uvalue);
                    break;
                case 0xA:
                    global_stack.push_back(global);
                    break;
                case 0xB:
                    if (!global_stack.empty()) {
                        global = global_stack.back();
                        global_stack.pop_back();
                    }
                    break;
                default:
                    break;
            }
            continue;
        }

        if (type == 2) {  // local
            if (size == 4) {
                local.page_override = static_cast<uint16_t>(uvalue >> 16);
            }
            switch (tag) {
                case 0x0:
                    local.usages.push_back(static_cast<uint16_t>(uvalue & 0xFFFF));
                    break;
                case 0x1:
                    local.usage_min = uvalue & 0xFFFF;
                    local.has_range = true;
                    break;
                case 0x2:
                    local.usage_max = uvalue & 0xFFFF;
                    local.has_range = true;
                    break;
                default:
                    break;
            }
            continue;
        }

        if (type == 0) {  // main
            if (tag == 0x8 || tag == 0x9) {
                HidField field;
                field.kind = tag == 0x8 ? HidField::Kind::kInput : HidField::Kind::kOutput;
                field.report_id = global.report_id;
                field.usage_page = local.page_override != 0 ? local.page_override : global.usage_page;
                field.bit_size = global.report_size;
                field.count = global.report_count;
                field.logical_min = global.logical_min;
                field.logical_max = global.logical_max;
                // Common descriptor bug: "25 FF" meant 255, not -1.
                if (global.logical_max < global.logical_min && global.logical_min >= 0) {
                    const uint32_t mask = global.report_size >= 32 ? 0xFFFFFFFFu : ((1u << global.report_size) - 1u);
                    field.logical_max = static_cast<int32_t>(static_cast<uint32_t>(global.logical_max) & mask);
                }
                field.is_constant = (uvalue & 0x01) != 0;
                field.is_array = (uvalue & 0x02) == 0;
                field.is_relative = (uvalue & 0x04) != 0;
                if (local.has_range) {
                    field.usage_min = static_cast<uint16_t>(local.usage_min);
                    field.usage_max = static_cast<uint16_t>(local.usage_max);
                } else {
                    field.usages = local.usages;
                }

                HidReportInfo& info = report_info(global.report_id);
                const uint32_t total_bits = static_cast<uint32_t>(field.bit_size) * field.count;
                if (field.kind == HidField::Kind::kInput) {
                    field.bit_offset = info.input_bits;
                    info.input_bits += total_bits;
                } else {
                    field.bit_offset = info.output_bits;
                    info.output_bits += total_bits;
                    if (field.usage_page == page::kLed && !field.is_constant && !led_report_found_) {
                        led_report_found_ = true;
                        led_report_id_ = field.report_id;
                    }
                }
                fields_.push_back(std::move(field));
            }
            // Feature, Collection and End Collection carry nothing we route.
            local = LocalState{};
            continue;
        }
    }
    return true;
}

bool HidDescriptor::has_keyboard() const {
    for (const auto& f : fields_) {
        if (f.kind == HidField::Kind::kInput && !f.is_constant && f.usage_page == page::kKeyboard) {
            return true;
        }
    }
    return false;
}

bool HidDescriptor::has_mouse() const {
    for (const auto& f : fields_) {
        if (f.kind != HidField::Kind::kInput || f.is_constant) {
            continue;
        }
        if (f.usage_page == page::kButton) {
            return true;
        }
        if (f.usage_page == page::kGenericDesktop) {
            for (uint16_t i = 0; i < f.count; ++i) {
                const uint16_t u = f.usage_for_element(i);
                if (u == 0x30 || u == 0x31) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool HidDescriptor::has_consumer() const {
    for (const auto& f : fields_) {
        if (f.kind == HidField::Kind::kInput && !f.is_constant && f.usage_page == page::kConsumer &&
            !(f.usages.size() == 1 && f.usages[0] == 0x0238)) {
            return true;
        }
    }
    return false;
}

size_t HidDescriptor::input_size(uint8_t report_id) const {
    for (const auto& info : reports_) {
        if (info.report_id == report_id) {
            return (info.input_bits + 7) / 8;
        }
    }
    return 0;
}

bool HidDescriptor::decode_input(const uint8_t* data, size_t length, DecodedInput* out) const {
    *out = DecodedInput{};
    if (data == nullptr || length == 0) {
        return false;
    }
    uint8_t report_id = 0;
    if (uses_report_ids_) {
        report_id = data[0];
        ++data;
        --length;
    }

    bool known = false;
    int key_count = 0;
    for (const auto& field : fields_) {
        if (field.kind != HidField::Kind::kInput || field.report_id != report_id) {
            continue;
        }
        known = true;
        if (field.is_constant || field.bit_size == 0) {
            continue;
        }
        for (uint16_t i = 0; i < field.count; ++i) {
            const uint32_t bit = field.bit_offset + static_cast<uint32_t>(i) * field.bit_size;
            if (bit + field.bit_size > length * 8) {
                break;
            }
            const int32_t value = to_value(extract_bits(data, length, bit, field.bit_size), field);

            uint16_t usage = 0;
            if (field.is_array) {
                if (value < field.logical_min || value > field.logical_max) {
                    continue;  // null / out of range = no usage in this slot
                }
                const uint32_t index = static_cast<uint32_t>(value - field.logical_min);
                if (!field.usages.empty()) {
                    usage = index < field.usages.size() ? field.usages[index] : 0;
                } else {
                    usage = static_cast<uint16_t>(field.usage_min + index);
                }
            } else {
                usage = field.usage_for_element(i);
            }

            switch (field.usage_page) {
                case page::kKeyboard:
                    apply_keyboard_usage(out, usage, field.is_array ? true : value != 0, &key_count);
                    break;
                case page::kButton:
                    out->has_mouse = true;
                    if (!field.is_array && value != 0 && usage >= 1 && usage <= 5) {
                        out->mouse.buttons |= static_cast<uint8_t>(1u << (usage - 1));
                    }
                    break;
                case page::kGenericDesktop: {
                    const bool relative = field.is_relative || field.logical_min < 0;
                    if (field.is_array || !relative) {
                        break;
                    }
                    if (usage == 0x30) {
                        out->has_mouse = true;
                        out->mouse.x = value;
                    } else if (usage == 0x31) {
                        out->has_mouse = true;
                        out->mouse.y = value;
                    } else if (usage == 0x38) {
                        out->has_mouse = true;
                        out->mouse.wheel = value;
                    }
                    break;
                }
                case page::kConsumer:
                    if (usage == 0x0238 && !field.is_array) {
                        out->has_mouse = true;
                        out->mouse.pan = value;
                        break;
                    }
                    out->has_consumer = true;
                    if (field.is_array) {
                        if (usage != 0 && out->consumer == 0) {
                            out->consumer = usage;
                        }
                    } else if (value != 0 && out->consumer == 0) {
                        out->consumer = usage;
                    }
                    break;
                default:
                    break;
            }
        }
    }
    return known;
}

size_t HidDescriptor::build_led_output(uint8_t boot_leds, uint8_t* out, size_t capacity) const {
    if (!led_report_found_) {
        return 0;
    }
    size_t size = 0;
    for (const auto& info : reports_) {
        if (info.report_id == led_report_id_) {
            size = (info.output_bits + 7) / 8;
        }
    }
    if (size == 0 || size > capacity) {
        return 0;
    }
    std::fill(out, out + size, 0);
    for (const auto& field : fields_) {
        if (field.kind != HidField::Kind::kOutput || field.report_id != led_report_id_ ||
            field.usage_page != page::kLed || field.is_constant || field.is_array) {
            continue;
        }
        for (uint16_t i = 0; i < field.count; ++i) {
            const uint16_t usage = field.usage_for_element(i);
            if (usage < 1 || usage > 5 || !(boot_leds & (1u << (usage - 1)))) {
                continue;
            }
            const uint32_t bit = field.bit_offset + static_cast<uint32_t>(i) * field.bit_size;
            out[bit / 8] |= static_cast<uint8_t>(1u << (bit % 8));
        }
    }
    return size;
}

}  // namespace router
