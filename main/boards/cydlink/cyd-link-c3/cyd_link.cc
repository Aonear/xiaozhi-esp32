#include "cyd_link.h"
#include <esp_sntp.h>
#include <esp_timer.h>
#include <time.h>

#include <driver/uart.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/task.h>
#include <cstring>
#include <atomic>
#include "music_mode.h"
#include "cyd_setup.h"

#define TAG "CydLink"
static constexpr uart_port_t kPort = UART_NUM_1;

enum : uint8_t {
    AIP_STATE = 0x01,
    AIP_TEXT = 0x02,
    AIP_AUDIO_START = 0x03,
    AIP_AUDIO_DATA = 0x04,
    AIP_AUDIO_END = 0x05,
    AIP_NAV = 0x06,     // C3 -> CYD: [id halaman]
    AIP_SET = 0x07,     // C3 -> CYD: [jenis, nilai]
    AIP_INFO = 0x08,    // C3 -> CYD: [heap KB (2B), rssi (1B), mic puncak (1B), kliping (2B)]
    AIP_CFG = 0x09,     // C3 -> CYD: [jenis, data...] 1 judul (UTF-8), 2 warna aksen RGB, 3 mode pengaturan [1, ssid\0 sandi] / [0], 4 lirik online [0/1]
    AIP_TOUCH = 0x81,
    AIP_AUTO = 0x84,    // CYD -> C3: [1 = dengar otomatis (halaman AI terbuka), 0 = mati]
    AIP_POWER = 0x83,   // CYD -> C3: [1 = tidur, 0 = bangun]
    AIP_BUFFER = 0x82,
    AIP_TIME = 0x0B,    // C3 -> CYD: [epoch lokal WIB (4B LE)] jam dari internet (NTP)
    AIP_NET_DATA = 0x0A,  // C3 -> CYD: [id, jenis, ...] jenis 0 status [2B], 1 data, 2 selesai, 3 gagal
    AIP_NET_REQ = 0x86,   // CYD -> C3: [op, id, ...] op 1 GET, 2 POST, 3 batal, 4 kredit [2B], 5 baca pengaturan
    AIP_CTRL = 0x85,    // CYD -> C3: [butir, nilai]  butir 2 = Bluetooth C3, 3 = mode pengaturan (1 nyala, 0 mati), 4 = minta konfigurasi
};

CydLink& CydLink::GetInstance() {
    static CydLink instance;
    return instance;
}

void CydLink::Init(gpio_num_t tx, gpio_num_t rx, int baud) {
    if (inited_) return;
    uart_config_t cfg = {};
    cfg.baud_rate = baud;
    cfg.data_bits = UART_DATA_8_BITS;
    cfg.parity = UART_PARITY_DISABLE;
    cfg.stop_bits = UART_STOP_BITS_1;
    cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    cfg.source_clk = UART_SCLK_DEFAULT;
    ESP_ERROR_CHECK(uart_driver_install(kPort, 2048, 4096, 0, nullptr, 0));
    ESP_ERROR_CHECK(uart_param_config(kPort, &cfg));
    ESP_ERROR_CHECK(uart_set_pin(kPort, tx, rx, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));
    tx_mutex_ = xSemaphoreCreateMutex();
    audio_mutex_ = xSemaphoreCreateMutex();
    inited_ = true;
    xTaskCreate(RxTaskEntry, "cyd_link", 4096, this, 4, nullptr);
    ESP_LOGI(TAG, "UART ke CYD siap (%d baud)", baud);
}

void CydLink::Send(uint8_t type, const uint8_t* p, uint16_t n) {
    if (!inited_) return;
    uint8_t hdr[5] = {0xA5, 0x5A, type, (uint8_t)(n & 0xFF), (uint8_t)(n >> 8)};
    uint8_t x = hdr[2] ^ hdr[3] ^ hdr[4];
    for (uint16_t i = 0; i < n; i++) x ^= p[i];
    xSemaphoreTake(tx_mutex_, portMAX_DELAY);
    uart_write_bytes(kPort, hdr, 5);
    if (n) uart_write_bytes(kPort, p, n);
    uart_write_bytes(kPort, &x, 1);
    xSemaphoreGive(tx_mutex_);
}

