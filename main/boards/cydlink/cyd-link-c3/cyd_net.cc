#include <esp_system.h>
#include "cyd_net.h"
#include <time.h>
#include "cyd_link.h"
#include "cyd_setup.h"
#include "cyd_yt.h"
#include "board.h"
#include "http.h"
#include "application.h"
#include "music_mode.h"
#include <cJSON.h>

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <atomic>
#include <mutex>
#include <vector>
#include <cstring>
#include <memory>
#include <string>

#if __has_include(<esp_http_client.h>) && __has_include(<esp_crt_bundle.h>)
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#define CYD_HAVE_RAW_HTTP 1                 // ikuti alihan (302) seperti alamat archive.org/download
#else
#define CYD_HAVE_RAW_HTTP 0
#endif

#define TAG "CydNet"

namespace {
constexpr int kChunk = 480;                 // isi data per paket
constexpr int kWindow = 16384;              // data yang boleh "menggantung" belum dikonsumsi CYD
constexpr int kMaxReq = 640;

enum : uint8_t { OP_GET = 1, OP_POST = 2, OP_CANCEL = 3, OP_CREDIT = 4, OP_SETTING = 5 };
enum : uint8_t { K_STATUS = 0, K_DATA = 1, K_END = 2, K_ERR = 3 };

struct Req {
    uint8_t op = 0, id = 0;
    std::string url, body;
};

SemaphoreHandle_t g_mu = nullptr;           // melindungi g_pending
SemaphoreHandle_t g_wake = nullptr;
Req g_pending;
bool g_has_pending = false;
std::atomic<uint8_t> g_cur_id{0};           // permintaan yang sedang berjalan
std::atomic<bool> g_cancel{false};
std::atomic<int> g_credit{kWindow};         // sisa jatah kirim
std::atomic<uint32_t> g_sent{0};            // total byte data yang sudah didorong ke CYD untuk permintaan ini
TaskHandle_t g_task = nullptr;
std::atomic<bool> g_busy{false};

std::atomic<int> g_fail{0};                 // gagal berturut-turut (potongan/permintaan sinkron)
void Out(uint8_t id, uint8_t kind, const uint8_t* d, int n) {
    if (kind == K_END) g_fail = 0;
    uint8_t buf[kChunk + 2];
    buf[0] = id; buf[1] = kind;
    if (n > 0) memcpy(buf + 2, d, n);
    CydLink::GetInstance().SendNet(buf, (uint16_t)(n + 2));
}
void OutErr(uint8_t id, const char* why) { g_fail++; Out(id, K_ERR, (const uint8_t*)why, (int)strlen(why)); }

bool Cancelled(uint8_t id) { return g_cancel.load() || g_cur_id.load() != id; }

// kirim data ke CYD dengan kontrol aliran; false bila dibatalkan atau macet
bool Push(uint8_t id, const uint8_t* d, int n) {
    int off = 0;
    while (off < n) {
        int c = n - off > kChunk ? kChunk : n - off;
        int64_t t0 = esp_timer_get_time();
        while (g_credit.load() < c) {
            if (Cancelled(id)) return false;
            if (esp_timer_get_time() - t0 > 15000000LL) { ESP_LOGW(TAG, "CYD tidak mengambil data"); return false; }
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        g_sent += c;
        g_credit -= c;
        Out(id, K_DATA, d + off, c);
        off += c;
    }
    return true;
}

void DoSetting(const Req& r) {
    std::string v;
    if (r.url == "tm") {                                   // jam dari internet (epoch lokal WIB), kosong bila belum tersinkron
        time_t t = time(nullptr);
        if (t > 1700000000) v = std::to_string((long long)t + 7 * 3600);
    } else {
        v = CydSetup::Get(r.url.c_str(), "");
    }
    uint16_t st = 200;
    Out(r.id, K_STATUS, (const uint8_t*)&st, 2);
    if (!v.empty()) Push(r.id, (const uint8_t*)v.data(), (int)v.size());
    Out(r.id, K_END, nullptr, 0);
}

#if CYD_HAVE_RAW_HTTP
// GET dengan klien HTTP bawaan ESP-IDF yang mengikuti alihan 301/302/303/307/308 (maksimal 6 kali)
void DoRaw(const Req& r) {
    esp_http_client_config_t cfg = {};
    cfg.url = r.url.c_str();
    cfg.timeout_ms = 10000;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 1024;
    cfg.user_agent = "CYD-Dash/1.0";
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (!c) { OutErr(r.id, "no http"); return; }
    int status = 0;
    bool ok = false;
    for (int hop = 0; hop < 6 && !Cancelled(r.id); hop++) {
        if (esp_http_client_open(c, 0) != ESP_OK) { OutErr(r.id, "open gagal"); esp_http_client_cleanup(c); return; }
        esp_http_client_fetch_headers(c);
        status = esp_http_client_get_status_code(c);
        if (status >= 300 && status < 400) {
            if (esp_http_client_set_redirection(c) != ESP_OK) break;
            esp_http_client_close(c);
            continue;
        }
        ok = true;
        break;
    }
    if (!ok) { OutErr(r.id, "alihan gagal"); esp_http_client_cleanup(c); return; }
    uint16_t st = (uint16_t)status;
    Out(r.id, K_STATUS, (const uint8_t*)&st, 2);
    static uint8_t rb[1024];
    int idle = 0;
    bool good = true;
    while (!Cancelled(r.id)) {
        int n = esp_http_client_read(c, (char*)rb, sizeof(rb));
        if (n > 0) { idle = 0; if (!Push(r.id, rb, n)) { good = false; break; } continue; }
        if (n == -ESP_ERR_HTTP_EAGAIN && ++idle < 6) continue;
        if (n < 0 && !esp_http_client_is_complete_data_received(c)) good = false;
        break;
    }
    esp_http_client_close(c);
    esp_http_client_cleanup(c);
    if (!Cancelled(r.id)) { if (good) Out(r.id, K_END, nullptr, 0); else OutErr(r.id, "putus"); }
}
#endif

// panjang potongan sinkron dari "?o=..&n=.." (0 bila bukan unduhan sinkron)
int SyncChunkLen(const std::string& u) {
    if (u.find("/sync/mp3/") == std::string::npos && u.find("/sync/lrc/") == std::string::npos) return 0;
    size_t p = u.find("&n=");
    if (p == std::string::npos) return 0;
    int n = atoi(u.c_str() + p + 3);
    return (n > 0 && n <= 32768) ? n : 0;
}

void DoHttp(const Req& r) {
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    if (!http) { OutErr(r.id, "no http"); return; }
    // Unduhan sinkron: tampung SATU potongan penuh di RAM dulu (jaringan cepat, sambungan HP singkat), baru kirim ke CYD lewat UART yang lambat.
    // Sebelumnya soket dibaca pelan-pelan mengikuti UART (~40 KB/s) sehingga jendela TCP terus menutup dan sering macet 10 dtk di tengah potongan.
    int want = (r.op == OP_GET) ? SyncChunkLen(r.url) : 0;
    uint8_t* big = nullptr;
    if (want > 0 && heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) > (size_t)want + 24576)
        big = (uint8_t*)heap_caps_malloc(want, MALLOC_CAP_8BIT);
    http->SetTimeout(big ? 4000 : 10000);
    http->SetHeader("Accept-Encoding", "identity");
    http->SetHeader("User-Agent", "CYD-Dash/1.0");
    if (r.op == OP_POST) http->SetHeader("Content-Type", "application/json");
    auto opened = http->Open(r.op == OP_POST ? "POST" : "GET", r.url);
    if (!opened) { if (big) heap_caps_free(big); OutErr(r.id, "open gagal"); return; }
    if (r.op == OP_POST) {
        if (!r.body.empty()) {
            auto w = http->Write(r.body.data(), r.body.size());
            if (!w) { OutErr(r.id, "write gagal"); http->Close(); return; }
        }
        auto w = http->Write("", 0);
        if (!w) { OutErr(r.id, "write gagal"); http->Close(); return; }
    }
    auto status = http->GetStatusCode();
    if (!status) { if (big) heap_caps_free(big); OutErr(r.id, "status gagal"); http->Close(); return; }
    uint16_t st = (uint16_t)*status;
    if (big && st == 200) {
        int got = 0;
        while (got < want && !Cancelled(r.id)) {
            auto n = http->Read((char*)big + got, want - got);
            if (!n || *n == 0) break;
            got += (int)*n;
        }
        http->Close();
        if (Cancelled(r.id)) { heap_caps_free(big); return; }
        if (got != want) { ESP_LOGW(TAG, "potongan tidak lengkap %d/%d", got, want); heap_caps_free(big); OutErr(r.id, "putus"); return; }
        Out(r.id, K_STATUS, (const uint8_t*)&st, 2);
        bool pushed = Push(r.id, big, want);
        heap_caps_free(big);
        if (!Cancelled(r.id)) { if (pushed) Out(r.id, K_END, nullptr, 0); else OutErr(r.id, "putus"); }
        return;
    }
    if (big) { heap_caps_free(big); big = nullptr; }
#if CYD_HAVE_RAW_HTTP
    if (r.op == OP_GET && (st == 301 || st == 302 || st == 303 || st == 307 || st == 308)) {
        http->Close();
        http.reset();                       // bebaskan RAM sebelum membuka sambungan TLS kedua
        DoRaw(r);
        return;
    }
#endif
    Out(r.id, K_STATUS, (const uint8_t*)&st, 2);
    static uint8_t rb[1024];
    bool ok = true;
    while (!Cancelled(r.id)) {
        auto n = http->Read((char*)rb, sizeof(rb));
        if (!n) { ok = false; break; }
        if (*n == 0) break;
        if (!Push(r.id, rb, (int)*n)) { ok = false; break; }
    }
    http->Close();
    if (!Cancelled(r.id)) { if (ok) Out(r.id, K_END, nullptr, 0); else OutErr(r.id, "putus"); }
}

void Worker(void*) {
    for (;;) {
        xSemaphoreTake(g_wake, portMAX_DELAY);
        for (;;) {
            Req r;
            xSemaphoreTake(g_mu, portMAX_DELAY);
            bool has = g_has_pending;
            if (has) { r = g_pending; g_has_pending = false; }
            xSemaphoreGive(g_mu);
            if (!has) break;
            g_cur_id = r.id;
            g_cancel = false;
            g_credit = kWindow;
            g_sent = 0;
            ESP_LOGI(TAG, "permintaan %d op=%d %s", r.id, r.op, r.url.c_str());
            g_busy = true;
            {
                static bool ht20_done = false;               // kanal 13 lebar 40 MHz (HT40) rawan macet di ESP32-C3; paksa 20 MHz
                if (!ht20_done && r.url.find("/sync/") != std::string::npos) {   // hanya untuk sinkron; streaming YouTube tetap pakai lebar penuh
                    wifi_bandwidth_t bw;
                    if (esp_wifi_get_bandwidth(WIFI_IF_STA, &bw) == ESP_OK && bw != WIFI_BW20)
                        ESP_LOGI(TAG, "lebar Wi-Fi -> HT20: %s", esp_err_to_name(esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW20)));
                    ht20_done = true;
                }
            }
            if (r.op != OP_SETTING) esp_wifi_set_ps(WIFI_PS_NONE);   // Wi-Fi hemat daya (modem sleep) membuat sambungan ke HP gagal "No route to host"; sinkron hanya lancar setelah mode YT mematikannya
            if (r.op == OP_GET && r.url.compare(0, 6, "boxmy:") == 0) {            // "boxmy:/sync/list" -> alamat server HP
                std::string b = CydYt::ServerBase();
                if (b.empty()) { OutErr(r.id, "server HP tidak ditemukan"); g_busy = false; continue; }
                r.url = b + r.url.substr(6);
            }
            if (r.op == OP_SETTING) DoSetting(r); else DoHttp(r);
            g_busy = false;
            // Wi-Fi C3 sesekali "tuli" (113 / potongan macet) sampai di-restart; pindah slot yang me-restart C3 selalu memulihkannya. Lakukan otomatis.
            if (r.op == OP_GET && r.url.find("/sync/") != std::string::npos && g_fail.load() >= 2 && esp_timer_get_time() > 40000000LL) {
                ESP_LOGW(TAG, "Wi-Fi tuli (%d gagal berturut-turut): restart C3 ke mode ringan", g_fail.load());
                vTaskDelay(pdMS_TO_TICKS(300));
                MusicMode::RequestLite();                     // tidak kembali (esp_restart)
            }
        }
    }
}

