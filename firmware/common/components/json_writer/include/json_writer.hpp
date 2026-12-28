#pragma once

#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <type_traits>

namespace router {

// Append-only JSON builder over a caller-owned buffer. On overflow the output
// is truncated and ok() turns false; callers still get a terminated string.
class JsonWriter {
public:
    JsonWriter(char* buffer, size_t capacity) : buf_(buffer), cap_(capacity) {
        if (cap_ > 0) {
            buf_[0] = '\0';
        }
    }

    const char* c_str() const { return buf_; }
    size_t size() const { return len_; }
    bool ok() const { return ok_; }

    JsonWriter& begin_object() {
        separator();
        put('{');
        first_ = true;
        return *this;
    }
    JsonWriter& end_object() {
        put('}');
        first_ = false;
        return *this;
    }
    JsonWriter& begin_array() {
        separator();
        put('[');
        first_ = true;
        return *this;
    }
    JsonWriter& end_array() {
        put(']');
        first_ = false;
        return *this;
    }

    JsonWriter& key(const char* name) {
        separator();
        string_body(name);
        put(':');
        first_ = true;  // the value follows without a comma
        return *this;
    }

    JsonWriter& str(const char* value) {
        separator();
        string_body(value == nullptr ? "" : value);
        return *this;
    }
    JsonWriter& num(int64_t value) {
        separator();
        printf_raw("%lld", static_cast<long long>(value));
        return *this;
    }
    JsonWriter& unum(uint64_t value) {
        separator();
        printf_raw("%llu", static_cast<unsigned long long>(value));
        return *this;
    }
    JsonWriter& boolean(bool value) {
        separator();
        append(value ? "true" : "false");
        return *this;
    }
    JsonWriter& null() {
        separator();
        append("null");
        return *this;
    }
    // Inserts pre-formatted JSON (an object, array or scalar).
    JsonWriter& raw(const char* json) {
        separator();
        append(json);
        return *this;
    }
    JsonWriter& hex(const uint8_t* data, size_t length) {
        separator();
        put('"');
        for (size_t i = 0; i < length; ++i) {
            printf_raw("%02x", data[i]);
        }
        put('"');
        return *this;
    }
    JsonWriter& address(const uint8_t addr[6]) {
        separator();
        // Bluetooth addresses are stored little-endian; print most significant first.
        printf_raw("\"%02x:%02x:%02x:%02x:%02x:%02x\"", addr[5], addr[4], addr[3], addr[2], addr[1], addr[0]);
        return *this;
    }
    // Wi-Fi/ESP-NOW MACs are stored in transmission order.
    JsonWriter& mac(const uint8_t addr[6]) {
        separator();
        printf_raw("\"%02x:%02x:%02x:%02x:%02x:%02x\"", addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
        return *this;
    }

    // Shorthands for "key": value. One template for every integer type: on
    // ESP-IDF int32_t is `long`, which would make fixed overloads ambiguous.
    JsonWriter& kv(const char* k, const char* v) { return key(k).str(v); }
    template <typename T, typename = std::enable_if_t<std::is_integral_v<T> && !std::is_same_v<T, bool>>>
    JsonWriter& kv(const char* k, T v) {
        if constexpr (std::is_signed_v<T>) {
            return key(k).num(static_cast<int64_t>(v));
        } else {
            return key(k).unum(static_cast<uint64_t>(v));
        }
    }
    JsonWriter& kv_bool(const char* k, bool v) { return key(k).boolean(v); }

private:
    void separator() {
        if (!first_) {
            put(',');
        }
        first_ = false;
    }
    void put(char c) {
        if (len_ + 1 < cap_) {
            buf_[len_++] = c;
            buf_[len_] = '\0';
        } else {
            ok_ = false;
        }
    }
    void append(const char* s) {
        while (*s != '\0') {
            put(*s++);
        }
    }
    void string_body(const char* s) {
        put('"');
        for (; *s != '\0'; ++s) {
            const unsigned char c = static_cast<unsigned char>(*s);
            if (c == '"' || c == '\\') {
                put('\\');
                put(static_cast<char>(c));
            } else if (c < 0x20) {
                printf_raw("\\u%04x", c);
            } else {
                put(static_cast<char>(c));
            }
        }
        put('"');
    }
    void printf_raw(const char* fmt, ...) {
        if (len_ + 1 >= cap_) {
            ok_ = false;
            return;
        }
        va_list args;
        va_start(args, fmt);
        const int n = std::vsnprintf(buf_ + len_, cap_ - len_, fmt, args);
        va_end(args);
        if (n < 0 || static_cast<size_t>(n) >= cap_ - len_) {
            ok_ = false;
            len_ = cap_ - 1;
            buf_[len_] = '\0';
            return;
        }
        len_ += static_cast<size_t>(n);
    }

    char* buf_;
    size_t cap_;
    size_t len_ = 0;
    bool first_ = true;
    bool ok_ = true;
};

}  // namespace router
