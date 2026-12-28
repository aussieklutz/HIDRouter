//! HID report-descriptor parsing and decoding (port of
//! `router_core/hid_descriptor.{hpp,cpp}`).

use alloc::vec::Vec;

use crate::hid::{page, usage, DecodedInput};
use crate::MAX_KEYS;

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub enum HidFieldKind {
    #[default]
    Input,
    Output,
}

/// One main item (Input or Output) from a HID report descriptor.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct HidField {
    pub kind: HidFieldKind,
    pub report_id: u8,
    pub usage_page: u16,
    /// Element i's usage is `usages[min(i, size-1)]` when non-empty, otherwise
    /// `usage_min + i` (clamped to `usage_max`).
    pub usages: Vec<u16>,
    pub usage_min: u16,
    pub usage_max: u16,
    /// Offset inside the payload, after any report-ID byte.
    pub bit_offset: u32,
    pub bit_size: u8,
    pub count: u16,
    pub logical_min: i32,
    pub logical_max: i32,
    pub is_constant: bool,
    pub is_array: bool,
    pub is_relative: bool,
}

impl HidField {
    pub fn usage_for_element(&self, index: u16) -> u16 {
        if !self.usages.is_empty() {
            let i = (index as usize).min(self.usages.len() - 1);
            return self.usages[i];
        }
        let usage = self.usage_min as u32 + index as u32;
        usage.min(self.usage_max as u32) as u16
    }
}

#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct HidReportInfo {
    pub report_id: u8,
    pub input_bits: u32,
    pub output_bits: u32,
}

#[derive(Clone, Debug, Default)]
pub struct HidDescriptor {
    fields: Vec<HidField>,
    reports: Vec<HidReportInfo>,
    uses_report_ids: bool,
    led_report_found: bool,
    led_report_id: u8,
}

#[derive(Clone, Copy, Debug)]
struct GlobalState {
    usage_page: u16,
    logical_min: i32,
    logical_max: i32,
    report_size: u8,
    report_id: u8,
    report_count: u16,
}

impl Default for GlobalState {
    fn default() -> Self {
        Self {
            usage_page: 0,
            logical_min: 0,
            logical_max: 0,
            report_size: 0,
            report_id: 0,
            report_count: 0,
        }
    }
}

#[derive(Clone, Debug, Default)]
struct LocalState {
    usages: Vec<u16>,
    usage_min: u32,
    usage_max: u32,
    has_range: bool,
    page_override: u16,
}

fn read_unsigned(data: &[u8], size: u8) -> u32 {
    let mut value = 0u32;
    for i in 0..size as usize {
        value |= (data[i] as u32) << (8 * i);
    }
    value
}

fn read_signed(data: &[u8], size: u8) -> i32 {
    let raw = read_unsigned(data, size);
    match size {
        1 => raw as u8 as i8 as i32,
        2 => raw as u16 as i16 as i32,
        4 => raw as i32,
        _ => 0,
    }
}

fn extract_bits(data: &[u8], bit_offset: u32, bit_size: u8) -> u32 {
    let mut value = 0u32;
    for i in 0..bit_size.min(32) {
        let bit = bit_offset + i as u32;
        let byte = (bit / 8) as usize;
        if byte >= data.len() {
            break;
        }
        if (data[byte] >> (bit % 8)) & 1 != 0 {
            value |= 1u32 << i;
        }
    }
    value
}

fn to_value(raw: u32, field: &HidField) -> i32 {
    if field.logical_min < 0 && field.bit_size > 0 && field.bit_size < 32 {
        let sign = 1u32 << (field.bit_size - 1);
        if raw & sign != 0 {
            return (raw | !((sign << 1) - 1)) as i32;
        }
    }
    raw as i32
}

fn add_key(out: &mut DecodedInput, key: u8, key_count: &mut usize) {
    if key == 0 || out.keyboard.contains(key) {
        return;
    }
    if *key_count >= MAX_KEYS {
        out.keyboard_rollover = true;
        return;
    }
    out.keyboard.keys[*key_count] = key;
    *key_count += 1;
}