// ---- screenshot CYD -> Google Drive (aliran: baris RGB565 dari CYD, dikonversi ke BMP 24-bit, base64, POST ke Apps Script) ----
struct ShotRow { uint16_t y; uint8_t half; uint8_t d[320]; };
QueueHandle_t g_shotq = nullptr;
std::atomic<bool> g_shot_run{false};

void ShotAck(uint8_t kind, uint16_t y = 0) {
    uint8_t pl[4] = {0, kind, (uint8_t)(y & 0xFF), (uint8_t)(y >> 8)};
    CydLink::GetInstance().SendNet(pl, (kind == 11 || kind == 13) ? 4 : 2);
}

size_t B64(const uint8_t* in, size_t n, char* out) {      // n kelipatan 3
    static const char t[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((uint32_t)in[i + 1] << 8) | in[i + 2];
        out[o++] = t[(v >> 18) & 63]; out[o++] = t[(v >> 12) & 63]; out[o++] = t[(v >> 6) & 63]; out[o++] = t[v & 63];
    }
    return o;
}

void ShotTask(void*) {
    bool ok = false;
    int why = 9;
    do {
        std::string url = CydSetup::Get("su", ""), tok = CydSetup::Get("sk", "");
        if (url.compare(0, 4, "http") != 0 || tok.empty()) { ESP_LOGW(TAG, "shot: URL/token Sheet kosong"); why = 1; break; }
        auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
        if (!http) { why = 2; break; }
        http->SetTimeout(20000);
        http->SetHeader("Content-Type", "application/json");
        http->SetHeader("User-Agent", "CYD-Dash/1.0");
        if (!http->Open("POST", url)) { ESP_LOGW(TAG, "shot: open gagal, heap %u", (unsigned)esp_get_free_heap_size()); why = 3; break; }
        std::string pre = "{\"token\":\"" + tok + "\",\"shot\":\"";
        if (!http->Write(pre.data(), pre.size())) { why = 4; break; }
        // kepala BMP 54 bita, 320x240, 24 bit, tinggi negatif (baris dari atas)
        uint8_t h[54] = {0};
        const uint32_t pix = 320 * 240 * 3, fsz = 54 + pix;
        h[0] = 'B'; h[1] = 'M';
        h[2] = fsz & 0xFF; h[3] = (fsz >> 8) & 0xFF; h[4] = (fsz >> 16) & 0xFF; h[5] = (fsz >> 24) & 0xFF;
        h[10] = 54; h[14] = 40;
        h[18] = 320 & 0xFF; h[19] = 320 >> 8;
        int32_t hh = -240; memcpy(h + 22, &hh, 4);
        h[26] = 1; h[28] = 24;
        h[34] = pix & 0xFF; h[35] = (pix >> 8) & 0xFF; h[36] = (pix >> 16) & 0xFF; h[37] = (pix >> 24) & 0xFF;
        h[38] = 0x13; h[39] = 0x0B; h[42] = 0x13; h[43] = 0x0B;
        static char out[2700];
        size_t ol = B64(h, 54, out);
        ShotAck(10);                                           // siap: CYD boleh mulai mengirim baris
        ShotRow row;
        int got = 0;
        bool fail = false;
        while (got < 480) {
            if (xQueueReceive(g_shotq, &row, pdMS_TO_TICKS(6000)) != pdTRUE) { fail = true; why = 7; break; }
            uint8_t bgr[480];
            for (int i = 0; i < 160; i++) {
                uint16_t px = row.d[2 * i] | (row.d[2 * i + 1] << 8);
                uint8_t r = (px >> 11) & 31, g = (px >> 5) & 63, b = px & 31;
                bgr[3 * i] = (b << 3) | (b >> 2);
                bgr[3 * i + 1] = (g << 2) | (g >> 4);
                bgr[3 * i + 2] = (r << 3) | (r >> 2);
            }
            if (ol + 640 > sizeof(out)) { if (!http->Write(out, ol)) { fail = true; break; } ol = 0; }
            ol += B64(bgr, 480, out + ol);
            got++;
            if (row.half == 1) ShotAck(11, row.y);
        }
        if (fail) { http->Close(); break; }
        out[ol++] = '"'; out[ol++] = '}';
        if (!http->Write(out, ol)) break;
        if (!http->Write("", 0)) break;
        auto st = http->GetStatusCode();
        ESP_LOGI(TAG, "shot: status %d", st ? (int)*st : -1);
        ok = st && (*st == 200 || *st == 302 || *st == 301 || *st == 303);
        http->Close();
    } while (false);
    if (ok) ShotAck(12); else ShotAck(13, why);
    g_shot_run = false;
    vTaskDelete(nullptr);
}

