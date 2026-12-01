#include "cyd_yt.h"
#include "cyd_net.h"
#include "cyd_setup.h"
#include "yt_scan.h"
#include "application.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <vector>
#include <cctype>
#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

namespace {
const char* TAG = "CydYt";
const char* kDefaultInstances[] = {
    "https://api.piped.private.coffee", "https://pipedapi.ducks.party", "https://pipedapi.adminforge.de",
    "https://pipedapi.leptons.xyz", "https://pipedapi.tokhmi.xyz", "https://pipedapi.kavin.rocks",   // kavin.rocks menjawab 525 (asal mati) saat dites 2026-12-01
};
int g_start = 0;                                          // instance yang terakhir berhasil, dicoba lebih dulu

std::string UrlEnc(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string o;
    for (unsigned char c : s) {
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
        else if (c == ' ') o += '+';
        else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
    }
    return o;
}
bool IsId(const std::string& s) {
    if (s.size() != 11) return false;
    for (char c : s) if (!(isalnum((unsigned char)c) || c == '-' || c == '_')) return false;
    return true;
}
std::string IdFromQuery(const std::string& q) {           // link youtu.be/ID, youtube.com/watch?v=ID, atau ID polos
    size_t p = q.find("v=");
    if (p != std::string::npos && q.find("youtube") != std::string::npos && p + 13 <= q.size()) { std::string id = q.substr(p + 2, 11); if (IsId(id)) return id; }
    p = q.find("youtu.be/");
    if (p != std::string::npos && p + 20 <= q.size()) { std::string id = q.substr(p + 9, 11); if (IsId(id)) return id; }
    return IsId(q) ? q : "";
}
std::vector<std::string> Instances() {
    std::vector<std::string> v;
    std::string cfg = CydSetup::Get("yt", "");              // daftar sendiri dipisah koma/spasi (opsional)
    size_t i = 0;
    while (i < cfg.size()) {
        while (i < cfg.size() && (cfg[i] == ',' || cfg[i] == ' ' || cfg[i] == ';')) i++;
        size_t j = i;
        while (j < cfg.size() && cfg[j] != ',' && cfg[j] != ' ' && cfg[j] != ';') j++;
        if (j > i) { std::string u = cfg.substr(i, j - i); while (!u.empty() && u.back() == '/') u.pop_back(); if (u.compare(0, 4, "http") == 0) v.push_back(u); }
        i = j;
    }
    if (v.empty()) for (auto* d : kDefaultInstances) v.push_back(d);
    return v;
}
}  // namespace

namespace {
std::atomic<bool> g_busy{false};

// Cari + ambil URL audio. Dipanggil saat perangkat idle (RAM lebih lega daripada di tengah percakapan).
bool Resolve(const std::string& query, std::string& audio_url, std::string& title) {
    int64_t t0 = esp_timer_get_time();
    auto left = [&]() { return 45000 - (int)((esp_timer_get_time() - t0) / 1000); };
    std::vector<std::string> inst = Instances();
    std::string id = IdFromQuery(query);
    for (size_t k = 0; k < inst.size() && left() > 5000; k++) {
        const std::string& base = inst[(g_start + k) % inst.size()];
        if (id.empty()) {
            std::string js;
            for (const char* filter : {"music_songs", "videos"}) {
                std::string url = base + "/search?q=" + UrlEnc(query) + "&filter=" + filter;
                js.clear();
                if (!CydNet::FetchText(url.c_str(), js, 7000, left() < 8000 ? left() : 8000)) break;
                if (YtScan::FirstWatch(js, id, title)) break;
                ESP_LOGW(TAG, "hasil cari kosong (filter %s) di %s", filter, base.c_str());
            }
            if (id.empty()) { ESP_LOGW(TAG, "cari gagal di %s", base.c_str()); continue; }
        }
        YtScan::AudioScanner sc;
        std::string url = base + "/streams/" + id;
        int to = left() < 15000 ? left() : 15000;
        CydNet::FetchStream(url.c_str(), [&](const char* p, size_t n) { return sc.Feed(p, n); }, to);
        if (sc.Found()) {
            g_start = (int)((g_start + k) % inst.size());
            ESP_LOGI(TAG, "audio %s ketemu di %s (URL %u byte)", id.c_str(), base.c_str(), (unsigned)sc.Url().size());
            audio_url = sc.Url();
            return true;
        }
        ESP_LOGW(TAG, "stream audio tidak ketemu di %s", base.c_str());
    }
    return false;
}

void YtTask(void* arg) {
    std::string* q = static_cast<std::string*>(arg);
    Application& app = Application::GetInstance();
    if (app.IsAudioUrlPlaying()) app.StopAudioUrl();
    std::string url, title;
    bool idle = app.EndConversationAndWaitIdle(25000);        // tunggu Boxmy selesai bicara; RAM lebih lega saat idle
    if (idle) app.SuspendWakeWord(true);                       // model wake word memakan puluhan KB RAM: lepas dulu selama HTTPS
    ESP_LOGI(TAG, "mulai cari \"%s\" (idle=%d, RAM bebas %u)", q->c_str(), (int)idle, (unsigned)esp_get_free_heap_size());
    if (idle && Resolve(*q, url, title)) {
        app.PlayAudioUrl(url);
    } else {
        if (idle) app.SuspendWakeWord(false);
        app.Schedule([]() { Application::GetInstance().Alert("YouTube", "Gagal: layanan Piped tidak menjawab atau lagu tidak ditemukan", "sad"); });
    }
    delete q;
    g_busy = false;
    vTaskDelete(nullptr);
}
}  // namespace

std::string CydYt::Play(const std::string& query) {
    if (query.empty()) return "Judul lagu kosong";
    bool exp = false;
    if (!g_busy.compare_exchange_strong(exp, true)) return "Masih mencari lagu sebelumnya";
    auto* q = new std::string(query);
    if (xTaskCreate(YtTask, "yt_resolve", 8192, q, 2, nullptr) != pdPASS) { delete q; g_busy = false; return "Gagal memulai pencarian (RAM kurang)"; }
    return "Oke. Pencarian dimulai setelah kamu selesai bicara; lagu mulai sekitar 5 sampai 15 detik kemudian. Beri tahu user bahwa lagunya sedang dicari.";
}

bool CydYt::Busy() { return g_busy.load(); }

void CydYt::Stop() { Application::GetInstance().StopAudioUrl(); }
