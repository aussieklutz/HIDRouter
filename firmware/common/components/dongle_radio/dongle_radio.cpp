#include "dongle_radio.hpp"

#include <cstring>

#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "nvs.h"

namespace dongle_radio {

namespace {

constexpr const char* kTag = "radio";

bool g_started = false;
uint8_t g_channel = 0;
ReceiveFn g_on_receive = nullptr;
SentFn g_on_sent = nullptr;

void receive_cb(const esp_now_recv_info_t* info, const uint8_t* data, int len) {
    if (g_on_receive != nullptr && info != nullptr && len > 0) {
        const int rssi = info->rx_ctrl != nullptr ? info->rx_ctrl->rssi : 0;
        g_on_receive(info->src_addr, rssi, data, static_cast<size_t>(len));
    }
}

void sent_cb(const esp_now_send_info_t* info, esp_now_send_status_t status) {
    if (g_on_sent != nullptr && info != nullptr && info->des_addr != nullptr) {
        g_on_sent(info->des_addr, status == ESP_NOW_SEND_SUCCESS);
    }
}

esp_err_t ignore_state(esp_err_t err) {
    return err == ESP_ERR_INVALID_STATE ? ESP_OK : err;
}

}  // namespace

esp_err_t start(uint8_t channel, ReceiveFn on_receive, SentFn on_sent) {
    if (g_started) {
        return ESP_OK;
    }
    g_on_receive = on_receive;
    g_on_sent = on_sent;
    esp_err_t err = ignore_state(esp_netif_init());
    if (err == ESP_OK) {
        err = ignore_state(esp_event_loop_create_default());
    }
    if (err == ESP_OK) {
        wifi_init_config_t config = WIFI_INIT_CONFIG_DEFAULT();
        err = esp_wifi_init(&config);
    }
    if (err == ESP_OK) {
        err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    }
    if (err == ESP_OK) {
        err = esp_wifi_set_mode(WIFI_MODE_STA);
    }
    if (err == ESP_OK) {
        err = esp_wifi_start();
    }
    if (err == ESP_OK) {
        err = esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
    }
    if (err == ESP_OK) {
        // Not associated, so modem sleep never engages; with Bluetooth enabled
        // the driver refuses PS_NONE, which is harmless.
        esp_wifi_set_ps(WIFI_PS_NONE);
        err = esp_now_init();
    }
    if (err == ESP_OK) {
        err = esp_now_register_recv_cb(&receive_cb);
    }
    if (err == ESP_OK) {
        err = esp_now_register_send_cb(&sent_cb);
    }
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "start failed: %s", esp_err_to_name(err));
        return err;
    }
    g_channel = channel;
    g_started = true;
    ESP_LOGI(kTag, "ESP-NOW up on channel %u", channel);
    return ESP_OK;
}

bool started() {
    return g_started;
}

uint8_t channel() {
    return g_channel;
}

esp_err_t set_channel(uint8_t channel) {
    if (!g_started) {
        return ESP_ERR_INVALID_STATE;
    }
    const esp_err_t err = esp_wifi_set_channel(channel, WIFI_SECOND_CHAN_NONE);
    if (err == ESP_OK) {
        g_channel = channel;
    }
    return err;
}

esp_err_t add_peer(const uint8_t mac[6]) {
    if (!g_started) {
        return ESP_ERR_INVALID_STATE;
    }
    if (esp_now_is_peer_exist(mac)) {
        return ESP_OK;
    }
    esp_now_peer_info_t peer = {};
    std::memcpy(peer.peer_addr, mac, 6);
    peer.channel = 0;  // current channel
    peer.ifidx = WIFI_IF_STA;
    peer.encrypt = false;
    return esp_now_add_peer(&peer);
}

esp_err_t remove_peer(const uint8_t mac[6]) {
    if (!g_started || !esp_now_is_peer_exist(mac)) {
        return ESP_OK;
    }
    return esp_now_del_peer(mac);
}

esp_err_t set_peer_rate(const uint8_t mac[6], uint8_t mbps) {
    if (!g_started) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_now_rate_config_t config = {};
    config.phymode = mbps == 1 ? WIFI_PHY_MODE_11B : WIFI_PHY_MODE_11G;
    config.rate = mbps == 24   ? WIFI_PHY_RATE_24M
                  : mbps == 12 ? WIFI_PHY_RATE_12M
                  : mbps == 6  ? WIFI_PHY_RATE_6M
                               : WIFI_PHY_RATE_1M_L;
    return esp_now_set_peer_rate_config(mac, &config);
}

esp_err_t set_power_save(bool on, uint16_t interval_ms, uint16_t window_ms) {
    if (!started()) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!on) {
        // Turning power save off is not enough: the wake window and interval
        // keep duty-cycling the radio (it then misses ~40 % of frames). Put
        // both back to their defaults: window = maximum (always awake),
        // interval = default mode.
        esp_err_t err = esp_now_set_wake_window(UINT16_MAX);
        if (err == ESP_OK) {
            err = esp_wifi_connectionless_module_set_wake_interval(ESP_WIFI_CONNECTIONLESS_INTERVAL_DEFAULT_MODE);
        }
        const esp_err_t ps = esp_wifi_set_ps(WIFI_PS_NONE);
        return err != ESP_OK ? err : ps;
    }
    esp_err_t err = esp_now_set_wake_window(window_ms);
    if (err == ESP_OK) {
        err = esp_wifi_connectionless_module_set_wake_interval(interval_ms);
    }
    if (err == ESP_OK) {
        err = esp_wifi_set_ps(WIFI_PS_MIN_MODEM);
    }
    return err;
}