void ShotRequest(const uint8_t* p, uint16_t n) {
    uint8_t op = p[0];
    if (op == 8) {                                             // mulai
        if (g_shot_run.load()) { ShotAck(13); return; }
        if (!g_shotq) g_shotq = xQueueCreate(8, sizeof(ShotRow));
        xQueueReset(g_shotq);
        g_shot_run = true;
        if (xTaskCreate(ShotTask, "cyd_shot", 8192, nullptr, 3, nullptr) != pdPASS) { g_shot_run = false; ShotAck(13); }
    } else if (op == 9 && n >= 5 + 320) {                      // baris: [9, 0, y(2), half, 320 byte]
        if (!g_shot_run.load() || !g_shotq) return;
        ShotRow r;
        r.y = p[2] | (p[3] << 8); r.half = p[4];
        memcpy(r.d, p + 5, 320);
        xQueueSend(g_shotq, &r, pdMS_TO_TICKS(3000));      // konfirmasi dikirim ShotTask setelah baris diproses (tekanan balik)
    }
}

// ---- Telegram: ambil pesan bot (getUpdates, satu per satu), teruskan ke CYD; maju hanya setelah CYD mengakui (op 6) ----

// ---- FetchText: GET sederhana untuk alat AI (hasil dikembalikan ke LLM) ----
struct FetchJob { const char* url; std::string* out; size_t cap; int timeout; bool ok; SemaphoreHandle_t done; int status = -1; };
void FetchTask(void* a) {
    FetchJob* j = (FetchJob*)a;
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    if (http) {
        http->SetTimeout(j->timeout);
        http->SetHeader("Accept-Encoding", "identity");
        http->SetHeader("User-Agent", "CYD-Dash/1.0");
        if (http->Open("GET", j->url)) {
            auto st = http->GetStatusCode();
            j->status = st ? (int)*st : -2;
            if (st && *st == 200) {
                char buf[512];
                while (j->out->size() < j->cap) {
                    auto r = http->Read(buf, sizeof buf);
                    if (!r || *r <= 0) break;
                    j->out->append(buf, *r);
                }
                j->ok = true;
            }
            http->Close();
        }
    }
    xSemaphoreGive(j->done);
    vTaskDelete(nullptr);
}
struct StreamJob { const char* url; const std::function<bool(const char*, size_t)>* cb; int timeout; bool ok; SemaphoreHandle_t done; int status = -1; };
void StreamTask(void* a) {
    StreamJob* j = (StreamJob*)a;
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    if (http) {
        http->SetTimeout(j->timeout);
        http->SetHeader("Accept-Encoding", "identity");
        http->SetHeader("User-Agent", "CYD-Dash/1.0");
        if (http->Open("GET", j->url)) {
            auto st = http->GetStatusCode();
            j->status = st ? (int)*st : -2;
            if (st && *st == 200) {
                char buf[1024];
                j->ok = true;
                for (;;) {
                    auto r = http->Read(buf, sizeof buf);
                    if (!r || *r <= 0) break;
                    if (!(*j->cb)(buf, (size_t)*r)) break;
                }
            }
            http->Close();
        }
    }
    xSemaphoreGive(j->done);
    vTaskDelete(nullptr);
}
struct HsJob { const char* url; const std::string* body; const std::vector<std::pair<std::string, std::string>>* hdr;
               const std::function<bool(const char*, size_t)>* cb; int timeout; bool ok; SemaphoreHandle_t done; int status = -1; };
