// Mode musik: perintah lagu memulai ulang C3 ke mode minimal (tanpa wake word, MQTT, dan encoder mikrofon)
// supaya RAM cukup untuk koneksi TLS ke YouTube. Penanda disimpan di NVS dan langsung dihapus saat boot,
// jadi kalau mode musik macet/crash, boot berikutnya kembali normal.
#pragma once
#include <esp_system.h>
#include <functional>
#include <string>
#include "settings.h"

namespace MusicMode {
struct State { bool init = false, active = false; std::string query; };
inline State& S() {
    static State s;
    if (!s.init) {
        s.init = true;
        Settings st("cydmusic", true);
        if (st.GetInt("mm", 0) == 1) { s.active = true; s.query = st.GetString("q", ""); }
        st.EraseKey("mm");
        st.EraseKey("q");
    }
    return s;
}
inline bool Active() { return S().active; }
inline std::string Query() { return S().query; }
inline void Request(const std::string& q) {
    {
        Settings st("cydmusic", true);
        st.SetInt("mm", 1);
        st.SetString("q", q.size() > 300 ? q.substr(0, 300) : q);
    }
    esp_restart();
}
inline std::function<void()>& StartHook() { static std::function<void()> f; return f; }         // jaringan siap di mode musik
inline std::function<void(bool)>& FinishedHook() { static std::function<void(bool)> f; return f; }  // satu lagu selesai
}  // namespace MusicMode