fn apply_keyboard_usage(out: &mut DecodedInput, usage: u16, pressed: bool, key_count: &mut usize) {
    out.has_keyboard = true;
    if !pressed || usage == 0 {
        return;
    }
    if (usage::LEFT_CONTROL as u16..=usage::RIGHT_GUI as u16).contains(&usage) {
        out.keyboard.modifiers |= 1u8 << (usage - usage::LEFT_CONTROL as u16);
        return;
    }
    if (0x01..=0x03).contains(&usage) {
        // ErrorRollOver / POSTFail / ErrorUndefined: no usable state.
        out.keyboard_rollover = true;
        return;
    }
    if usage <= 0xFF {
        add_key(out, usage as u8, key_count);
    }
}

impl HidDescriptor {
    pub fn fields(&self) -> &[HidField] {
        &self.fields
    }

    pub fn reports(&self) -> &[HidReportInfo] {
        &self.reports
    }

    pub fn uses_report_ids(&self) -> bool {
        self.uses_report_ids
    }

    pub fn has_led_output(&self) -> bool {
        self.led_report_found
    }

    pub fn led_report_id(&self) -> u8 {
        self.led_report_id
    }

    fn report_info(&mut self, report_id: u8) -> usize {
        if let Some(i) = self.reports.iter().position(|r| r.report_id == report_id) {
            return i;
        }
        self.reports.push(HidReportInfo {
            report_id,
            ..Default::default()
        });
        self.reports.len() - 1
    }

    /// Parses a report descriptor. Returns false on malformed input; the object
    /// is then empty.
    pub fn parse(&mut self, data: &[u8]) -> bool {
        self.fields.clear();
        self.reports.clear();
        self.uses_report_ids = false;
        self.led_report_found = false;
        self.led_report_id = 0;

        let mut global = GlobalState::default();
        let mut global_stack: Vec<GlobalState> = Vec::new();
        let mut local = LocalState::default();

        let length = data.len();
        let mut pos = 0usize;
        while pos < length {
            let prefix = data[pos];
            if prefix == 0xFE {
                // Long item: skip it entirely.
                if pos + 2 >= length {
                    break;
                }
                pos += 3 + data[pos + 1] as usize;
                continue;
            }
            const SIZES: [u8; 4] = [0, 1, 2, 4];
            let size = SIZES[(prefix & 0x03) as usize];
            let typ = (prefix >> 2) & 0x03;
            let tag = prefix >> 4;
            if pos + 1 + size as usize > length {
                self.fields.clear();
                self.reports.clear();
                return false;
            }
            let item = &data[pos + 1..pos + 1 + size as usize];
            let uvalue = read_unsigned(item, size);
            pos += 1 + size as usize;

            if typ == 1 {
                // global
                match tag {
                    0x0 => global.usage_page = uvalue as u16,
                    0x1 => global.logical_min = read_signed(item, size),
                    0x2 => global.logical_max = read_signed(item, size),
                    0x7 => global.report_size = uvalue as u8,
                    0x8 => {
                        global.report_id = uvalue as u8;
                        self.uses_report_ids = true;
                    }
                    0x9 => global.report_count = uvalue as u16,
                    0xA => global_stack.push(global),
                    0xB => {
                        if let Some(g) = global_stack.pop() {
                            global = g;
                        }
                    }
                    _ => {}
                }
                continue;
            }

            if typ == 2 {
                // local
                if size == 4 {
                    local.page_override = (uvalue >> 16) as u16;
                }
                match tag {
                    0x0 => local.usages.push((uvalue & 0xFFFF) as u16),
                    0x1 => {
                        local.usage_min = uvalue & 0xFFFF;
                        local.has_range = true;
                    }
                    0x2 => {
                        local.usage_max = uvalue & 0xFFFF;
                        local.has_range = true;
                    }
                    _ => {}
                }
                continue;
            }

            if typ == 0 {
                // main
                if tag == 0x8 || tag == 0x9 {
                    let mut field = HidField {
                        kind: if tag == 0x8 {
                            HidFieldKind::Input
                        } else {
                            HidFieldKind::Output
                        },
                        report_id: global.report_id,
                        usage_page: if local.page_override != 0 {
                            local.page_override
                        } else {
                            global.usage_page
                        },
                        bit_size: global.report_size,
                        count: global.report_count,
                        logical_min: global.logical_min,
                        logical_max: global.logical_max,
                        is_constant: uvalue & 0x01 != 0,
                        is_array: uvalue & 0x02 == 0,
                        is_relative: uvalue & 0x04 != 0,
                        ..Default::default()
                    };
                    // Common descriptor bug: "25 FF" meant 255, not -1.
                    if global.logical_max < global.logical_min && global.logical_min >= 0 {
                        let mask = if global.report_size >= 32 {
                            0xFFFF_FFFFu32
                        } else {
                            (1u32 << global.report_size) - 1
                        };
                        field.logical_max = ((global.logical_max as u32) & mask) as i32;
                    }
                    if local.has_range {
                        field.usage_min = local.usage_min as u16;
                        field.usage_max = local.usage_max as u16;
                    } else {
                        field.usages = local.usages.clone();
                    }

                    let info_index = self.report_info(global.report_id);
                    let total_bits = field.bit_size as u32 * field.count as u32;
                    if field.kind == HidFieldKind::Input {
                        field.bit_offset = self.reports[info_index].input_bits;
                        self.reports[info_index].input_bits += total_bits;
                    } else {
                        field.bit_offset = self.reports[info_index].output_bits;
                        self.reports[info_index].output_bits += total_bits;
                        if field.usage_page == page::LED && !field.is_constant && !self.led_report_found {
                            self.led_report_found = true;
                            self.led_report_id = field.report_id;
                        }
                    }
                    self.fields.push(field);
                }
                // Feature, Collection and End Collection carry nothing we route.
                local = LocalState::default();
                continue;
            }
        }
        true
    }

