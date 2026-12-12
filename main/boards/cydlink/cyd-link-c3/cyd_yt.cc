#include "cyd_yt.h"
#include "cyd_net.h"
#include "cyd_link.h"
#include "cyd_setup.h"
#include "yt_scan.h"
#include "application.h"
#include "board.h"
#include "display.h"
#include "music_mode.h"
#include <deque>
#include <algorithm>
#include <freertos/semphr.h>

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <esp_system.h>
#include <vector>
#include <cctype>
#include <cstring>
#include <cstdlib>
#include <cJSON.h>
#include <esp_netif.h>
#include <atomic>
#include <lwip/sockets.h>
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

std::string NormBase(std::string ys) {
    if (ys.compare(0, 4, "http") != 0) ys = "http://" + ys;
    if (ys.find(':', 7) == std::string::npos) ys += ":8787";
    while (!ys.empty() && ys.back() == '/') ys.pop_back();
    return ys;
}

// Dengarkan siaran UDP dari server ("BOXMY1 <port>" di port 8788); alamat pengirim = alamat server.
std::string g_found;                                      // alamat server yang terakhir ditemukan
std::string Discover(int wait_ms) {
    int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (s < 0) return "";
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in a = {};
    a.sin_family = AF_INET;
    a.sin_port = htons(8788);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(s, (sockaddr*)&a, sizeof a) != 0) { close(s); return ""; }
    timeval tv = {wait_ms / 1000, (wait_ms % 1000) * 1000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    char buf[48];
    sockaddr_in from = {};
    socklen_t fl = sizeof from;
    std::string out;
    int n = recvfrom(s, buf, sizeof buf - 1, 0, (sockaddr*)&from, &fl);
    if (n > 7) {
        buf[n] = 0;
        int port = 0;
        if (strncmp(buf, "BOXMY1 ", 7) == 0) port = atoi(buf + 7);
        if (port > 0) {
            char ip[20];
            inet_ntoa_r(from.sin_addr, ip, sizeof ip);
            out = std::string("http://") + ip + ":" + std::to_string(port);
        }
    }
    close(s);
    return out;
}

std::string Gateway() {
    esp_netif_t* nif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip;
    if (nif && esp_netif_get_ip_info(nif, &ip) == ESP_OK && ip.gw.addr) {
        char b[24];
        snprintf(b, sizeof b, IPSTR, IP2STR(&ip.gw));
        return std::string("http://") + b + ":8787";
    }
    return "";
}

// Tanya server satu alamat; hasilnya alamat aliran audio WebM di server itu.
bool AskServer(const std::string& base, const std::string& query, std::string& audio_url, std::string& title) {
    std::string js;
    std::string url = base + "/find?q=" + UrlEnc(query);
    ESP_LOGI(TAG, "tanya server %s", base.c_str());
    if (!CydNet::FetchText(url.c_str(), js, 2000, 40000)) return false;
    cJSON* root = cJSON_Parse(js.c_str());
    if (!root) return false;
    cJSON* id = cJSON_GetObjectItem(root, "id");
    cJSON* ti = cJSON_GetObjectItem(root, "title");
    bool ok = cJSON_IsString(id) && id->valuestring && id->valuestring[0];
    if (ok) {
        audio_url = base + "/a/" + id->valuestring;
        if (cJSON_IsString(ti) && ti->valuestring) title = ti->valuestring;
    }
    cJSON_Delete(root);
    return ok;
}

