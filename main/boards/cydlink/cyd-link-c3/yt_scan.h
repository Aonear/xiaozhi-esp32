// Pemindai JSON streaming untuk respons Piped (tanpa ESP-IDF, bisa diuji di PC).
// Respons /streams/<id> bisa ratusan KB, jadi tidak dimuat utuh: kita hanya mencari itag audio Opus (251 > 250 > 249).
#pragma once
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <cctype>

namespace YtScan {

inline std::string Unescape(const std::string& s) {
    std::string o;
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] == '\\' && i + 1 < s.size()) {
            char c = s[++i];
            if (c == 'u' && i + 4 < s.size()) { unsigned v = (unsigned)strtoul(s.substr(i + 1, 4).c_str(), nullptr, 16); o += v < 0x80 ? (char)v : '?'; i += 4; }
            else if (c == 'n' || c == 't' || c == 'r') o += ' ';
            else o += c;                                   // garis miring, kutip, backslash
        } else o += s[i];
    }
    return o;
}

// Cari paling banyak satu "judul" pertama dari hasil search: url "/watch?v=ID" dan "title".
inline bool FirstWatch(const std::string& js, std::string& id, std::string& title) {
    size_t p = js.find("\"url\":\"/watch?v=");
    if (p == std::string::npos) return false;
    p += 16;
    if (p + 11 > js.size()) return false;
    id = js.substr(p, 11);
    size_t t = js.find("\"title\":\"", p);
    size_t nextItem = js.find("\"url\":\"/watch?v=", p);
    title.clear();
    if (t != std::string::npos && (nextItem == std::string::npos || t < nextItem)) {
        t += 9;
        std::string raw;
        for (size_t i = t; i < js.size(); i++) {
            if (js[i] == '\\' && i + 1 < js.size()) { raw += js[i]; raw += js[++i]; continue; }
            if (js[i] == '"') break;
            raw += js[i];
        }
        title = Unescape(raw);
    }
    return true;
}

class AudioScanner {
public:
    // Kembalikan false kalau pemindaian boleh dihentikan (itag 251 sudah ditemukan atau masuk videoStreams).
    bool Feed(const char* p, size_t n) {
        acc_.append(p, n);
        for (;;) {
            if (!in_) {
                size_t pos = acc_.find("\"audioStreams\"");
                if (pos == std::string::npos) { Trim(24); return true; }
                acc_.erase(0, pos + 14);
                in_ = true;
            }
            size_t vs = acc_.find("\"videoStreams\"");
            if (!have_url_) {
                size_t pos = acc_.find("\"url\":\"");
                if (vs != std::string::npos && (pos == std::string::npos || vs < pos)) return false;
                if (pos == std::string::npos) { Trim(24); return true; }
                size_t i = pos + 7, end = std::string::npos;
                for (; i < acc_.size(); i++) {
                    if (acc_[i] == '\\') { i++; continue; }
                    if (acc_[i] == '"') { end = i; break; }
                }
                if (end == std::string::npos) {
                    if (acc_.size() - pos > kMaxUrl) { acc_.erase(0, pos + 7); }   // terlalu panjang: buang, cari berikutnya
                    else acc_.erase(0, pos);
                    return true;
                }
                url_ = Unescape(acc_.substr(pos + 7, end - pos - 7));
                acc_.erase(0, end + 1);
                have_url_ = true;
                continue;
            }
            size_t ip = acc_.find("\"itag\":");
            size_t nu = acc_.find("\"url\":\"");
            if (ip == std::string::npos || (nu != std::string::npos && nu < ip)) {
                if (nu != std::string::npos) { have_url_ = false; acc_.erase(0, nu); continue; }   // objek tanpa itag
                if (vs != std::string::npos) return false;
                Trim(16);
                return true;
            }
            size_t d = ip + 7;
            size_t e = d;
            while (e < acc_.size() && acc_[e] >= '0' && acc_[e] <= '9') e++;
            if (e >= acc_.size()) return true;               // angka belum lengkap
            int itag = atoi(acc_.substr(d, e - d).c_str());
            acc_.erase(0, e);
            have_url_ = false;
            int rank = itag == 251 ? 3 : itag == 250 ? 2 : itag == 249 ? 1 : 0;
            if (rank > best_rank_) { best_rank_ = rank; best_ = url_; }
            if (rank == 3) return false;
        }
    }
    bool Found() const { return best_rank_ > 0; }
    const std::string& Url() const { return best_; }
private:
    static constexpr size_t kMaxUrl = 4096;
    void Trim(size_t keep) { if (acc_.size() > keep) acc_.erase(0, acc_.size() - keep); }
    std::string acc_, url_, best_;
    bool in_ = false, have_url_ = false;
    int best_rank_ = 0;
};