    pub fn has_keyboard(&self) -> bool {
        self.fields.iter().any(|f| {
            f.kind == HidFieldKind::Input && !f.is_constant && f.usage_page == page::KEYBOARD
        })
    }

    pub fn has_mouse(&self) -> bool {
        for f in self.fields.iter() {
            if f.kind != HidFieldKind::Input || f.is_constant {
                continue;
            }
            if f.usage_page == page::BUTTON {
                return true;
            }
            if f.usage_page == page::GENERIC_DESKTOP {
                for i in 0..f.count {
                    let u = f.usage_for_element(i);
                    if u == 0x30 || u == 0x31 {
                        return true;
                    }
                }
            }
        }
        false
    }

    pub fn has_consumer(&self) -> bool {
        self.fields.iter().any(|f| {
            f.kind == HidFieldKind::Input
                && !f.is_constant
                && f.usage_page == page::CONSUMER
                && !(f.usages.len() == 1 && f.usages[0] == 0x0238)
        })
    }

    /// Payload size of the input report with this ID, in bytes (excluding the
    /// ID byte).
    pub fn input_size(&self, report_id: u8) -> usize {
        for info in self.reports.iter() {
            if info.report_id == report_id {
                return ((info.input_bits + 7) / 8) as usize;
            }
        }
        0
    }