void CydLink::SendState(uint8_t state, uint8_t emo) {
    // byte ke-3 (baru): 1 = mode musik YouTube aktif, supaya CYD tahu ketukan karakter berarti "hentikan lagu"
    uint8_t pl[3] = {state, emo, (uint8_t)((MusicMode::Active() && !MusicMode::Lite()) ? 1 : 0)};
    Send(AIP_STATE, pl, 3);
}

void CydLink::SendText(uint8_t role, const char* text) {
    if (!text) return;
    uint8_t buf[200];
    buf[0] = role;
    size_t n = strlen(text);
    if (n > sizeof(buf) - 1) n = sizeof(buf) - 1;
    memcpy(buf + 1, text, n);
    Send(AIP_TEXT, buf, (uint16_t)(n + 1));
}

void CydLink::SendNav(uint8_t page) {
    Send(AIP_NAV, &page, 1);
}

void CydLink::SendSet(uint8_t kind, uint8_t value) {
    uint8_t pl[2] = {kind, value};
    Send(AIP_SET, pl, 2);
}

void CydLink::SendInfo(uint16_t heap_kb, int8_t rssi, uint8_t mic_peak, uint16_t mic_clips) {
    uint8_t pl[6] = {(uint8_t)(heap_kb & 0xFF), (uint8_t)(heap_kb >> 8), (uint8_t)rssi, mic_peak,
                     (uint8_t)(mic_clips & 0xFF), (uint8_t)(mic_clips >> 8)};
    Send(AIP_INFO, pl, 6);
}

void CydLink::SendCfg(const uint8_t* p, uint16_t n) {
    Send(AIP_CFG, p, n);
}

void CydLink::AudioWrite(const int16_t* data, int samples, int rate, int volume_percent) {
    if (!inited_) return;
    while (paused_) vTaskDelay(pdMS_TO_TICKS(40));          // jeda: tahan di sini; HTTP dan dekoder ikut menunggu
    xSemaphoreTake(audio_mutex_, portMAX_DELAY);
    int64_t now = esp_timer_get_time();
    if (!streaming_ || now > play_end_us_ + 400000) {
        uint8_t pl[3] = {(uint8_t)(rate & 0xFF), (uint8_t)(rate >> 8), 1};   // 1 = PCM 16-bit little-endian
        Send(AIP_AUDIO_START, pl, 3);
        streaming_ = true;
        play_end_us_ = now;
    }
    if (play_end_us_ < now) play_end_us_ = now;
    // jangan mengirim lebih dari ~330 ms di depan waktu putar (buffer CYD 24 KB = ~510 ms untuk 16-bit 24 kHz)
    int64_t ahead = play_end_us_ - now;
    if (ahead > 330000) vTaskDelay(pdMS_TO_TICKS((ahead - 330000) / 1000 + 1));

    int vol = volume_percent < 0 ? 0 : (volume_percent > 100 ? 100 : volume_percent);
    // mode musik: lagu YouTube jauh lebih pelan dari suara AI, jadi diberi penguat (setup "yg", persen) + pembatas lembut agar tidak pecah
    static int music_gain = 0;
    if (MusicMode::Active()) {
        if (music_gain == 0) { std::string gs = CydSetup::Get("yg", "240"); int g = gs.empty() ? 240 : atoi(gs.c_str()); music_gain = g < 50 ? 50 : (g > 400 ? 400 : g); }
    }
    const int gain = MusicMode::Active() ? music_gain : 100;
    uint8_t out[480];                          // 240 sampel 16-bit per paket
    const int per = sizeof(out) / 2;
    int done = 0;
    while (done < samples) {
        int n = samples - done;
        if (n > per) n = per;
        for (int i = 0; i < n; i++) {
            int32_t v = (int32_t)(((int64_t)data[done + i] * vol * gain) / 10000);
            if (gain > 100) {                                                  // pembatas lembut: di atas 20000 ditekan, bukan dipotong keras
                int32_t a = v < 0 ? -v : v;
                if (a > 20000) { a = 20000 + (a - 20000) / 4; if (a > 32767) a = 32767; v = v < 0 ? -a : a; }
            }
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            out[2 * i] = (uint8_t)(v & 0xFF);
            out[2 * i + 1] = (uint8_t)((v >> 8) & 0xFF);
        }
        Send(AIP_AUDIO_DATA, out, (uint16_t)(n * 2));
        done += n;
    }
    play_end_us_ += (int64_t)samples * 1000000 / rate;
    xSemaphoreGive(audio_mutex_);
}