esp_err_t set_tx_power(int dbm) {
    if (!started()) {
        return ESP_ERR_INVALID_STATE;
    }
    dbm = dbm < 2 ? 2 : dbm > 20 ? 20 : dbm;
    return esp_wifi_set_max_tx_power(static_cast<int8_t>(dbm * 4));  // units of 0.25 dBm
}

esp_err_t send(const uint8_t mac[6], const uint8_t* frame, size_t len) {
    if (!g_started) {
        return ESP_ERR_INVALID_STATE;
    }
    return esp_now_send(mac, frame, len);
}

void station_mac(uint8_t out[6]) {
    esp_read_mac(out, ESP_MAC_WIFI_STA);
}

// ---- frame numbering ---------------------------------------------------------

esp_err_t FrameCounter::begin(const char* nvs_namespace) {
    namespace_ = nvs_namespace;
    nvs_handle_t handle;
    esp_err_t err = nvs_open(nvs_namespace, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
    uint32_t epoch = 0;
    nvs_get_u32(handle, "epoch", &epoch);
    epoch_ = epoch + 1;
    err = nvs_set_u32(handle, "epoch", epoch_);
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);
    counter_ = 0;
    if (err != ESP_OK) {
        ESP_LOGE(kTag, "epoch not persisted (%s); the link stays down", esp_err_to_name(err));
        epoch_ = 0;  // never seal with an epoch that might repeat
    }
    return err;
}

router::dongle::Header FrameCounter::next(router::dongle::Direction direction) {
    if (counter_ == UINT32_MAX && namespace_ != nullptr) {
        begin(namespace_);  // ~50 days at 1 kHz: move to a fresh epoch
    }
    router::dongle::Header header;
    header.direction = direction;
    header.epoch = epoch_;
    header.counter = ++counter_;
    return header;
}

// ---- AES-CCM ---------------------------------------------------------------------

bool Cipher::set_key(const uint8_t key[router::dongle::kKeySize]) {
    clear();
    if (psa_crypto_init() != PSA_SUCCESS) {
        return false;
    }
    psa_key_attributes_t attributes = PSA_KEY_ATTRIBUTES_INIT;
    psa_set_key_type(&attributes, PSA_KEY_TYPE_AES);
    psa_set_key_bits(&attributes, 128);
    psa_set_key_usage_flags(&attributes, PSA_KEY_USAGE_ENCRYPT | PSA_KEY_USAGE_DECRYPT);
    psa_set_key_algorithm(&attributes, PSA_ALG_CCM);
    psa_key_id_t id = 0;
    const psa_status_t status = psa_import_key(&attributes, key, router::dongle::kKeySize, &id);
    psa_reset_key_attributes(&attributes);
    if (status != PSA_SUCCESS) {
        ESP_LOGE(kTag, "key import failed: %d", static_cast<int>(status));
        return false;
    }
    key_ = id;
    return true;
}

void Cipher::clear() {
    if (key_ != 0) {
        psa_destroy_key(key_);
        key_ = 0;
    }
}

size_t Cipher::seal(const router::dongle::Header& header, const uint8_t* msg, size_t len, uint8_t* frame,
                    size_t cap) const {
    using namespace router::dongle;
    if (key_ == 0 || header.epoch == 0 || len == 0 || len > kMaxMessage || cap < kHeaderSize + len + kTagSize) {
        return 0;
    }
    encode_header(header, frame);
    uint8_t nonce[kNonceSize];
    make_nonce(header, nonce);
    size_t written = 0;
    const psa_status_t status = psa_aead_encrypt(key_, PSA_ALG_CCM, nonce, sizeof(nonce), frame, kHeaderSize, msg,
                                                 len, frame + kHeaderSize, cap - kHeaderSize, &written);
    return status == PSA_SUCCESS ? kHeaderSize + written : 0;
}

bool Cipher::open(const uint8_t* frame, size_t len, router::dongle::Header* header, uint8_t* msg, size_t cap,
                  size_t* msg_len) const {
    using namespace router::dongle;
    if (key_ == 0 || !decode_header(frame, len, header)) {
        return false;
    }
    uint8_t nonce[kNonceSize];
    make_nonce(*header, nonce);
    size_t written = 0;
    const psa_status_t status = psa_aead_decrypt(key_, PSA_ALG_CCM, nonce, sizeof(nonce), frame, kHeaderSize,
                                                 frame + kHeaderSize, len - kHeaderSize, msg, cap, &written);
    if (status != PSA_SUCCESS) {
        return false;
    }
    *msg_len = written;
    return true;
}

}  // namespace dongle_radio