// Hasil pencarian InnerTube: ambil videoRenderer pertama (id 11 karakter + judul).
class SearchScanner {
public:
    bool Feed(const char* p, size_t n) {          // false = sudah dapat, boleh berhenti
        acc_.append(p, n);
        if (id_.empty()) {
            static const char kV[] = "\"videoRenderer\":{\"videoId\":\"";
            size_t pos = acc_.find(kV);
            if (pos == std::string::npos) { Trim(32); return true; }
            size_t s = pos + sizeof(kV) - 1;
            if (acc_.size() < s + 11) { acc_.erase(0, pos); return true; }
            id_ = acc_.substr(s, 11);
            acc_.erase(0, s + 11);
        }
        static const char kT[] = "\"title\":{\"runs\":[{\"text\":\"";
        size_t t = acc_.find(kT);
        if (t == std::string::npos) { if (acc_.size() > 4000) return false; return true; }   // judul tidak ketemu: cukup id-nya
        t += sizeof(kT) - 1;
        std::string raw;
        for (size_t i = t; i < acc_.size(); i++) {
            if (acc_[i] == '\\' && i + 1 < acc_.size()) { raw += acc_[i]; raw += acc_[++i]; continue; }
            if (acc_[i] == '"') { title_ = Unescape(raw); done_ = true; return false; }
            raw += acc_[i];
        }
        return true;                                // judul belum lengkap
    }
    bool Found() const { return !id_.empty(); }
    const std::string& Id() const { return id_; }
    const std::string& Title() const { return title_; }
private:
    void Trim(size_t keep) { if (acc_.size() > keep) acc_.erase(0, acc_.size() - keep); }
    std::string acc_, id_, title_;
    bool done_ = false;
};

// Respons /player InnerTube: cari objek format dengan itag audio Opus (251 > 250 > 249) yang membawa "url".
// Bentuk: {"itag":251,"url":"https://...",...}. Berhenti begitu 251 ketemu.
class PlayerScanner {
public:
    bool Feed(const char* p, size_t n) {
        acc_.append(p, n);
        if (status_.empty()) {                                  // playabilityStatus.status (OK / LOGIN_REQUIRED / UNPLAYABLE ...)
            size_t s = acc_.find("\"status\":\"");
            if (s != std::string::npos) { size_t e = acc_.find('"', s + 10); if (e != std::string::npos) status_ = acc_.substr(s + 10, e - s - 10).substr(0, 24); }
        }
        for (;;) {
            size_t ip = acc_.find("\"itag\":");
            if (ip == std::string::npos) { Trim(10); return true; }
            size_t d = ip + 7, e = d;
            while (e < acc_.size() && acc_[e] >= '0' && acc_[e] <= '9') e++;
            if (e >= acc_.size()) { acc_.erase(0, ip); return true; }
            int itag = atoi(acc_.substr(d, e - d).c_str());
            if (itags_.size() < 40) itags_ += std::to_string(itag) + " ";
            int rank = itag == 251 ? 3 : itag == 250 ? 2 : itag == 249 ? 1 : 0;
            if (!rank || rank <= best_rank_) { acc_.erase(0, e); continue; }
            size_t u = acc_.find("\"url\":\"", e);
            size_t nx = acc_.find("\"itag\":", e);
            if (u != std::string::npos && (nx == std::string::npos || u < nx)) {
                size_t i = u + 7, end = std::string::npos;
                for (; i < acc_.size(); i++) {
                    if (acc_[i] == '\\') { i++; continue; }
                    if (acc_[i] == '"') { end = i; break; }
                }
                if (end == std::string::npos) {
                    if (acc_.size() - u > kMaxUrl) acc_.erase(0, e);   // URL terlalu panjang: lewati
                    else acc_.erase(0, ip);                              // tunggu sisanya
                    return true;
                }
                best_ = Unescape(acc_.substr(u + 7, end - u - 7));
                best_rank_ = rank;
                acc_.erase(0, end + 1);
                if (rank == 3) return false;
                continue;
            }
            if (nx != std::string::npos) { acc_.erase(0, e); continue; }   // itag ini tanpa url (mis. bersandi)
            if (acc_.size() - ip > kMaxUrl) { acc_.erase(0, e); continue; }
            acc_.erase(0, ip);                                             // url belum datang
            return true;
        }
    }
    bool Found() const { return best_rank_ > 0; }
    const std::string& Url() const { return best_; }
    const std::string& Status() const { return status_; }
    const std::string& Itags() const { return itags_; }
private:
    static constexpr size_t kMaxUrl = 4096;
    void Trim(size_t keep) { if (acc_.size() > keep) acc_.erase(0, acc_.size() - keep); }
    std::string acc_, best_, status_, itags_;
    int best_rank_ = 0;
};


