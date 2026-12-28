#include "slot_store.hpp"

#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "nvs.h"
#include "router.hpp"
#include "router_core/slot_palette.hpp"

namespace router::slots {

namespace {

constexpr const char* kTag = "slots";
constexpr const char* kNamespace = "hidrtr";
// 1: identity, bond, CCCDs. 2: adds the receiver binding. 3: adds the label.
// 4: adds the receiver's transmit power level.
constexpr uint8_t kRecordFormat = 4;
constexpr size_t kMaxCccds = 12;
// NimBLE's BLE_ADDR_ANY is a C compound literal; C++ cannot take its address.
const ble_addr_t kAddrAny = {};

// Each slot number's colour (router_core/slot_palette.hpp), persisted as one
// blob; it names the slot: HIDRTR_<COLOUR>_<N>.
uint8_t g_colors[kSlotCount] = {};
char kNames[kSlotCount][24] = {};

void rebuild_name(int slot) {
    std::snprintf(kNames[slot], sizeof(kNames[slot]), "HIDRTR_%s_%d", palette::kUpperNames[g_colors[slot]], slot + 1);
}

// Valid and unique, or the defaults.
void load_colors(nvs_handle_t handle) {
    uint8_t blob[kSlotCount] = {};
    size_t size = sizeof(blob);
    bool ok = nvs_get_blob(handle, "colors", blob, &size) == ESP_OK && size == sizeof(blob);
    bool used[palette::kCount] = {};
    for (int slot = 0; ok && slot < kSlotCount; ++slot) {
        ok = palette::valid(blob[slot]) && !used[blob[slot]];
        if (ok) {
            used[blob[slot]] = true;
        }
    }
    for (int slot = 0; slot < kSlotCount; ++slot) {
        g_colors[slot] = ok ? blob[slot] : palette::kDefaults[slot];
        rebuild_name(slot);
    }
}

struct SecRecord {
    bool present = false;
    uint8_t addr_type = 0;
    uint8_t addr[6] = {};
    uint8_t key_size = 0;
    uint16_t ediv = 0;
    uint64_t rand = 0;
    bool ltk_present = false;
    uint8_t ltk[16] = {};
    bool irk_present = false;
    uint8_t irk[16] = {};
    bool csrk_present = false;
    uint8_t csrk[16] = {};
    uint32_t sign_counter = 0;
    bool authenticated = false;
    bool sc = false;
};

struct CccdRecord {
    uint16_t handle = 0;
    uint16_t flags = 0;
    bool value_changed = false;
};

struct SlotRecord {
    uint8_t address[6] = {};
    uint32_t generation = 0;
    uint16_t gatt_version = 0;
    SecRecord our;
    SecRecord peer;
    uint8_t cccd_count = 0;
    CccdRecord cccd[kMaxCccds];
    ReceiverBinding receiver;
    char label[kLabelMax + 1] = {};