void HsTask(void* a) {
    HsJob* j = (HsJob*)a;
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    if (http) {
        http->SetTimeout(j->timeout);
        http->SetHeader("Accept-Encoding", "identity");
        for (auto& h : *j->hdr) http->SetHeader(h.first, h.second);
        if (j->body) http->SetContent(std::string(*j->body));
        if (http->Open(j->body ? "POST" : "GET", j->url)) {
            auto st = http->GetStatusCode();
            j->status = st ? (int)*st : -2;
            if (st && *st >= 200 && *st < 300) {
                char buf[1024];
                j->ok = true;
                for (;;) {
                    auto r = http->Read(buf, sizeof buf);
                    if (!r || *r <= 0) break;
                    if (!(*j->cb)(buf, (size_t)*r)) break;
                }
            }
            http->Close();
        }
    }
    xSemaphoreGive(j->done);
    vTaskDelete(nullptr);
}
struct PostJob { const char* url; const std::string* body; int timeout; bool ok; SemaphoreHandle_t done; };
void PostTask(void* a) {
    PostJob* j = (PostJob*)a;
    auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
    if (http) {
        http->SetTimeout(j->timeout);
        http->SetHeader("Content-Type", "application/json");
        http->SetHeader("User-Agent", "CYD-Dash/1.0");
        if (http->Open("POST", j->url)) {
            if (http->Write(j->body->data(), j->body->size()) && http->Write("", 0)) {
                auto st = http->GetStatusCode();
                j->ok = st && (*st == 200 || *st == 302 || *st == 301 || *st == 303);
            }
            http->Close();
        }
    }
    xSemaphoreGive(j->done);
    vTaskDelete(nullptr);
}
struct GfJob { const char* url; std::string* out; size_t cap; int timeout; bool ok; SemaphoreHandle_t done; int status = -1; };
void GfTask(void* a) {
    GfJob* j = (GfJob*)a;
#if CYD_HAVE_RAW_HTTP
    esp_http_client_config_t cfg = {};
    cfg.url = j->url;
    cfg.timeout_ms = j->timeout;
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    cfg.buffer_size = 2048;
    cfg.buffer_size_tx = 1024;
    cfg.user_agent = "CYD-Dash/1.0";
    esp_http_client_handle_t c = esp_http_client_init(&cfg);
    if (c) {
        int status = 0;
        bool ok = false;
        for (int hop = 0; hop < 6; hop++) {
            if (esp_http_client_open(c, 0) != ESP_OK) break;
            esp_http_client_fetch_headers(c);
            status = esp_http_client_get_status_code(c);
            if (status >= 300 && status < 400) {
                if (esp_http_client_set_redirection(c) != ESP_OK) break;
                esp_http_client_close(c);
                continue;
            }
            ok = (status == 200);
            break;
        }
        j->status = status;
        if (ok) {
            char buf[512];
            while (j->out->size() < j->cap) {
                int n = esp_http_client_read(c, buf, sizeof buf);
                if (n <= 0) break;
                j->out->append(buf, n);
            }
            j->ok = true;
        }
        esp_http_client_close(c);
        esp_http_client_cleanup(c);
    }
#endif
    xSemaphoreGive(j->done);
    vTaskDelete(nullptr);
}
// pesan Telegram terakhir (untuk alat AI "baca pesan"); dua tugas mengaksesnya
std::mutex g_inbox_mu;
std::vector<std::string> g_inbox;
uint32_t g_inbox_last = 0;
void InboxPush(uint32_t id, const std::string& line) {
    std::lock_guard<std::mutex> lk(g_inbox_mu);
    if (id && id == g_inbox_last) return;
    g_inbox_last = id;
    g_inbox.push_back(line.size() > 200 ? line.substr(0, 200) : line);
    if (g_inbox.size() > 8) g_inbox.erase(g_inbox.begin());
}
// kirim perintah ke Apps Script (foto -> edit, /gambar -> buat gambar); hasilnya dikirim Apps Script ke Telegram
void AppsCmd(const char* field, const std::string& val, const char* field2 = nullptr, const std::string& val2 = "") {
    std::string url = CydSetup::Get("su", ""), tok = CydSetup::Get("sk", "");
    if (url.compare(0, 4, "http") != 0 || tok.empty()) return;
    cJSON* o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "token", tok.c_str());
    cJSON_AddStringToObject(o, field, val.c_str());
    if (field2) cJSON_AddStringToObject(o, field2, val2.c_str());
    char* js = cJSON_PrintUnformatted(o);
    std::string body = js ? js : "{}";
    if (js) cJSON_free(js);
    cJSON_Delete(o);
    CydNet::PostJson(url.c_str(), body, 12000);
}
std::atomic<uint32_t> g_tg_ack{0};
void TgTask(void*) {
    vTaskDelay(pdMS_TO_TICKS(30000));
    static char body[6144];
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(10000));
        std::string tok = CydSetup::Get("tt", "");
        if (tok.empty()) continue;
        if (g_busy.load() || g_shot_run.load()) continue;
        if (Application::GetInstance().GetDeviceState() != kDeviceStateIdle) continue;   // jangan ganggu percakapan AI
        if (Application::GetInstance().IsAudioUrlPlaying() || MusicMode::Active()) continue;   // saat lagu/film jalan, jangan rebut WiFi (suara putus-putus)
        uint32_t ack = g_tg_ack.load();
        char url[256];
        if (ack > 0) snprintf(url, sizeof(url), "https://api.telegram.org/bot%s/getUpdates?limit=1&timeout=0&offset=%u", tok.c_str(), (unsigned)(ack + 1));
        else snprintf(url, sizeof(url), "https://api.telegram.org/bot%s/getUpdates?limit=1&timeout=0", tok.c_str());
        int n = 0;
        {
            auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
            if (!http) continue;
            http->SetTimeout(8000);
            http->SetHeader("Accept-Encoding", "identity");
            http->SetHeader("User-Agent", "CYD-Dash/1.0");
            if (!http->Open("GET", url)) continue;
            auto st = http->GetStatusCode();
            if (!st || *st != 200) { ESP_LOGW(TAG, "telegram status %d", st ? (int)*st : -1); http->Close(); continue; }
            while (n < (int)sizeof(body) - 1) {
                auto r = http->Read(body + n, sizeof(body) - 1 - n);
                if (!r || *r <= 0) break;
                n += *r;
            }
            http->Close();
        }
        body[n] = 0;
        cJSON* root = cJSON_Parse(body);
        if (!root) continue;
        cJSON* first = cJSON_GetArrayItem(cJSON_GetObjectItem(root, "result"), 0);
        if (first) {
            cJSON* uid = cJSON_GetObjectItem(first, "update_id");
            cJSON* msg = cJSON_GetObjectItem(first, "message");
            uint32_t id = cJSON_IsNumber(uid) ? (uint32_t)uid->valuedouble : 0;
            if (id) {
                std::string text, name, photo_id, photo_cap, vid_id;
                bool allowed = true;
                if (msg) {
                    cJSON* t = cJSON_GetObjectItem(msg, "text");
                    cJSON* fn = cJSON_GetObjectItem(cJSON_GetObjectItem(msg, "from"), "first_name");
                    cJSON* ch = cJSON_GetObjectItem(cJSON_GetObjectItem(msg, "chat"), "id");
                    text = cJSON_IsString(t) ? t->valuestring : "[bukan teks]";
                    cJSON* ph = cJSON_GetObjectItem(msg, "photo");
                    cJSON* cap = cJSON_GetObjectItem(msg, "caption");
                    if (cJSON_IsArray(ph) && cJSON_GetArraySize(ph) > 0) {
                        cJSON* big = cJSON_GetArrayItem(ph, cJSON_GetArraySize(ph) - 1);
                        cJSON* fid = cJSON_GetObjectItem(big, "file_id");
                        photo_id = cJSON_IsString(fid) ? fid->valuestring : "";
                        photo_cap = cJSON_IsString(cap) ? cap->valuestring : "";
                        text = "[foto] " + photo_cap;
                    }
                    if (photo_id.empty()) {                          // video (juga animasi / video bulat / dokumen video) -> antrean hitung trafik (Colab YOLO)
                        cJSON* v = cJSON_GetObjectItem(msg, "video");
                        if (!v) v = cJSON_GetObjectItem(msg, "animation");
                        if (!v) v = cJSON_GetObjectItem(msg, "video_note");
                        if (!v) {
                            cJSON* d = cJSON_GetObjectItem(msg, "document");
                            cJSON* mt = d ? cJSON_GetObjectItem(d, "mime_type") : nullptr;
                            if (d && cJSON_IsString(mt) && strncmp(mt->valuestring, "video/", 6) == 0) v = d;
                        }
                        cJSON* vf = v ? cJSON_GetObjectItem(v, "file_id") : nullptr;
                        if (cJSON_IsString(vf)) {
                            vid_id = vf->valuestring;
                            photo_cap = cJSON_IsString(cap) ? cap->valuestring : "";
                            text = "[video] " + photo_cap;
                        }
                    }
                    name = cJSON_IsString(fn) ? fn->valuestring : "";
                    std::string tc = CydSetup::Get("tc", "");
                    if (!tc.empty() && cJSON_IsNumber(ch) && atoll(tc.c_str()) != (long long)ch->valuedouble) allowed = false;
                }
                if (!msg || !allowed) {
                    g_tg_ack = id;                                   // bukan untuk kita: lewati
                } else if (!photo_id.empty()) {
                    InboxPush(id, "[foto] " + photo_cap);
                    g_tg_ack = id;                                   // foto + keterangan: diedit AI lewat Apps Script
                    AppsCmd("edit", photo_id, "caption", photo_cap.empty() ? std::string("perbaiki dan percantik gambar ini") : photo_cap);
                } else if (!vid_id.empty()) {
                    InboxPush(id, "[video] " + photo_cap);
                    g_tg_ack = id;                                   // video: masuk antrean, diproses notebook Colab (hitung kendaraan)
                    AppsCmd("video", vid_id, "caption", photo_cap);
                } else if (text.rfind("/buku", 0) == 0 && text.size() > 6) {
                    InboxPush(id, "[buku] " + text.substr(0, 60));
                    g_tg_ack = id;                                   // e-book dari link atau teks
                    AppsCmd("buku", text.substr(5));                 // lewat antrean Apps Script; server HP mengambilnya sendiri
                } else if (text.rfind("/gambar ", 0) == 0 && text.size() > 8) {
                    InboxPush(id, text);
                    g_tg_ack = id;                                   // "/gambar kucing astronot": dibuat AI
                    AppsCmd("gambar", text.substr(8));
                } else {
                    InboxPush(id, name.empty() ? text : name + ": " + text);
                    std::string line = name.empty() ? text : name + ": " + text;
                    if (line.size() > 150) line.resize(150);
                    uint8_t pl[4 + 150];
                    pl[0] = id & 0xFF; pl[1] = (id >> 8) & 0xFF; pl[2] = (id >> 16) & 0xFF; pl[3] = (id >> 24) & 0xFF;
                    memcpy(pl + 4, line.data(), line.size());
                    CydLink::GetInstance().SendTg(pl, (uint16_t)(4 + line.size()));
                }
            }
        }
        cJSON_Delete(root);
    }
}

}  // namespace