static void TimeTick(CydLink* self, void (*send)(CydLink*, const uint8_t*, uint16_t)) {
    static int64_t next_us = 0;
    static bool sntp_started = false;
    int64_t now_us = esp_timer_get_time();
    if (now_us < next_us) return;
    next_us = now_us + 20000000;                    // tiap 20 detik
    if (!sntp_started) {
        sntp_started = true;
        esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
        esp_sntp_setservername(0, "pool.ntp.org");
        esp_sntp_setservername(1, "time.google.com");
        esp_sntp_init();
    }
    time_t t = time(nullptr);
    if (t < 1700000000) return;                     // belum tersinkron
    uint32_t local = (uint32_t)t + 7 * 3600;        // WIB (UTC+7)
    uint8_t pl[4] = {(uint8_t)local, (uint8_t)(local >> 8), (uint8_t)(local >> 16), (uint8_t)(local >> 24)};
    send(self, pl, 4);
}

void CydLink::AudioIdleCheck() {
    if (xSemaphoreTake(audio_mutex_, 0) != pdTRUE) return;
    if (streaming_ && esp_timer_get_time() > play_end_us_ + 250000) {
        Send(AIP_AUDIO_END, nullptr, 0);
        streaming_ = false;
    }
    xSemaphoreGive(audio_mutex_);
}

void CydLink::Handle(uint8_t type, const uint8_t* p, uint16_t n) {
    if (type == AIP_TOUCH && n >= 1) {
        if (touch_cb_) touch_cb_(p[0]);
    }
    if (type == AIP_AUTO && n >= 1) {
        auto_listen = (p[0] != 0);
    }
    if (type == AIP_POWER && n >= 1) {
        if (power_cb_) power_cb_(p[0]);
    }
    if (type == AIP_CTRL && n >= 2) {
        if (p[0] == 2) {
            bt_enabled = (p[1] != 0);
            ESP_LOGI(TAG, "Saklar Bluetooth C3 dari CYD: %s", p[1] ? "aktif" : "mati");
        } else if (p[0] >= 3 && ctrl_cb_) {
            ctrl_cb_(p[0], p[1]);
        }
    }
    if (type == AIP_NET_REQ && n >= 2 && net_cb_) net_cb_(p, n);
    if (type == 0x87 && n >= 4 && pet_cb_) pet_cb_(p, n);
    // AIP_BUFFER diterima tapi tidak dipakai: laju kirim diatur lewat waktu real-time di AudioWrite
}

void CydLink::RxTaskEntry(void* arg) {
    static_cast<CydLink*>(arg)->RxTask();
    vTaskDelete(nullptr);
}

void CydLink::RxTask() {
    uint8_t st = 0, type = 0, x = 0;
    uint16_t len = 0, idx = 0;
    static uint8_t buf[640];
    uint8_t b;
    for (;;) {
        int r = uart_read_bytes(kPort, &b, 1, pdMS_TO_TICKS(100));
        if (r <= 0) {
            AudioIdleCheck();
            TimeTick(this, [](CydLink* c, const uint8_t* p, uint16_t n) { c->SendTime(p, n); });
            if (tick_cb_) tick_cb_();
            continue;
        }
        switch (st) {
            case 0: st = (b == 0xA5) ? 1 : 0; break;
            case 1: st = (b == 0x5A) ? 2 : ((b == 0xA5) ? 1 : 0); break;
            case 2: type = b; x = b; st = 3; break;
            case 3: len = b; x ^= b; st = 4; break;
            case 4:
                len |= (uint16_t)b << 8;
                x ^= b;
                idx = 0;
                if (len > sizeof(buf)) st = 0;
                else st = (len == 0) ? 6 : 5;
                break;
            case 5:
                buf[idx++] = b;
                x ^= b;
                if (idx >= len) st = 6;
                break;
            case 6:
                if (b == x) Handle(type, buf, len);
                st = 0;
                break;
        }
    }
}