    bool bonded() const { return our.present && peer.present; }
};

SemaphoreHandle_t g_lock = nullptr;
SlotRecord g_slots[kSlotCount];
int g_active = 0;
int g_pairing_window = -1;

class Lock {
public:
    Lock() { xSemaphoreTake(g_lock, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(g_lock); }
};

// ---- serialization ---------------------------------------------------------

class Writer {
public:
    explicit Writer(uint8_t* buf, size_t cap) : buf_(buf), cap_(cap) {}
    void u8(uint8_t v) {
        if (len_ < cap_) {
            buf_[len_] = v;
        }
        ++len_;
    }
    void u16(uint16_t v) {
        u8(v & 0xFF);
        u8(v >> 8);
    }
    void u32(uint32_t v) {
        u16(v & 0xFFFF);
        u16(v >> 16);
    }
    void u64(uint64_t v) {
        u32(static_cast<uint32_t>(v));
        u32(static_cast<uint32_t>(v >> 32));
    }
    void bytes(const uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            u8(p[i]);
        }
    }
    size_t size() const { return len_; }
    bool ok() const { return len_ <= cap_; }

private:
    uint8_t* buf_;
    size_t cap_;
    size_t len_ = 0;
};

class Reader {
public:
    Reader(const uint8_t* buf, size_t len) : buf_(buf), len_(len) {}
    uint8_t u8() { return pos_ < len_ ? buf_[pos_++] : (ok_ = false, 0); }
    uint16_t u16() {
        const uint16_t lo = u8();
        return static_cast<uint16_t>(lo | (u8() << 8));
    }
    uint32_t u32() {
        const uint32_t lo = u16();
        return lo | (static_cast<uint32_t>(u16()) << 16);
    }
    uint64_t u64() {
        const uint64_t lo = u32();
        return lo | (static_cast<uint64_t>(u32()) << 32);
    }
    void bytes(uint8_t* p, size_t n) {
        for (size_t i = 0; i < n; ++i) {
            p[i] = u8();
        }
    }
    bool ok() const { return ok_; }

private:
    const uint8_t* buf_;
    size_t len_;
    size_t pos_ = 0;
    bool ok_ = true;
};

void write_sec(Writer& w, const SecRecord& s) {
    uint8_t flags = 0;
    flags |= s.present ? 0x01 : 0;
    flags |= s.ltk_present ? 0x02 : 0;
    flags |= s.irk_present ? 0x04 : 0;
    flags |= s.csrk_present ? 0x08 : 0;
    flags |= s.authenticated ? 0x10 : 0;
    flags |= s.sc ? 0x20 : 0;
    w.u8(flags);
    w.u8(s.addr_type);
    w.bytes(s.addr, 6);
    w.u8(s.key_size);
    w.u16(s.ediv);
    w.u64(s.rand);
    w.bytes(s.ltk, 16);
    w.bytes(s.irk, 16);
    w.bytes(s.csrk, 16);
    w.u32(s.sign_counter);
}

void read_sec(Reader& r, SecRecord* s) {
    const uint8_t flags = r.u8();
    s->present = flags & 0x01;
    s->ltk_present = flags & 0x02;
    s->irk_present = flags & 0x04;
    s->csrk_present = flags & 0x08;
    s->authenticated = flags & 0x10;
    s->sc = flags & 0x20;
    s->addr_type = r.u8();
    r.bytes(s->addr, 6);
    s->key_size = r.u8();
    s->ediv = r.u16();
    s->rand = r.u64();
    r.bytes(s->ltk, 16);
    r.bytes(s->irk, 16);
    r.bytes(s->csrk, 16);
    s->sign_counter = r.u32();
}

constexpr size_t kBlobCapacity = 384;

size_t serialize(const SlotRecord& rec, uint8_t* buf) {
    Writer w(buf, kBlobCapacity);
    w.u8(kRecordFormat);
    w.bytes(rec.address, 6);
    w.u32(rec.generation);
    w.u16(rec.gatt_version);
    write_sec(w, rec.our);
    write_sec(w, rec.peer);
    w.u8(rec.cccd_count);
    for (uint8_t i = 0; i < rec.cccd_count; ++i) {
        w.u16(rec.cccd[i].handle);
        w.u16(rec.cccd[i].flags);
        w.u8(rec.cccd[i].value_changed ? 1 : 0);
    }
    w.u8(rec.receiver.present ? 1 : 0);
    w.bytes(rec.receiver.mac, 6);
    w.bytes(rec.receiver.key, 16);
    w.u8(rec.receiver.channel);
    const size_t label_len = strnlen(rec.label, kLabelMax);
    w.u8(static_cast<uint8_t>(label_len));
    w.bytes(reinterpret_cast<const uint8_t*>(rec.label), label_len);
    w.u8(rec.receiver.tx_level);
    return w.ok() ? w.size() : 0;
}

bool deserialize(const uint8_t* buf, size_t len, SlotRecord* rec) {
    Reader r(buf, len);
    const uint8_t format = r.u8();
    if (format < 1 || format > kRecordFormat) {
        return false;
    }
    SlotRecord out;
    r.bytes(out.address, 6);
    out.generation = r.u32();
    out.gatt_version = r.u16();
    read_sec(r, &out.our);
    read_sec(r, &out.peer);
    out.cccd_count = r.u8();
    if (out.cccd_count > kMaxCccds) {
        return false;
    }
    for (uint8_t i = 0; i < out.cccd_count; ++i) {
        out.cccd[i].handle = r.u16();
        out.cccd[i].flags = r.u16();
        out.cccd[i].value_changed = r.u8() != 0;
    }
    if (format >= 2) {
        out.receiver.present = r.u8() != 0;
        r.bytes(out.receiver.mac, 6);
        r.bytes(out.receiver.key, 16);
        out.receiver.channel = r.u8();
    }
    if (format >= 3) {
        const uint8_t label_len = r.u8();
        if (label_len > kLabelMax) {
            return false;
        }
        r.bytes(reinterpret_cast<uint8_t*>(out.label), label_len);
        out.label[label_len] = '\0';
    }
    if (format >= 4) {
        out.receiver.tx_level = r.u8();
        if (out.receiver.tx_level > 2) {
            out.receiver.tx_level = 1;
        }
    }
    if (!r.ok()) {
        return false;
    }
    *rec = out;
    return true;
}

// ---- persistence -------------------------------------------------------------

void slot_key(int slot, char* key) {
    std::snprintf(key, 8, "slot%d", slot);
}

esp_err_t persist_locked(int slot) {
    uint8_t blob[kBlobCapacity];
    const size_t size = serialize(g_slots[slot], blob);
    if (size == 0) {
        return ESP_ERR_INVALID_SIZE;
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    char key[8];
    slot_key(slot, key);
    err = nvs_set_blob(handle, key, blob, size);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "persisting slot %d failed: %s", slot + 1, esp_err_to_name(err));
    }
    return err;
}

// Random static address: top two bits 11, the other 46 bits neither all 0 nor all 1.
void new_static_address(uint8_t addr[6]) {
    for (;;) {
        esp_fill_random(addr, 6);
        addr[5] |= 0xC0;
        bool all_zero = (addr[5] & 0x3F) == 0;
        bool all_one = (addr[5] & 0x3F) == 0x3F;
        for (int i = 0; i < 5; ++i) {
            all_zero = all_zero && addr[i] == 0x00;
            all_one = all_one && addr[i] == 0xFF;
        }
        if (!all_zero && !all_one) {
            return;
        }
    }
}

void reset_record_locked(int slot) {
    SlotRecord& rec = g_slots[slot];
    const uint32_t generation = rec.generation + 1;
    rec = SlotRecord{};
    rec.generation = generation;
    new_static_address(rec.address);
}

// ---- NimBLE conversion ---------------------------------------------------------

void to_ble(const SecRecord& s, ble_store_value_sec* v) {
    std::memset(v, 0, sizeof(*v));
    v->peer_addr.type = s.addr_type;
    std::memcpy(v->peer_addr.val, s.addr, 6);
#if MYNEWT_VAL(BLE_STORE_MAX_BONDS)
    v->bond_count = 1;
#endif
    v->key_size = s.key_size;
    v->ediv = s.ediv;
    v->rand_num = s.rand;
    std::memcpy(v->ltk, s.ltk, 16);
    v->ltk_present = s.ltk_present;
    std::memcpy(v->irk, s.irk, 16);
    v->irk_present = s.irk_present;
    std::memcpy(v->csrk, s.csrk, 16);
    v->csrk_present = s.csrk_present;
    v->sign_counter = s.sign_counter;
    v->authenticated = s.authenticated;
    v->sc = s.sc;
}

SecRecord from_ble(const ble_store_value_sec& v) {
    SecRecord s;
    s.present = true;
    s.addr_type = v.peer_addr.type;
    std::memcpy(s.addr, v.peer_addr.val, 6);
    s.key_size = v.key_size;
    s.ediv = v.ediv;
    s.rand = v.rand_num;
    std::memcpy(s.ltk, v.ltk, 16);
    s.ltk_present = v.ltk_present;
    std::memcpy(s.irk, v.irk, 16);
    s.irk_present = v.irk_present;
    std::memcpy(s.csrk, v.csrk, 16);
    s.csrk_present = v.csrk_present;
    s.sign_counter = v.sign_counter;
    s.authenticated = v.authenticated;
    s.sc = v.sc;
    return s;
}

bool same_keys(const SecRecord& a, const SecRecord& b) {
    return a.present && b.present && a.ltk_present == b.ltk_present && std::memcmp(a.ltk, b.ltk, 16) == 0;
}

void post_bond_event(BleEvent type, int slot) {
    BleEventData event;
    event.type = type;
    event.slot = slot;
    post_ble(event);
}

// ---- NimBLE store callbacks ------------------------------------------------------

int store_read(int obj_type, const union ble_store_key* key, union ble_store_value* value) {
    Lock lock;
    const SlotRecord& rec = g_slots[g_active];
    switch (obj_type) {
        case BLE_STORE_OBJ_TYPE_OUR_SEC:
        case BLE_STORE_OBJ_TYPE_PEER_SEC: {
            const SecRecord& sec = obj_type == BLE_STORE_OBJ_TYPE_OUR_SEC ? rec.our : rec.peer;
            // Half a bond (one side's keys) is no bond: restoring encryption from
            // it, or counting it against MAX_BONDS, locks the slot in a loop.
            if (!rec.bonded() || key->sec.idx != 0) {
                return BLE_HS_ENOENT;
            }
            to_ble(sec, &value->sec);
            return 0;
        }
        case BLE_STORE_OBJ_TYPE_CCCD: {
            if (!rec.bonded()) {
                return BLE_HS_ENOENT;
            }
            uint8_t skip = key->cccd.idx;
            for (uint8_t i = 0; i < rec.cccd_count; ++i) {
                const CccdRecord& c = rec.cccd[i];
                if (key->cccd.chr_val_handle != 0 && key->cccd.chr_val_handle != c.handle) {
                    continue;
                }
                if (skip > 0) {
                    --skip;
                    continue;
                }
                std::memset(&value->cccd, 0, sizeof(value->cccd));
                if (ble_addr_cmp(&key->cccd.peer_addr, &kAddrAny) != 0) {
                    value->cccd.peer_addr = key->cccd.peer_addr;
                } else {
                    value->cccd.peer_addr.type = rec.peer.addr_type;
                    std::memcpy(value->cccd.peer_addr.val, rec.peer.addr, 6);
                }
                value->cccd.chr_val_handle = c.handle;
                value->cccd.flags = c.flags;
                value->cccd.value_changed = c.value_changed;
                return 0;
            }
            return BLE_HS_ENOENT;
        }
        default:
            return BLE_HS_ENOENT;
    }
}

int store_write(int obj_type, const union ble_store_value* value) {
    Lock lock;
    SlotRecord& rec = g_slots[g_active];
    switch (obj_type) {
        case BLE_STORE_OBJ_TYPE_OUR_SEC:
        case BLE_STORE_OBJ_TYPE_PEER_SEC: {
            SecRecord& target = obj_type == BLE_STORE_OBJ_TYPE_OUR_SEC ? rec.our : rec.peer;
            const SecRecord incoming = from_ble(value->sec);
            ESP_LOGI(kTag, "%s: write %s sec (ltk=%d irk=%d) window=%d had=%d/%d", kNames[g_active],
                     obj_type == BLE_STORE_OBJ_TYPE_OUR_SEC ? "our" : "peer", incoming.ltk_present,
                     incoming.irk_present, g_pairing_window + 1, rec.our.present, rec.peer.present);
            if (g_pairing_window != g_active) {
                if (same_keys(target, incoming)) {
                    target = incoming;  // stack refreshing an existing bond
                    persist_locked(g_active);
                    return 0;
                }
                ESP_LOGW(kTag, "bond write refused: pairing window closed for %s", kNames[g_active]);
                post_bond_event(BleEvent::kBondRejected, g_active);
                return BLE_HS_ESTORE_CAP;
            }
            const bool was_bonded = rec.bonded();
            target = incoming;
            persist_locked(g_active);
            if (!was_bonded && rec.bonded()) {
                post_bond_event(BleEvent::kBondStored, g_active);
            }
            return 0;
        }
        case BLE_STORE_OBJ_TYPE_CCCD: {
            if (!rec.bonded()) {
                return 0;
            }
            const ble_store_value_cccd& v = value->cccd;
            for (uint8_t i = 0; i < rec.cccd_count; ++i) {
                if (rec.cccd[i].handle == v.chr_val_handle) {
                    if (rec.cccd[i].flags == v.flags && rec.cccd[i].value_changed == v.value_changed) {
                        return 0;
                    }
                    rec.cccd[i].flags = v.flags;
                    rec.cccd[i].value_changed = v.value_changed;
                    persist_locked(g_active);
                    return 0;
                }
            }
            if (rec.cccd_count >= kMaxCccds) {
                return BLE_HS_ESTORE_CAP;
            }
            rec.cccd[rec.cccd_count++] = CccdRecord{v.chr_val_handle, v.flags, v.value_changed != 0};
            persist_locked(g_active);
            return 0;
        }
        default:
            return 0;  // types this product does not use
    }
}

int store_delete(int obj_type, const union ble_store_key* key) {
    Lock lock;
    SlotRecord& rec = g_slots[g_active];
    switch (obj_type) {
        case BLE_STORE_OBJ_TYPE_OUR_SEC:
        case BLE_STORE_OBJ_TYPE_PEER_SEC: {
            SecRecord& target = obj_type == BLE_STORE_OBJ_TYPE_OUR_SEC ? rec.our : rec.peer;
            ESP_LOGI(kTag, "%s: delete %s sec (present=%d)", kNames[g_active],
                     obj_type == BLE_STORE_OBJ_TYPE_OUR_SEC ? "our" : "peer", target.present);
            if (!target.present) {
                return BLE_HS_ENOENT;
            }
            const bool was_bonded = rec.bonded();
            target = SecRecord{};
            if (obj_type == BLE_STORE_OBJ_TYPE_PEER_SEC) {
                rec.cccd_count = 0;
            }
            persist_locked(g_active);
            if (was_bonded) {
                post_bond_event(BleEvent::kBondDeleted, g_active);
            }
            return 0;
        }
        case BLE_STORE_OBJ_TYPE_CCCD: {
            bool removed = false;
            for (uint8_t i = 0; i < rec.cccd_count;) {
                if (key->cccd.chr_val_handle == 0 || rec.cccd[i].handle == key->cccd.chr_val_handle) {
                    rec.cccd[i] = rec.cccd[--rec.cccd_count];
                    removed = true;
                } else {
                    ++i;
                }
            }
            if (removed) {
                persist_locked(g_active);
            }
            return removed ? 0 : BLE_HS_ENOENT;
        }
        default:
            return BLE_HS_ENOENT;
    }
}

int store_status(struct ble_store_status_event* event, void* arg) {
    (void)arg;
    if (event->event_code == BLE_STORE_EVENT_FULL) {
        // With MAX_BONDS=1 this fires when a peer tries to bond with a slot
        // that already has one: refuse, the slot must be cleared first.
        ESP_LOGW(kTag, "pairing refused: %s already holds a bond", kNames[g_active]);
        post_bond_event(BleEvent::kBondRejected, g_active);
        return BLE_HS_ESTORE_CAP;
    }
    ESP_LOGE(kTag, "store overflow (obj_type=%d)", event->overflow.obj_type);
    return 0;
}

}  // namespace