// Respons /next InnerTube dengan playlistId "RD<id>" (radio/Mix = lagu serupa): kumpulkan videoId item playlist.
// Bila tidak ada playlistPanelVideoRenderer, pakai semua videoId yang terlihat (cadangan).
class NextScanner {
public:
    bool Feed(const char* p, size_t n) {                  // false = sudah cukup
        acc_.append(p, n);
        static const char kM[] = "\"playlistPanelVideoRenderer\"";
        static const char kV[] = "\"videoId\":\"";
        for (;;) {
            size_t m = acc_.find(kM), v = acc_.find(kV);
            if (m == std::string::npos && v == std::string::npos) { Trim(40); return true; }
            if (m != std::string::npos && (v == std::string::npos || m < v)) { panel_ = true; acc_.erase(0, m + sizeof(kM) - 1); continue; }
            size_t s = v + sizeof(kV) - 1;
            if (acc_.size() < s + 11) { acc_.erase(0, v); return true; }
            std::string id = acc_.substr(s, 11);
            acc_.erase(0, s + 11);
            if (!ValidId(id)) continue;
            if (panel_) { Add(list_, id); panel_ = false; if (list_.size() >= 12) return false; }
            else if (generic_.size() < 24) Add(generic_, id);
        }
    }
    const std::vector<std::string>& Ids() const { return list_.empty() ? generic_ : list_; }
private:
    static bool ValidId(const std::string& id) {
        for (char c : id) if (!(isalnum((unsigned char)c) || c == '_' || c == '-')) return false;
        return true;
    }
    static void Add(std::vector<std::string>& v, const std::string& id) {
        for (auto& x : v) if (x == id) return;
        v.push_back(id);
    }
    void Trim(size_t keep) { if (acc_.size() > keep) acc_.erase(0, acc_.size() - keep); }
    std::string acc_;
    std::vector<std::string> list_, generic_;
    bool panel_ = false;
};

// Lirik bertanda waktu dari LRCLIB: ambil nilai "syncedLyrics" (string JSON, bisa panjang) dan urai barisnya "[mm:ss.xx] teks".
// Dipakai streaming (potongan kecil); berhenti (return false) setelah string syncedLyrics pertama yang bukan null selesai.
class LrcScanner {
public:
    struct Line { uint32_t ms; std::string text; };
    bool Feed(const char* p, size_t n) {
        if (done_) return false;
        acc_.append(p, n);
        size_t i = 0;
        if (!in_) {
            static const char kM[] = "\"syncedLyrics\":\"";
            size_t m = acc_.find(kM);
            if (m == std::string::npos) { if (acc_.size() > 24) acc_.erase(0, acc_.size() - 24); return true; }
            i = m + sizeof(kM) - 1;
            in_ = true;
        }
        while (i < acc_.size()) {
            char c = acc_[i];
            if (c == '"') { EndLine(); done_ = true; acc_.clear(); return false; }
            if (c == '\\') {
                if (i + 1 >= acc_.size()) break;
                char d = acc_[i + 1];
                if (d == 'u') {
                    if (i + 6 > acc_.size()) break;
                    AppendCp((unsigned)strtoul(acc_.substr(i + 2, 4).c_str(), nullptr, 16));
                    i += 6;
                    continue;
                }
                i += 2;
                if (d == 'n') EndLine();
                else if (d == 't') Add(' ');
                else if (d != 'r') Add(d);               // \" \\ \/
                continue;
            }
            Add(c);
            i++;
        }
        acc_.erase(0, i);
        return true;
    }
    bool Found() const { return lines_.size() >= 3; }
    std::vector<Line>& Lines() { return lines_; }
private:
    void Add(char c) { if (cur_.size() < 400) cur_ += c; }
    void AppendCp(unsigned cp) {
        if (cp < 0x80) Add((char)cp);
        else if (cp < 0x800) { Add((char)(0xC0 | (cp >> 6))); Add((char)(0x80 | (cp & 0x3F))); }
        else { Add((char)(0xE0 | (cp >> 12))); Add((char)(0x80 | ((cp >> 6) & 0x3F))); Add((char)(0x80 | (cp & 0x3F))); }
    }
    void EndLine() {
        std::string line;
        line.swap(cur_);
        std::vector<uint32_t> ts;
        size_t k = 0;
        while (k + 6 < line.size() && line[k] == '[' && isdigit((unsigned char)line[k + 1]) && isdigit((unsigned char)line[k + 2]) && line[k + 3] == ':') {
            size_t e = line.find(']', k);
            if (e == std::string::npos) break;
            unsigned mm = (unsigned)atoi(line.substr(k + 1, 2).c_str());
            float ss = (float)atof(line.substr(k + 4, e - k - 4).c_str());
            ts.push_back(mm * 60000u + (uint32_t)(ss * 1000.0f));
            k = e + 1;
        }
        if (ts.empty() || lines_.size() >= 220) return;
        while (k < line.size() && (line[k] == ' ' || line[k] == '\t')) k++;
        std::string text = line.substr(k);
        while (!text.empty() && (text.back() == ' ' || text.back() == '\r')) text.pop_back();
        if (text.size() > 90) { size_t cut = 90; while (cut > 0 && ((unsigned char)text[cut] & 0xC0) == 0x80) cut--; text.resize(cut); }
        if (text.empty()) text = "\xE2\x99\xAA";                  // jeda instrumental: tampil nada
        for (uint32_t t : ts) lines_.push_back({t, text});
    }
    std::string acc_, cur_;
    std::vector<Line> lines_;
    bool in_ = false, done_ = false;
};

}  // namespace YtScan
