//! Append-only JSON builder over a caller-owned buffer (port of
//! `common/components/json_writer`).
//!
//! On overflow the output is truncated and [`JsonWriter::ok`] turns false;
//! callers still get a terminated string.

#[derive(Debug)]
pub struct JsonWriter<'a> {
    buf: &'a mut [u8],
    len: usize,
    first: bool,
    ok: bool,
}

impl<'a> JsonWriter<'a> {
    pub fn new(buf: &'a mut [u8]) -> Self {
        if !buf.is_empty() {
            buf[0] = 0;
        }
        Self {
            buf,
            len: 0,
            first: true,
            ok: true,
        }
    }

    pub fn as_str(&self) -> &str {
        // The writer only emits UTF-8 and escaped control characters. If the
        // buffer filled mid-codepoint, `ok()` is false; callers check it.
        core::str::from_utf8(&self.buf[..self.len]).unwrap_or("")
    }

    pub fn size(&self) -> usize {
        self.len
    }

    pub fn ok(&self) -> bool {
        self.ok
    }

    pub fn begin_object(&mut self) -> &mut Self {
        self.separator();
        self.put(b'{');
        self.first = true;
        self
    }

    pub fn end_object(&mut self) -> &mut Self {
        self.put(b'}');
        self.first = false;
        self
    }

    pub fn begin_array(&mut self) -> &mut Self {
        self.separator();
        self.put(b'[');
        self.first = true;
        self
    }

    pub fn end_array(&mut self) -> &mut Self {
        self.put(b']');
        self.first = false;
        self
    }

    pub fn key(&mut self, name: &str) -> &mut Self {
        self.separator();
        self.string_body(name);
        self.put(b':');
        self.first = true; // the value follows without a comma
        self
    }

    pub fn str(&mut self, value: &str) -> &mut Self {
        self.separator();
        self.string_body(value);
        self
    }

    pub fn num(&mut self, value: i64) -> &mut Self {
        self.separator();
        self.put_i64(value);
        self
    }

    pub fn unum(&mut self, value: u64) -> &mut Self {
        self.separator();
        self.put_u64(value);
        self
    }

    pub fn boolean(&mut self, value: bool) -> &mut Self {
        self.separator();
        self.append(if value { "true" } else { "false" });
        self
    }

    pub fn null(&mut self) -> &mut Self {
        self.separator();
        self.append("null");
        self
    }

    /// Inserts pre-formatted JSON (an object, array or scalar).
    pub fn raw(&mut self, json: &str) -> &mut Self {
        self.separator();
        self.append(json);
        self
    }

    pub fn hex(&mut self, data: &[u8]) -> &mut Self {
        self.separator();
        self.put(b'"');
        for &b in data {
            self.put_hex_nibble(b >> 4);
            self.put_hex_nibble(b & 0x0F);
        }
        self.put(b'"');
        self
    }

    /// Bluetooth addresses are stored little-endian; print most significant first.
    pub fn address(&mut self, addr: &[u8; 6]) -> &mut Self {
        self.separator();
        self.put(b'"');
        self.put_mac_bytes([addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]]);
        self.put(b'"');
        self
    }

    /// Wi-Fi/ESP-NOW MACs are stored in transmission order.
    pub fn mac(&mut self, addr: &[u8; 6]) -> &mut Self {
        self.separator();
        self.put(b'"');
        self.put_mac_bytes([addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]]);
        self.put(b'"');
        self
    }

    pub fn kv(&mut self, k: &str, v: &str) -> &mut Self {
        self.key(k).str(v)
    }

    pub fn kv_i(&mut self, k: &str, v: i64) -> &mut Self {
        self.key(k).num(v)
    }

    pub fn kv_u(&mut self, k: &str, v: u64) -> &mut Self {
        self.key(k).unum(v)
    }

    pub fn kv_bool(&mut self, k: &str, v: bool) -> &mut Self {
        self.key(k).boolean(v)
    }

    fn put_mac_bytes(&mut self, bytes: [u8; 6]) {
        for (i, b) in bytes.iter().enumerate() {
            if i > 0 {
                self.put(b':');
            }
            self.put_hex_nibble(b >> 4);
            self.put_hex_nibble(b & 0x0F);
        }
    }

    fn separator(&mut self) {
        if !self.first {
            self.put(b',');
        }
        self.first = false;
    }

    fn put(&mut self, c: u8) {
        if self.len + 1 < self.buf.len() {
            self.buf[self.len] = c;
            self.len += 1;
            self.buf[self.len] = 0;
        } else {
            self.ok = false;
        }
    }

    fn append(&mut self, s: &str) {
        for &b in s.as_bytes() {
            self.put(b);
        }
    }

    fn string_body(&mut self, s: &str) {
        self.put(b'"');
        for &c in s.as_bytes() {
            if c == b'"' || c == b'\\' {
                self.put(b'\\');
                self.put(c);
            } else if c < 0x20 {
                self.append("\\u00");
                self.put_hex_nibble(c >> 4);
                self.put_hex_nibble(c & 0x0F);
            } else {
                self.put(c);
            }
        }
        self.put(b'"');
    }

    fn put_hex_nibble(&mut self, n: u8) {
        let c = if n < 10 { b'0' + n } else { b'a' + n - 10 };
        self.put(c);
    }

    fn put_u64(&mut self, mut value: u64) {
        if value == 0 {
            self.put(b'0');
            return;
        }
        let mut tmp = [0u8; 20];
        let mut i = tmp.len();
        while value > 0 {
            i -= 1;
            tmp[i] = b'0' + (value % 10) as u8;
            value /= 10;
        }
        for &b in &tmp[i..] {
            self.put(b);
        }
    }

    fn put_i64(&mut self, value: i64) {
        if value < 0 {
            self.put(b'-');
            self.put_u64(value.unsigned_abs());
        } else {
            self.put_u64(value as u64);
        }
    }
}