void CydNet::OnRequest(const uint8_t* p, uint16_t n) {
    if (n < 2) return;
    uint8_t op = p[0], id = p[1];
    if (op == 8 || op == 9) { ShotRequest(p, n); return; }
    if (op == 6) {                                           // CYD mengakui pesan Telegram: [6, 0, id(4)]
        if (n >= 6) { uint32_t v = p[2] | (p[3] << 8) | (p[4] << 16) | ((uint32_t)p[5] << 24); if (v > g_tg_ack.load()) g_tg_ack = v; }
        return;
    }
    if (op == OP_CREDIT) {
        if (n >= 4 && id == g_cur_id.load()) {
            if (n >= 6) {                                      // kredit kumulatif: total byte yang sudah dikonsumsi CYD. Paket yang hilang pulih oleh paket berikutnya.
                uint32_t tot = (uint32_t)p[2] | ((uint32_t)p[3] << 8) | ((uint32_t)p[4] << 16) | ((uint32_t)p[5] << 24);
                int32_t out = (int32_t)(g_sent.load() - tot);
                if (out < 0) out = 0;
                int cr = kWindow - out;
                g_credit = cr < 0 ? 0 : cr;
            } else {
                int v = p[2] | (p[3] << 8);
                int cur = g_credit.load();
                g_credit = cur + v > kWindow ? kWindow : cur + v;
            }
        }
        return;
    }
    if (op == OP_CANCEL) {
        if (id == g_cur_id.load()) g_cancel = true;
        return;
    }
    if (op != OP_GET && op != OP_POST && op != OP_SETTING) return;
    Req r;
    r.op = op; r.id = id;
    const char* s = (const char*)p + 2;
    size_t rem = n - 2;
    size_t ul = strnlen(s, rem);
    r.url.assign(s, ul);
    if (op == OP_POST && ul + 1 < rem) r.body.assign(s + ul + 1, rem - ul - 1);
    xSemaphoreTake(g_mu, portMAX_DELAY);
    g_pending = r; g_has_pending = true;
    xSemaphoreGive(g_mu);
    g_cancel = true;                         // hentikan permintaan yang sedang berjalan agar yang baru jalan
    xSemaphoreGive(g_wake);
}