// Urutan: alamat manual (kunci "ys") > siaran server di WiFi ini > alamat terakhir yang berhasil > gateway (hotspot HP).
bool ResolveViaServer(const std::string& query, std::string& audio_url, std::string& title) {
    std::vector<std::string> cand;
    auto add = [&](const std::string& b) {
        if (b.empty()) return;
        for (auto& c : cand) if (c == b) return;
        cand.push_back(b);
    };
    std::string ys = CydSetup::Get("ys", "");
    if (!ys.empty()) add(NormBase(ys));
    add(g_found);
    add(Gateway());                                        // hotspot HP: server ada di alamat gateway (tanpa siaran UDP, hemat baterai)
    for (auto& b : cand) {
        if (AskServer(b, query, audio_url, title)) { g_found = b; return true; }
    }
    cand.clear();
    std::string d = Discover(3500);                        // terakhir: siaran UDP (hanya bila server dijalankan dengan BOXMY_BEACON=1)
    if (!d.empty()) { ESP_LOGI(TAG, "server ditemukan lewat siaran: %s", d.c_str()); add(d); }
    for (auto& b : cand) {
        if (AskServer(b, query, audio_url, title)) { g_found = b; return true; }
    }
    return false;
}

// Cari server HP yang hidup (untuk sinkron lagu ke slot 2): "ys" > terakhir berhasil > gateway > siaran UDP. Dites lewat /ping.
std::string FindServerBase() {
    // Alamat yang sudah terbukti hidup dipakai ulang tanpa /ping baru: /ping gagal bila RAM < 45 KB (saat sinkron RAM sekitar 41-44 KB),
    // sehingga tiap potongan unduhan ditolak "server tidak ditemukan".
    static int64_t ok_us = 0;
    int64_t now_us = esp_timer_get_time();
    if (!g_found.empty() && (now_us - ok_us < 120000000LL || esp_get_free_heap_size() < 46000)) return g_found;
    std::vector<std::string> cand;
    auto add = [&](const std::string& b) {
        if (b.empty()) return;
        for (auto& c : cand) if (c == b) return;
        cand.push_back(b);
    };
    std::string ys = CydSetup::Get("ys", "");
    if (!ys.empty()) add(NormBase(ys));
    add(g_found);
    add(Gateway());
    for (int pass = 0; pass < 2; pass++) {
        for (auto& b : cand) {
            std::string js;
            if (CydNet::FetchText((b + "/ping").c_str(), js, 64, 4000)) { g_found = b; ok_us = now_us; return b; }
        }
        if (pass == 1) break;
        cand.clear();
        std::string d = Discover(3500);
        if (d.empty()) break;
        add(d);
    }
    return "";
}

// ---- Jalur langsung ke YouTube (InnerTube), tanpa server perantara ----
// Dites di HP 2026-12-02: klien IOS dan ANDROID memberi alamat audio langsung (itag 251, WebM/Opus); ANDROID_VR minta login;
// googlevideo menolak HTTP polos (403), jadi semua langkah HTTPS.
std::string JsonEsc(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
        else if (c < 0x20) o += ' ';
        else o += (char)c;
    }
    return o;
}

