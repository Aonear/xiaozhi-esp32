// Mode musik: perintah lagu memulai ulang C3 ke mode minimal (tanpa wake word, MQTT, dan encoder mikrofon)
// supaya RAM cukup untuk koneksi TLS ke YouTube. Penanda disimpan di NVS dan langsung dihapus saat boot,
// jadi kalau mode musik macet/crash, boot berikutnya kembali normal.
#pragma once
#include <esp_system.h>
#include <functional>
#include <string>
#include "settings.h"

namespace MusicMode {
struct State { bool init = false, active = false; std::string query, hist; };
inline State& S() {
    static State s;
    if (!s.init) {
        s.init = true;
        Settings st("cydmusic", true);
        if (st.GetInt("mm", 0) == 1) { s.active = true; s.query = st.GetString("q", ""); s.hist = st.GetString("h", ""); }
        st.EraseKey("mm");
        st.EraseKey("q");
        st.EraseKey("h");
    }
    return s;
}
inline bool Active() { return S().active; }
inline bool Lite() { return S().active && S().query == "@lite"; }       // mode ringan untuk slot 2 di CYD: tanpa asisten suara, tanpa lagu
inline std::string Query() { return S().query; }
inline std::string History() { return S().hist; }                      // ID lagu yang sudah diputar (dipisah koma), terbawa lintas restart
inline void Request(const std::string& q, const std::string& hist = "") {
    {
        Settings st("cydmusic", true);
        st.SetInt("mm", 1);
        st.SetString("q", q.size() > 300 ? q.substr(0, 300) : q);
        st.SetString("h", hist.size() > 480 ? hist.substr(hist.size() - 480) : hist);
    }
    esp_restart();
}
inline void RequestLite() { Request("@lite"); }
inline std::function<void()>& StartHook() { static std::function<void()> f; return f; }         // jaringan siap di mode musik
inline std::function<void(bool)>& FinishedHook() { static std::function<void(bool)> f; return f; }  // satu lagu selesai
}  // namespace MusicMode