bool CydNet::GetFollow(const char* url, std::string& out, size_t cap, int timeout_ms) {
    if (esp_get_free_heap_size() < 45000) { ESP_LOGW(TAG, "GetFollow: RAM kurang (%u byte bebas)", (unsigned)esp_get_free_heap_size()); return false; }
    out.clear();
    GfJob j{url, &out, cap, timeout_ms, false, xSemaphoreCreateBinary()};
    if (!j.done) return false;
    if (xTaskCreate(GfTask, "cyd_gf", 8192, &j, 3, nullptr) != pdPASS) { vSemaphoreDelete(j.done); return false; }
    xSemaphoreTake(j.done, portMAX_DELAY);
    vSemaphoreDelete(j.done);
    if (!j.ok) ESP_LOGW(TAG, "GetFollow gagal: status %d", j.status);
    return j.ok;
}

std::string CydNet::RecentMessages() {
    std::lock_guard<std::mutex> lk(g_inbox_mu);
    std::string o;
    for (auto& m : g_inbox) { o += m; o += "\n"; }
    return o.empty() ? std::string("Belum ada pesan Telegram baru.") : o;
}

bool CydNet::Busy() { return g_busy.load() || g_shot_run.load(); }

bool CydNet::PostJson(const char* url, const std::string& body, int timeout_ms) {
    if (esp_get_free_heap_size() < 45000) return false;
    PostJob j{url, &body, timeout_ms, false, xSemaphoreCreateBinary()};
    if (!j.done) return false;
    if (xTaskCreate(PostTask, "cyd_post", 8192, &j, 3, nullptr) != pdPASS) { vSemaphoreDelete(j.done); return false; }
    xSemaphoreTake(j.done, portMAX_DELAY);
    vSemaphoreDelete(j.done);
    return j.ok;
}

