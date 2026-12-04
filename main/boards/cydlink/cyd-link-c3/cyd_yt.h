#ifndef CYD_YT_H
#define CYD_YT_H

#include <string>

// Musik YouTube lewat API Piped (pihak ketiga, bisa mati sewaktu-waktu; beberapa instance dicoba bergantian).
// Cari lagu (atau pakai link/ID), ambil URL audio WebM/Opus (itag 251), lalu putar lewat pemutar notifikasi.
namespace CydYt {
    // Blocking maks ~22 detik. Kembalikan teks untuk AI ("Memutar: ..." atau alasan gagal).
    std::string Play(const std::string& query);
    void Stop();
    void MusicStart();                          // dipanggil Application saat mode musik dan jaringan siap
    void MusicNext();
    void MusicExit();
    bool Busy();                                // sedang mencari lagu (percakapan AI otomatis jangan dimulai dulu)
}

#endif