esp_err_t init() {
    g_lock = xSemaphoreCreateMutex();
    if (g_lock == nullptr) {
        return ESP_ERR_NO_MEM;
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        for (int slot = 0; slot < kSlotCount; ++slot) {
            g_colors[slot] = palette::kDefaults[slot];
            rebuild_name(slot);
        }
        return err;
    }
    load_colors(handle);
    for (int slot = 0; slot < kSlotCount; ++slot) {
        char key[8];
        slot_key(slot, key);
        uint8_t blob[kBlobCapacity];
        size_t size = sizeof(blob);
        err = nvs_get_blob(handle, key, blob, &size);
        bool loaded = false;
        if (err == ESP_OK) {
            loaded = deserialize(blob, size, &g_slots[slot]);
            if (!loaded) {
                ESP_LOGW(kTag, "slot %d record unreadable; starting it fresh", slot + 1);
            }
        }
        bool rewrite = !loaded;
        if (!loaded) {
            reset_record_locked(slot);
        } else if (g_slots[slot].our.present != g_slots[slot].peer.present) {
            // An interrupted bond write. Keep the slot's identity, drop the keys.
            ESP_LOGW(kTag, "slot %d holds half a bond; discarding it", slot + 1);
            g_slots[slot].our = SecRecord{};
            g_slots[slot].peer = SecRecord{};
            g_slots[slot].cccd_count = 0;
            rewrite = true;
        }
        if (rewrite) {
            uint8_t out[kBlobCapacity];
            const size_t out_size = serialize(g_slots[slot], out);
            nvs_set_blob(handle, key, out, out_size);
        }
    }
    err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

void install_ble_store() {
    ble_hs_cfg.store_read_cb = &store_read;
    ble_hs_cfg.store_write_cb = &store_write;
    ble_hs_cfg.store_delete_cb = &store_delete;
    ble_hs_cfg.store_status_cb = &store_status;
    ble_hs_cfg.store_status_arg = nullptr;
}

const char* name(int slot) {
    return slot >= 0 && slot < kSlotCount ? kNames[slot] : "HIDRTR_?";
}

const char* color(int slot) {
    return slot >= 0 && slot < kSlotCount ? palette::kNames[g_colors[slot]] : "";
}

uint8_t color_index(int slot) {
    return slot >= 0 && slot < kSlotCount ? g_colors[slot] : palette::kNone;
}

esp_err_t set_color(int slot, uint8_t color) {
    if (slot < 0 || slot >= kSlotCount || !palette::valid(color)) {
        return ESP_ERR_INVALID_ARG;
    }
    Lock lock;
    for (int other = 0; other < kSlotCount; ++other) {
        if (other != slot && g_colors[other] == color) {
            return ESP_ERR_INVALID_STATE;  // each colour names one slot
        }
    }
    g_colors[slot] = color;
    rebuild_name(slot);
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, "colors", g_colors, sizeof(g_colors));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

SlotInfo info(int slot) {
    SlotInfo out;
    if (slot < 0 || slot >= kSlotCount) {
        return out;
    }
    Lock lock;
    const SlotRecord& rec = g_slots[slot];
    out.paired = rec.bonded();
    std::memcpy(out.address, rec.address, 6);
    out.generation = rec.generation;
    out.gatt_version = rec.gatt_version;
    out.authenticated = rec.peer.authenticated;
    out.secure_connections = rec.peer.sc;
    out.key_size = rec.peer.key_size;
    out.peer_type = rec.peer.addr_type;
    std::memcpy(out.peer, rec.peer.addr, 6);
    out.cccd_count = rec.cccd_count;
    out.receiver = rec.receiver.present;
    std::memcpy(out.receiver_mac, rec.receiver.mac, 6);
    out.receiver_tx_level = rec.receiver.tx_level;
    std::memcpy(out.label, rec.label, sizeof(out.label));
    return out;
}

std::array<bool, kSlotCount> paired_flags() {
    std::array<bool, kSlotCount> out = {};
    Lock lock;
    for (int slot = 0; slot < kSlotCount; ++slot) {
        out[static_cast<size_t>(slot)] = g_slots[slot].bonded();
    }
    return out;
}

void set_active(int slot) {
    if (slot < 0 || slot >= kSlotCount) {
        return;
    }
    Lock lock;
    g_active = slot;
}

int active() {
    Lock lock;
    return g_active;
}

void set_pairing_window(int slot) {
    Lock lock;
    g_pairing_window = slot;
}

int pairing_window() {
    Lock lock;
    return g_pairing_window;
}

esp_err_t clear(int slot) {
    if (slot < 0 || slot >= kSlotCount) {
        return ESP_ERR_INVALID_ARG;
    }
    Lock lock;
    char label[kLabelMax + 1];
    std::memcpy(label, g_slots[slot].label, sizeof(label));
    reset_record_locked(slot);
    std::memcpy(g_slots[slot].label, label, sizeof(label));
    return persist_locked(slot);
}

esp_err_t set_label(int slot, const char* label) {
    if (slot < 0 || slot >= kSlotCount || label == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    Lock lock;
    SlotRecord& rec = g_slots[slot];
    size_t len = strnlen(label, kLabelMax);
    // Never cut a UTF-8 sequence in half.
    while (len > 0 && len < std::strlen(label) && (static_cast<uint8_t>(label[len]) & 0xC0) == 0x80) {
        --len;
    }
    std::memset(rec.label, 0, sizeof(rec.label));
    std::memcpy(rec.label, label, len);
    return persist_locked(slot);
}

esp_err_t swap(int a, int b) {
    if (a < 0 || a >= kSlotCount || b < 0 || b >= kSlotCount) {
        return ESP_ERR_INVALID_ARG;
    }
    if (a == b) {
        return ESP_OK;
    }
    Lock lock;
    const SlotRecord tmp = g_slots[a];
    g_slots[a] = g_slots[b];
    g_slots[b] = tmp;
    auto remap = [a, b](int s) { return s == a ? b : s == b ? a : s; };
    g_active = remap(g_active);
    if (g_pairing_window >= 0) {
        g_pairing_window = remap(g_pairing_window);
    }
    const esp_err_t err = persist_locked(a);
    const esp_err_t err_b = persist_locked(b);
    return err != ESP_OK ? err : err_b;
}

esp_err_t set_gatt_version(int slot, uint16_t version) {
    if (slot < 0 || slot >= kSlotCount) {
        return ESP_ERR_INVALID_ARG;
    }
    Lock lock;
    g_slots[slot].gatt_version = version;
    return persist_locked(slot);
}

std::array<bool, kSlotCount> receiver_flags() {
    std::array<bool, kSlotCount> out = {};
    Lock lock;
    for (int slot = 0; slot < kSlotCount; ++slot) {
        out[static_cast<size_t>(slot)] = g_slots[slot].receiver.present;
    }
    return out;
}

ReceiverBinding receiver(int slot) {
    if (slot < 0 || slot >= kSlotCount) {
        return ReceiverBinding{};
    }
    Lock lock;
    return g_slots[slot].receiver;
}

esp_err_t set_receiver(int slot, const ReceiverBinding& binding) {
    if (slot < 0 || slot >= kSlotCount) {
        return ESP_ERR_INVALID_ARG;
    }
    Lock lock;
    if (g_slots[slot].bonded()) {
        return ESP_ERR_INVALID_STATE;
    }
    g_slots[slot].receiver = binding;
    return persist_locked(slot);
}

esp_err_t set_receiver_tx_level(int slot, uint8_t level) {
    if (slot < 0 || slot >= kSlotCount || level > 2) {
        return ESP_ERR_INVALID_ARG;
    }
    Lock lock;
    if (!g_slots[slot].receiver.present) {
        return ESP_ERR_INVALID_STATE;
    }
    g_slots[slot].receiver.tx_level = level;
    return persist_locked(slot);
}

int load_active_slot() {
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return 0;
    }
    uint8_t slot = 0;
    if (nvs_get_u8(handle, "active", &slot) != ESP_OK || slot >= kSlotCount) {
        slot = 0;
    }
    nvs_close(handle);
    return slot;
}

esp_err_t save_active_slot(int slot) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_u8(handle, "active", static_cast<uint8_t>(slot));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

Config load_config() {
    Config config;
    nvs_handle_t handle;
    if (nvs_open(kNamespace, NVS_READONLY, &handle) != ESP_OK) {
        return config;
    }
    uint8_t blob[16];
    size_t size = sizeof(blob);
    if (nvs_get_blob(handle, "config", blob, &size) == ESP_OK && size >= 5 && (blob[0] == 1 || blob[0] == 2)) {
        config.extra_buttons = blob[1];
        config.settle_ms = static_cast<uint16_t>(blob[2] | (blob[3] << 8));
        config.cooldown_ms = static_cast<uint16_t>(blob[4] | (size >= 6 ? blob[5] << 8 : 0));
        // Version 2 adds the hotkeys; anything out of range keeps the default.
        constexpr uint8_t kActions = static_cast<uint8_t>(HotkeyAction::kPairOrClear) + 1;
        if (blob[0] == 2 && size >= 10 && blob[6] < kActions && blob[7] < kActions && blob[8] < kActions) {
            config.hotkeys.tap = static_cast<HotkeyAction>(blob[6]);
            config.hotkeys.double_tap = static_cast<HotkeyAction>(blob[7]);
            config.hotkeys.hold = static_cast<HotkeyAction>(blob[8]);
            config.hotkeys.digit_select = (blob[9] & 0x01) != 0;
            config.hotkeys.scroll_lock = (blob[9] & 0x02) != 0;
            config.hotkeys.pause = (blob[9] & 0x04) != 0;
        }
    }
    nvs_close(handle);
    return config;
}

esp_err_t save_config(const Config& config) {
    const HotkeyConfig& h = config.hotkeys;
    const uint8_t blob[10] = {
        2,
        config.extra_buttons,
        static_cast<uint8_t>(config.settle_ms & 0xFF),
        static_cast<uint8_t>(config.settle_ms >> 8),
        static_cast<uint8_t>(config.cooldown_ms & 0xFF),
        static_cast<uint8_t>(config.cooldown_ms >> 8),
        static_cast<uint8_t>(h.tap),
        static_cast<uint8_t>(h.double_tap),
        static_cast<uint8_t>(h.hold),
        static_cast<uint8_t>((h.digit_select ? 0x01 : 0) | (h.scroll_lock ? 0x02 : 0) | (h.pause ? 0x04 : 0)),
    };
    nvs_handle_t handle;
    esp_err_t err = nvs_open(kNamespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_set_blob(handle, "config", blob, sizeof(blob));
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    return err;
}

esp_err_t factory_reset() {
    Lock lock;
    for (int slot = 0; slot < kSlotCount; ++slot) {
        reset_record_locked(slot);
        persist_locked(slot);
    }
    g_pairing_window = -1;
    return ESP_OK;
}

}  // namespace router::slots