bool CydNet::FetchText(const char* url, std::string& out, size_t cap, int timeout_ms) {
    if (esp_get_free_heap_size() < 45000) { ESP_LOGW(TAG, "FetchText: RAM kurang (%u byte bebas)", (unsigned)esp_get_free_heap_size()); return false; }
    out.clear();
    FetchJob j{url, &out, cap, timeout_ms, false, xSemaphoreCreateBinary()};
    if (!j.done) return false;
    if (xTaskCreate(FetchTask, "cyd_fetch", 8192, &j, 3, nullptr) != pdPASS) { vSemaphoreDelete(j.done); return false; }
    xSemaphoreTake(j.done, portMAX_DELAY);
    vSemaphoreDelete(j.done);
    if (!j.ok) ESP_LOGW(TAG, "FetchText gagal: status %d (%s)", j.status, url);
    return j.ok;
}

bool CydNet::HttpStream(const char* url, const std::string* post_body, const std::vector<std::pair<std::string, std::string>>& headers,
                        const std::function<bool(const char*, size_t)>& cb, int timeout_ms, int* status_out) {
    if (status_out) *status_out = -1;
    if (esp_get_free_heap_size() < 45000) { ESP_LOGW(TAG, "HttpStream: RAM kurang (%u byte bebas)", (unsigned)esp_get_free_heap_size()); return false; }
    HsJob j{url, post_body, &headers, &cb, timeout_ms, false, xSemaphoreCreateBinary()};
    if (!j.done) return false;
    if (xTaskCreate(HsTask, "cyd_hs", 8192, &j, 3, nullptr) != pdPASS) { vSemaphoreDelete(j.done); return false; }
    xSemaphoreTake(j.done, portMAX_DELAY);
    vSemaphoreDelete(j.done);
    if (status_out) *status_out = j.status;
    if (!j.ok) ESP_LOGW(TAG, "HttpStream gagal: status %d (RAM bebas %u)", j.status, (unsigned)esp_get_free_heap_size());
    return j.ok;
}

