#ifndef CYD_NET_H
#define CYD_NET_H

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

// Layanan jaringan untuk CYD lewat UART (paket NET_REQ 0x86 / NET_DATA 0x0A).
// Satu permintaan aktif pada satu waktu; permintaan baru membatalkan yang lama.
namespace CydNet {
    void Init();                                   // pasang ke CydLink
    bool Busy();                                   // ada permintaan aktif (WiFi jangan masuk hemat daya)
    // GET sederhana untuk alat AI (blocking, task sendiri); false jika RAM kurang/gagal.
    bool FetchText(const char* url, std::string& out, size_t cap, int timeout_ms);
    // POST JSON sederhana untuk alat AI (blocking, task sendiri); true kalau status 200. Dipakai mis. kirim pesan Telegram lewat Apps Script.
    // GET yang mengikuti alihan (302), perlu untuk Apps Script. Hasil teks ke out (maks cap byte). true kalau status akhir 200.
    bool GetFollow(const char* url, std::string& out, size_t cap, int timeout_ms);
    std::string RecentMessages();                  // beberapa pesan Telegram terakhir (untuk alat AI)
    bool PostJson(const char* url, const std::string& body, int timeout_ms);
    // GET streaming: isi dikirim potongan demi potongan ke cb (false = berhenti lebih awal). Untuk respons besar (mis. Piped /streams).
    // true kalau status 200 dan semua potongan terbaca atau dihentikan cb.
    bool FetchStream(const char* url, const std::function<bool(const char*, size_t)>& cb, int timeout_ms);
    // GET/POST umum dengan header sendiri, respons dialirkan ke cb (false = berhenti). post_body != nullptr -> POST. true kalau status 2xx.
    // *status_out (opsional) diisi kode HTTP. Dipakai untuk bicara langsung ke API YouTube (InnerTube).
    bool HttpStream(const char* url, const std::string* post_body, const std::vector<std::pair<std::string, std::string>>& headers,
                    const std::function<bool(const char*, size_t)>& cb, int timeout_ms, int* status_out = nullptr);
    void OnRequest(const uint8_t* p, uint16_t n);  // dipanggil tugas UART (tidak boleh memblokir)
}

#endif