bool DirectSearch(const std::string& query, std::string& id, std::string& title) {
    std::string body = "{\"context\":{\"client\":{\"clientName\":\"WEB\",\"clientVersion\":\"2.20250925.01.00\",\"hl\":\"en\"}},\"query\":\"" +
                       JsonEsc(query) + "\",\"params\":\"EgIQAQ%3D%3D\"}";
    YtScan::SearchScanner sc;
    int st = 0;
    for (int attempt = 0; attempt < 2; attempt++) {           // sambungan gagal (status -1, mis. DNS/timeout sesaat): ulangi sekali
        CydNet::HttpStream("https://www.youtube.com/youtubei/v1/search?prettyPrint=false", &body,
                           {{"Content-Type", "application/json"}, {"User-Agent", "Mozilla/5.0 (Linux; Android 14) AppleWebKit/537.36 Chrome/131.0 Mobile Safari/537.36"}},
                           [&](const char* p, size_t n) { return sc.Feed(p, n); }, 20000, &st);
        if (sc.Found() || st != -1) break;
        ESP_LOGW(TAG, "cari langsung: sambungan gagal, ulangi");
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
    if (!sc.Found()) { ESP_LOGW(TAG, "cari langsung: tidak ada hasil (status %d)", st); return false; }
    id = sc.Id();
    title = sc.Title();
    ESP_LOGI(TAG, "cari langsung: %s \"%s\"", id.c_str(), title.c_str());
    return true;
}

bool DirectPlayer(const std::string& id, std::string& audio_url) {
    audio_url.clear();
    struct Cl { const char* name; const char* client; const char* ua; const char* cn; const char* cv; bool vr; };
    // ANDROID_VR tidak butuh PO token (yt-dlp: "Not required"); IOS/ANDROID butuh GVS PO token, jadi hanya cadangan.
    // Versi 1.65.10 dipakai yt-dlp setelah 1.71.x kadang hanya memberi itag 18 (tanpa audio terpisah); ulangi bila begitu.
    static const Cl kCl[] = {
        {"ANDROID_VR", "{\"clientName\":\"ANDROID_VR\",\"clientVersion\":\"1.65.10\",\"deviceMake\":\"Oculus\",\"deviceModel\":\"Quest 3\",\"osName\":\"Android\",\"osVersion\":\"12L\",\"androidSdkVersion\":32,\"hl\":\"en\"}",
         "com.google.android.apps.youtube.vr.oculus/1.65.10 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip", "28", "1.65.10", true},
        {"IOS", "{\"clientName\":\"IOS\",\"clientVersion\":\"20.10.4\",\"deviceMake\":\"Apple\",\"deviceModel\":\"iPhone16,2\",\"osName\":\"iPhone\",\"osVersion\":\"18.3.2.22D82\",\"hl\":\"en\"}",
         "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)", "5", "20.10.4", false},
        {"ANDROID", "{\"clientName\":\"ANDROID\",\"clientVersion\":\"20.10.38\",\"osName\":\"Android\",\"osVersion\":\"14\",\"androidSdkVersion\":34,\"hl\":\"en\"}",
         "com.google.android.youtube/20.10.38 (Linux; U; Android 14) gzip", "3", "20.10.38", false},
    };
    int found = 0;
    for (const Cl& c : kCl) {
        std::string body = std::string("{\"context\":{\"client\":") + c.client + "},\"videoId\":\"" + id + "\",\"contentCheckOk\":true,\"racyCheckOk\":true}";
        YtScan::PlayerScanner sc;
        int st = 0;
        const int max_try = c.vr ? 3 : 2;
        for (int attempt = 0; attempt < max_try; attempt++) {
            sc = YtScan::PlayerScanner();
            CydNet::HttpStream("https://www.youtube.com/youtubei/v1/player?prettyPrint=false", &body,
                               {{"Content-Type", "application/json"}, {"User-Agent", c.ua}, {"X-YouTube-Client-Name", c.cn}, {"X-YouTube-Client-Version", c.cv}},
                               [&](const char* p, size_t n) { return sc.Feed(p, n); }, 20000, &st);
            if (sc.Found()) break;
            ESP_LOGW(TAG, "klien %s: audio tidak ada (HTTP %d, playability=%s, itag=%s)%s", c.name, st, sc.Status().c_str(), sc.Itags().c_str(),
                     attempt + 1 < max_try ? ", ulangi" : "");
            if (!(st == -1 || c.vr)) break;                       // hanya sambungan gagal / respons VR bolak-balik yang layak diulang
            vTaskDelay(pdMS_TO_TICKS(1200));
        }
        if (sc.Found()) {
            std::string keys;                                     // nama parameter URL (tanpa nilai) untuk diagnosa
            { const std::string& u = sc.Url(); size_t q = u.find('?');
              while (q != std::string::npos && q + 1 < u.size()) { size_t e = u.find('=', q + 1); if (e == std::string::npos) break;
                  std::string k = u.substr(q + 1, e - q - 1); if (k == "n" || k == "pot" || k == "sig" || k == "lsig" || k == "ratebypass" || k == "c") keys += k + ","; q = u.find('&', e); } }
            ESP_LOGI(TAG, "audio langsung ketemu (klien %s, URL %u byte, param: %s)", c.name, (unsigned)sc.Url().size(), keys.c_str());
            if (!audio_url.empty()) audio_url += '\x01';          // alamat berikutnya = cadangan bila yang pertama ditolak/macet
            audio_url += sc.Url();
            if (c.vr || ++found >= 2) return true;               // VR cukup (tanpa PO token); selain itu maksimal 2 alamat
            continue;
        }
    }
    return !audio_url.empty();
}

bool ResolveDirect(const std::string& query, std::string& audio_url, std::string& title) {
    std::string id = IdFromQuery(query);
    if (id.empty() && !DirectSearch(query, id, title)) return false;
    return DirectPlayer(id, audio_url);
}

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


// ---- Mode musik: antrean "lagu serupa" (radio/Mix YouTube), diputar berurutan tanpa AI ----
std::deque<std::string> g_queue;
std::vector<std::string> g_hist;                          // lagu yang sudah diputar (jangan diulang)
std::string g_cur;
SemaphoreHandle_t g_done = nullptr;
std::atomic<bool> g_skip{false}, g_last_ok{false};

bool Played(const std::string& id) {
    for (auto& h : g_hist) if (h == id) return true;
    return false;
}

// Ambil lagu serupa dari radio YouTube (playlistId "RD<id>"); hasilnya ditambahkan ke antrean.
bool FetchRelated(const std::string& id) {
    std::string body = "{\"context\":{\"client\":{\"clientName\":\"WEB\",\"clientVersion\":\"2.20250925.01.00\",\"hl\":\"en\"}},\"videoId\":\"" +
                       id + "\",\"playlistId\":\"RD" + id + "\"}";
    YtScan::NextScanner sc;
    int st = 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        CydNet::HttpStream("https://www.youtube.com/youtubei/v1/next?prettyPrint=false", &body,
                           {{"Content-Type", "application/json"}, {"User-Agent", "Mozilla/5.0 (Linux; Android 14) AppleWebKit/537.36 Chrome/131.0 Mobile Safari/537.36"}},
                           [&](const char* p, size_t n) { return sc.Feed(p, n); }, 20000, &st);
        if (!sc.Ids().empty() || st != -1) break;
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
    int added = 0;
    for (auto& x : sc.Ids()) {
        if (x == id || Played(x)) continue;
        bool dup = false;
        for (auto& q : g_queue) if (q == x) dup = true;
        if (dup) continue;
        g_queue.push_back(x);
        added++;
    }
    ESP_LOGI(TAG, "lagu serupa: +%d (antrean %u, status %d, RAM bebas %u)", added, (unsigned)g_queue.size(), st, (unsigned)esp_get_free_heap_size());
    return added > 0;
}

void MusicShow(const std::string& text) {
    Application::GetInstance().Schedule([text]() { Board::GetInstance().GetDisplay()->SetChatMessage("assistant", text.c_str()); });
}

[[noreturn]] void MusicQuit(const char* why) {
    ESP_LOGW(TAG, "mode musik selesai: %s", why);
    MusicShow(why);
    vTaskDelay(pdMS_TO_TICKS(3500));
    esp_restart();                                         // penanda sudah terhapus saat boot: kembali ke mode normal
    for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
}

// ---- lirik bertanda waktu (LRCLIB) untuk mode musik ----
static std::string LrcTrim(std::string t) {
    while (!t.empty() && (t.back() == ' ' || t.back() == '-' || t.back() == '|' || t.back() == ':')) t.pop_back();
    size_t a = 0;
    while (a < t.size() && (t[a] == ' ' || t[a] == '-')) a++;
    return t.substr(a);
}
// "Raissa Anggiani, Nuca - Benih (Official Music Video)" -> artis "Raissa Anggiani", judul "Benih"
static void LrcSplitTitle(const std::string& title, std::string& artist, std::string& track) {
    std::string t = title;
    size_t bar = t.find(" | ");
    if (bar != std::string::npos) t.resize(bar);
    std::string o;
    int depth = 0;
    for (char c : t) {
        if (c == '(' || c == '[') depth++;
        else if ((c == ')' || c == ']') && depth > 0) depth--;
        else if (!depth) o += c;
    }
    static const char* const kNoise[] = {"official music video", "official video", "official lyric video", "lyric video", "music video", "video klip", "official audio", "lyrics", "lirik", "official mv", "mv"};
    for (bool again = true; again;) {
        again = false;
        o = LrcTrim(o);
        std::string lo = o;
        for (auto& ch : lo) ch = (char)tolower((unsigned char)ch);
        for (const char* n : kNoise) {
            size_t nl = strlen(n);
            if (lo.size() >= nl && lo.compare(lo.size() - nl, nl, n) == 0) { o.resize(o.size() - nl); again = true; break; }
        }
    }
    size_t d = o.find(" - ");
    if (d != std::string::npos) { artist = LrcTrim(o.substr(0, d)); track = LrcTrim(o.substr(d + 3)); }
    else { artist.clear(); track = LrcTrim(o); }
    for (const char* sep : {",", " feat", " ft.", " ft ", " x ", " & ", " dan ", " and "}) {     // artis utama saja
        size_t k = artist.find(sep);
        if (k != std::string::npos && k > 0) artist.resize(k);
    }
}
static bool LrcFetch(const std::string& url, YtScan::LrcScanner& sc) {
    int st = 0;
    CydNet::HttpStream(url.c_str(), nullptr, {{"User-Agent", "BoxmyC3/1.0 (github.com/Aonear/xiaozhi-esp32)"}},
                       [&](const char* p, size_t n) { return sc.Feed(p, n); }, 9000, &st);
    ESP_LOGI(TAG, "lirik: HTTP %d, %u baris", st, (unsigned)sc.Lines().size());
    return sc.Found();
}
static void LoadLyrics(const std::string& title, std::vector<NotifySubtitle>& subs) {
    subs.clear();
    if (title.empty() || CydSetup::Get("lo", "1") != "1") return;
    std::string artist, track;
    LrcSplitTitle(title, artist, track);
    if (track.empty()) return;
    const std::string base = "https://lrclib.net/api/";
    std::string urls[3];
    int nu = 0;
    if (!artist.empty()) urls[nu++] = base + "get?artist_name=" + UrlEnc(artist) + "&track_name=" + UrlEnc(track);
    urls[nu++] = base + "search?" + (artist.empty() ? "q=" + UrlEnc(track) : "track_name=" + UrlEnc(track) + "&artist_name=" + UrlEnc(artist));
    if (!artist.empty()) urls[nu++] = base + "search?q=" + UrlEnc(artist + " " + track);
    YtScan::LrcScanner sc;
    bool found = false;
    for (int i = 0; i < nu && !found; i++) found = LrcFetch(urls[i], sc = YtScan::LrcScanner());
    if (!found) { ESP_LOGI(TAG, "lirik tidak ketemu untuk \"%s\" - \"%s\"", artist.c_str(), track.c_str()); return; }
    int off = atoi(CydSetup::Get("lt", "0").c_str());
    auto& L = sc.Lines();
    std::stable_sort(L.begin(), L.end(), [](const YtScan::LrcScanner::Line& a, const YtScan::LrcScanner::Line& b) { return a.ms < b.ms; });
    subs.reserve(L.size() + 1);
    NotifySubtitle first; first.start_ms = 0; first.text = title; subs.push_back(first);
    for (auto& l : L) {
        long ms = (long)l.ms + off;
        NotifySubtitle ns; ns.start_ms = ms < 1 ? 1 : (uint32_t)ms; ns.text = l.text;
        subs.push_back(ns);
        if (subs.size() >= 160) break;
    }
    ESP_LOGI(TAG, "lirik siap: %u baris (geser %d ms), RAM bebas %u", (unsigned)subs.size(), off, (unsigned)esp_get_free_heap_size());
    if (esp_get_free_heap_size() < 38000) { ESP_LOGW(TAG, "RAM tipis, lirik dibuang"); subs.clear(); }
}

void MusicTask(void*) {
    Application& app = Application::GetInstance();
    vTaskDelay(pdMS_TO_TICKS(1500));
    std::string query = MusicMode::Query(), id, title;
    ESP_LOGI(TAG, "mode musik: \"%s\"", query.c_str());
    MusicShow("Mencari lagu...");
    id = IdFromQuery(query);
    for (int i = 0; i < 3 && id.empty(); i++) {
        if (DirectSearch(query, id, title)) break;
        vTaskDelay(pdMS_TO_TICKS(2000));
    }
    if (id.empty()) {                                      // pencarian langsung ke YouTube gagal: minta server HP (Termux) yang mencari
        std::string su, st;
        if (ResolveViaServer(query, su, st)) {
            size_t k = su.rfind("/a/");
            if (k != std::string::npos) { id = su.substr(k + 3); if (title.empty()) title = st; ESP_LOGI(TAG, "pencarian lewat server HP: %s", id.c_str()); }
        }
    }
    if (id.empty()) MusicQuit("Lagu tidak ditemukan");
    { std::string h = MusicMode::History(); size_t a = 0;      // pulihkan riwayat dari restart sebelumnya
      while (a < h.size()) { size_t c = h.find(',', a); if (c == std::string::npos) c = h.size(); if (c > a) g_hist.push_back(h.substr(a, c - a)); a = c + 1; } }
    int fails = 0;
    bool via_server = false;
    for (;;) {
        if (!g_hist.empty()) {                                 // lagu ke-2 dst: RAM bisa terfragmentasi oleh TLS (pencarian/lagu serupa)
            size_t big = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            // lewat server HP audio = HTTP polos (tanpa TLS besar); TLS hanya untuk daftar lagu serupa (~20 KB blok)
            if (big < (via_server ? 24000u : 70000u)) {
                ESP_LOGW(TAG, "RAM terfragmentasi (blok terbesar %u): mulai ulang mode musik di lagu %s", (unsigned)big, id.c_str());
                MusicShow("Menyegarkan memori...");
                vTaskDelay(pdMS_TO_TICKS(800));
                std::string hs; for (auto& h : g_hist) { hs += h; hs += ','; }
                MusicMode::Request(id, hs);                    // restart; lanjut dari ID ini, riwayat terbawa
            }
        }
        g_cur = id;
        g_hist.push_back(id);
        if (g_hist.size() > 40) g_hist.erase(g_hist.begin());
        if (g_queue.size() < 3) FetchRelated(id);
        std::string url, stitle;
        bool got = ResolveViaServer(id, url, stitle);
        via_server = got;          // server musik di HP (Termux) lebih dulu: HTTP polos, tanpa PO token
        if (got) { if (title.empty() && !stitle.empty()) title = stitle; }
        else got = DirectPlayer(id, url);
        bool ok = false;
        if (got) {
            MusicShow(title.empty() ? "Memutar lagu serupa" : title);
            std::vector<NotifySubtitle> subs;
            LoadLyrics(title, subs);                           // kotak teks = lirik berjalan; judul tetap tampil sebelum baris pertama / bila lirik tak ada
            title.clear();
            xSemaphoreTake(g_done, 0);
            g_skip = false;
            g_last_ok = false;
            ESP_LOGI(TAG, "mode musik: putar %s (antrean %u)", id.c_str(), (unsigned)g_queue.size());
            app.PlayAudioUrl(url, std::move(subs));
            bool started = false;
            int64_t t0 = esp_timer_get_time();
            for (;;) {
                if (xSemaphoreTake(g_done, pdMS_TO_TICKS(1000)) == pdTRUE) break;
                if (app.IsAudioUrlPlaying()) started = true;
                if (!started && esp_timer_get_time() - t0 > 45LL * 1000000) { app.StopAudioUrl(); break; }
            }
            ok = g_last_ok.load() || g_skip.load();
            ESP_LOGI(TAG, "lagu berakhir: ok=%d lewati=%d, diputar %d detik, via %s", (int)g_last_ok.load(), (int)g_skip.load(),
                     (int)((esp_timer_get_time() - t0) / 1000000), via_server ? "server" : "langsung");
            app.EndConversationAndWaitIdle(8000);
        }
        fails = ok ? 0 : fails + 1;
        if (fails >= 3) MusicQuit("Lagu gagal diputar, kembali ke mode biasa");
        if (g_queue.empty()) FetchRelated(id);
        if (g_queue.empty()) MusicQuit("Tidak ada lagu serupa, kembali ke mode biasa");
        id = g_queue.front();
        g_queue.pop_front();
    }
}

void YtTask(void* arg) {
    std::string* q = static_cast<std::string*>(arg);
    Application& app = Application::GetInstance();
    if (app.IsAudioUrlPlaying()) app.StopAudioUrl();
    std::string url, title;
    bool idle = app.EndConversationAndWaitIdle(25000);        // tunggu Boxmy selesai bicara; RAM lebih lega saat idle
    if (idle && (!MusicMode::Active() || MusicMode::Lite())) { // (mode ringan slot 2 juga harus restart ke mode musik) lagu = mode musik: restart ke mode minimal agar RAM cukup untuk TLS
        ESP_LOGI(TAG, "masuk mode musik: \"%s\"", q->c_str());
        vTaskDelay(pdMS_TO_TICKS(1200));
        MusicMode::Request(*q);                                // tidak kembali (esp_restart)
    }
    bool ok = false;
    if (idle) {
        ESP_LOGI(TAG, "mulai cari \"%s\" (RAM bebas %u)", q->c_str(), (unsigned)esp_get_free_heap_size());
        app.SuspendWakeWord(true);                             // 1) langsung ke YouTube (HTTPS): model wake word dilepas agar RAM cukup
        vTaskDelay(pdMS_TO_TICKS(300));
        ESP_LOGI(TAG, "RAM bebas setelah wake word dilepas: %u", (unsigned)esp_get_free_heap_size());
        // Kalau server musik (Termux) terdengar di WiFi ini, pakai dulu: HTTP polos, tidak butuh blok RAM besar untuk TLS.
        bool server_up = !CydSetup::Get("ys", "").empty();
        if (!server_up) { std::string d = Discover(2300); if (!d.empty()) { g_found = d; server_up = true; } }
        if (server_up) {
            ESP_LOGI(TAG, "server musik terdeteksi, dipakai lebih dulu");
            ok = ResolveViaServer(*q, url, title);
        }
        if (!ok) ok = ResolveDirect(*q, url, title);           // langsung ke YouTube (HTTPS)
        if (!ok && !server_up) {
            ESP_LOGW(TAG, "jalur langsung gagal, coba server musik");
            ok = ResolveViaServer(*q, url, title);             // server sendiri (HTTP polos, hemat RAM)
        }
        if (!ok) {
            ESP_LOGW(TAG, "server tidak menjawab, coba Piped publik");
            ok = Resolve(*q, url, title);                      // 3) Piped publik
        }
        if (!ok) app.SuspendWakeWord(false);
    }
    if (ok) {
        ESP_LOGI(TAG, "putar: %s", title.c_str());
        app.PlayAudioUrl(url);
    } else {
        app.Schedule([]() { Application::GetInstance().Alert("YouTube", "Gagal mengambil lagu (YouTube, server musik, Piped)", "sad"); });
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

void CydYt::MusicStart() {
    if (MusicMode::Lite()) return;                         // mode ringan (slot 2): tidak memutar apa pun
    if (!g_done) g_done = xSemaphoreCreateBinary();
    MusicMode::FinishedHook() = [](bool ok) { g_last_ok = ok; if (g_done) xSemaphoreGive(g_done); };
    xTaskCreate(MusicTask, "yt_music", 8192, nullptr, 2, nullptr);
}
void CydYt::MusicNext() {                                  // lewati ke lagu serupa berikutnya
    g_skip = true;
    CydLink::GetInstance().SetPaused(false);
    Application::GetInstance().StopAudioUrl();
    if (g_done) xSemaphoreGive(g_done);
}
void CydYt::MusicExit() {                                  // berhenti dan kembali ke mode biasa
    ESP_LOGI(TAG, "mode musik: keluar");
    esp_restart();
}

std::string CydYt::ServerBase() { return FindServerBase(); }