bool CydNet::FetchStream(const char* url, const std::function<bool(const char*, size_t)>& cb, int timeout_ms) {
    if (esp_get_free_heap_size() < 45000) { ESP_LOGW(TAG, "FetchStream: RAM kurang (%u byte bebas)", (unsigned)esp_get_free_heap_size()); return false; }
    StreamJob j{url, &cb, timeout_ms, false, xSemaphoreCreateBinary()};
    if (!j.done) return false;
    if (xTaskCreate(StreamTask, "cyd_stream", 8192, &j, 3, nullptr) != pdPASS) { vSemaphoreDelete(j.done); return false; }
    xSemaphoreTake(j.done, portMAX_DELAY);
    vSemaphoreDelete(j.done);
    if (!j.ok) ESP_LOGW(TAG, "FetchStream gagal: status %d (%s)", j.status, url);
    return j.ok;
}

void CydNet::Init() {
    if (g_task) return;
    g_mu = xSemaphoreCreateMutex();
    g_wake = xSemaphoreCreateBinary();
    xTaskCreate(Worker, "cyd_net", 8192, nullptr, 3, &g_task);
    xTaskCreate(TgTask, "cyd_tg", 8192, nullptr, 2, nullptr);
    CydLink::GetInstance().SetNetCallback([](const uint8_t* p, uint16_t n) { CydNet::OnRequest(p, n); });
}
