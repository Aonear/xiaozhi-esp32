#include "cyd_yt.h"
#include "cyd_net.h"
#include "cyd_setup.h"
#include "yt_scan.h"
#include "application.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <vector>
#include <cctype>

namespace {
const char* TAG = "CydYt";
const char* kDefaultInstances[] = {
    "https://pipedapi.kavin.rocks", "https://api.piped.private.coffee", "https://pipedapi.ducks.party",
    "https://pipedapi.adminforge.de", "https://pipedapi.leptons.xyz", "https://pipedapi.tokhmi.xyz",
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

std::string CydYt::Play(const std::string& query) {
    if (query.empty()) return "Judul lagu kosong";
    Application& app = Application::GetInstance();
    if (app.IsAudioUrlPlaying()) app.StopAudioUrl();
    int64_t t0 = esp_timer_get_time();
    auto left = [&]() { return 22000 - (int)((esp_timer_get_time() - t0) / 1000); };
    std::vector<std::string> inst = Instances();
    std::string id = IdFromQuery(query), title;
    for (size_t k = 0; k < inst.size() && left() > 4000; k++) {
        const std::string& base = inst[(g_start + k) % inst.size()];
        if (id.empty()) {
            std::string js;
            for (const char* filter : {"music_songs", "videos"}) {
                std::string url = base + "/search?q=" + UrlEnc(query) + "&filter=" + filter;
                js.clear();
                if (!CydNet::FetchText(url.c_str(), js, 7000, left() < 7000 ? left() : 7000)) break;
                if (YtScan::FirstWatch(js, id, title)) break;
            }
            if (id.empty()) { ESP_LOGW(TAG, "cari gagal di %s", base.c_str()); continue; }
        }
        YtScan::AudioScanner sc;
        std::string url = base + "/streams/" + id;
        int to = left() < 14000 ? left() : 14000;
        CydNet::FetchStream(url.c_str(), [&](const char* p, size_t n) { return sc.Feed(p, n); }, to);
        if (sc.Found()) {
            g_start = (int)((g_start + k) % inst.size());
            ESP_LOGI(TAG, "putar %s (%u byte URL) dari %s", id.c_str(), (unsigned)sc.Url().size(), base.c_str());
            app.PlayAudioUrl(sc.Url());
            return title.empty() ? "Memutar lagu yang diminta. Mulai beberapa detik setelah percakapan selesai." : "Memutar: " + title + ". Mulai beberapa detik setelah percakapan selesai.";
        }
        ESP_LOGW(TAG, "stream audio tidak ketemu di %s", base.c_str());
        if (IdFromQuery(query).empty()) { /* id hasil cari tetap dipakai di instance berikut */ }
    }
    return "Gagal: layanan Piped tidak menjawab atau lagu tidak ditemukan. Coba lagi nanti.";
}

void CydYt::Stop() { Application::GetInstance().StopAudioUrl(); }