    /// Decodes one raw input report as received from the device (including the
    /// report-ID byte when the descriptor declares report IDs).
    pub fn decode_input(&self, data: &[u8]) -> Option<DecodedInput> {
        if data.is_empty() {
            return None;
        }
        let mut report_id = 0u8;
        let mut payload = data;
        if self.uses_report_ids {
            report_id = data[0];
            payload = &data[1..];
        }

        let mut out = DecodedInput::default();
        let mut known = false;
        let mut key_count = 0usize;
        for field in self.fields.iter() {
            if field.kind != HidFieldKind::Input || field.report_id != report_id {
                continue;
            }
            known = true;
            if field.is_constant || field.bit_size == 0 {
                continue;
            }
            for i in 0..field.count {
                let bit = field.bit_offset + i as u32 * field.bit_size as u32;
                if bit + field.bit_size as u32 > payload.len() as u32 * 8 {
                    break;
                }
                let value = to_value(extract_bits(payload, bit, field.bit_size), field);

                let usage = if field.is_array {
                    if value < field.logical_min || value > field.logical_max {
                        continue; // null / out of range = no usage in this slot
                    }
                    let index = (value - field.logical_min) as u32;
                    if !field.usages.is_empty() {
                        field.usages.get(index as usize).copied().unwrap_or(0)
                    } else {
                        (field.usage_min as u32 + index) as u16
                    }
                } else {
                    field.usage_for_element(i)
                };

                match field.usage_page {
                    page::KEYBOARD => {
                        let pressed = if field.is_array { true } else { value != 0 };
                        apply_keyboard_usage(&mut out, usage, pressed, &mut key_count);
                    }
                    page::BUTTON => {
                        out.has_mouse = true;
                        if !field.is_array && value != 0 && (1..=5).contains(&usage) {
                            out.mouse.buttons |= 1u8 << (usage - 1);
                        }
                    }
                    page::GENERIC_DESKTOP => {
                        let relative = field.is_relative || field.logical_min < 0;
                        if field.is_array || !relative {
                            continue;
                        }
                        if usage == 0x30 {
                            out.has_mouse = true;
                            out.mouse.x = value;
                        } else if usage == 0x31 {
                            out.has_mouse = true;
                            out.mouse.y = value;
                        } else if usage == 0x38 {
                            out.has_mouse = true;
                            out.mouse.wheel = value;
                        }
                    }
                    page::CONSUMER => {
                        if usage == 0x0238 && !field.is_array {
                            out.has_mouse = true;
                            out.mouse.pan = value;
                            continue;
                        }
                        out.has_consumer = true;
                        if field.is_array {
                            if usage != 0 && out.consumer == 0 {
                                out.consumer = usage;
                            }
                        } else if value != 0 && out.consumer == 0 {
                            out.consumer = usage;
                        }
                    }
                    _ => {}
                }
            }
        }
        if known {
            Some(out)
        } else {
            None
        }
    }

    /// Builds the LED output report payload (without the report-ID byte) for the
    /// given boot-style LED bits. Returns the payload size.
    pub fn build_led_output(&self, boot_leds: u8, out: &mut [u8]) -> usize {
        if !self.led_report_found {
            return 0;
        }
        let mut size = 0usize;
        for info in self.reports.iter() {
            if info.report_id == self.led_report_id {
                size = ((info.output_bits + 7) / 8) as usize;
            }
        }
        if size == 0 || size > out.len() {
            return 0;
        }
        for b in out[..size].iter_mut() {
            *b = 0;
        }
        for field in self.fields.iter() {
            if field.kind != HidFieldKind::Output
                || field.report_id != self.led_report_id
                || field.usage_page != page::LED
                || field.is_constant
                || field.is_array
            {
                continue;
            }
            for i in 0..field.count {
                let usage = field.usage_for_element(i);
                if !(1..=5).contains(&usage) || (boot_leds & (1u8 << (usage - 1))) == 0 {
                    continue;
                }
                let bit = field.bit_offset + i as u32 * field.bit_size as u32;
                out[(bit / 8) as usize] |= 1u8 << (bit % 8);
            }
        }
        size
    }
}

/// Standard boot-protocol keyboard descriptor (HID 1.11 Appendix B).
pub const BOOT_KEYBOARD_DESCRIPTOR: [u8; 65] = [
    0x05, 0x01, 0x09, 0x06, 0xA1, 0x01, 0x05, 0x07, 0x19, 0xE0, 0x29, 0xE7, 0x15, 0x00, 0x25, 0x01,
    0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01,
    0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02, 0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06,
    0x75, 0x08, 0x15, 0x00, 0x26, 0xFF, 0x00, 0x05, 0x07, 0x19, 0x00, 0x2A, 0xFF, 0x00, 0x81, 0x00,
    0xC0,
];

/// Standard boot-protocol mouse descriptor.
pub const BOOT_MOUSE_DESCRIPTOR: [u8; 50] = [
    0x05, 0x01, 0x09, 0x02, 0xA1, 0x01, 0x09, 0x01, 0xA1, 0x00, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03,
    0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01, 0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01,
    0x05, 0x01, 0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7F, 0x75, 0x08, 0x95, 0x02, 0x81, 0x06,
    0xC0, 0xC0,
];
