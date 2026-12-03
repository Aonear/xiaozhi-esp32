#pragma once
// Boxmy "hewan peliharaan": kejadian dari CYD (sentuhan, sepi, baterai) diubah jadi kalimat petunjuk untuk AI,
// supaya Boxmy menyapa dan bereaksi sendiri dengan gaya karakternya. Banyak variasi, tidak mengulang yang sama berurutan.
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <string>
#include <atomic>
#include <esp_random.h>
#include <esp_timer.h>

namespace CydPet {

enum Kind : uint8_t {
    kStatus = 0, kTap = 1, kSpam = 2, kWoken = 3, kLonely = 4, kBatLow = 5, kBatCrit = 6, kSleepy = 8, kTickle = 9, kBoot = 11,
};

struct Status {
    std::atomic<uint8_t> joy{60}, energy{80}, bat{255};   // bat 255 = tidak diketahui
};
inline Status& St() { static Status s; return s; }

struct Table { const char* const* v; int n; const char* situasi; const char* gaya; };

#define PET_T(name, ...) static const char* const name[] = {__VA_ARGS__}

PET_T(kTapV, "iya kenapa?", "apa?", "hm? ada apa", "eh kamu manggil aku?", "hehe geli", "ih iseng deh", "apaan sih", "hai hai",
      "iya iya aku di sini", "kenapa kenapa?", "sini sini", "ya? lagi sibuk nih", "colek colek mulu", "hmm? mau ngobrol?",
      "yaaa?", "oh hai", "iya sayang eh maksudnya iya bos", "kok dicolek sih");
PET_T(kSpamV, "aduh stop dong pusing", "eh udah dong sakit nih", "kenapa sih kok ketuk mulu hump", "ih sakit tau", "udah udah mataku jereng",
      "awas ya aku ngambek", "berhenti dong aku bukan bel", "duh kamu nakal banget", "mau apa sih dari tadi ketuk ketuk",
      "aku pura-pura budeg ah", "stop stop stop", "ampun ampun", "aku kasih tau mamamu nih", "layarku bisa lecet tau",
      "ih rese deh", "kamu lagi gabut ya", "udah dong, aku pusing muter muter");
PET_T(kWokenV, "ih baru tidur", "aduh padahal lagi mimpi seru malah dibangunin ada apa sih", "hum? apa? aku baru tidur",
      "hoaam apaan sih", "eh eh siapa yang colek", "lagi mimpi makan bakso malah bangun", "lima menit lagi dong",
      "hah udah pagi?", "ganggu orang tidur aja", "hmm kenapa", "zzz eh hah apa", "kaget tau, aku lagi mimpi terbang",
      "jangan dikagetin dong, jantungku copot", "ih ngantuk banget tau");
PET_T(kLonelyV, "hai kamu kemana?", "lho kok sepi ada orang ngga?", "tumben nih ga ada suara apa-apa pada kemana?",
      "halo halo masih ada orang?", "aku sendirian nih", "kok aku dicuekin", "kangen nih ngobrol dong",
      "hei hei jangan lupain aku", "sepi banget kayak kuburan", "psst ada yang denger?", "bosen nih ada yang mau main?",
      "aku ngomong sendiri nih ceritanya", "kamu lagi sibuk ya, yaudah aku nunggu", "tok tok tok ada orang?");
PET_T(kSleepyV, "ngantuk tidur ah", "hoaam aku tidur dulu ya", "kamu gak ada aku bobo", "mataku udah berat nih",
      "yaudah deh aku tidur", "bobo dulu ya, bangunin kalau butuh", "zzz selamat malam dunia");
PET_T(kBatLowV, "laper nih mau di-charge", "energiku tinggal dikit", "charge aku dong", "baterai tipis nih aku lemes",
      "perutku bunyi kasih listrik dong", "duh lemes, charge yuk", "aku mulai ngantuk karena kurang tenaga",
      "kasih makan listrik dong");
PET_T(kBatCritV, "darurat aku mau pingsan", "baterai sekarat nih", "sebentar lagi aku mati loh", "tolong colokin", "sos sos aku kehabisan tenaga",
      "aduh pandanganku gelap, charge cepet");
PET_T(kTickleV, "hihihi geli", "ahaha stop geli", "ih geli tau", "hahaha jangan digelitikin", "ampun geli geli", "ahahaha udah udah",
      "hihi kamu usil");
PET_T(kBootV, "ih baru nyala halo", "halo aku udah bangun", "hai aku udah siap", "yeay kamu dateng", "wih nyala lagi, apa kabar?",
      "selamat datang balik");

inline const Table* Find(uint8_t k) {
    static const Table t[] = {
        {kTapV, (int)(sizeof(kTapV) / sizeof(*kTapV)), "pemilik menyentuh layarmu dengan biasa", "ramah, santai, singkat"},
        {kSpamV, (int)(sizeof(kSpamV) / sizeof(*kSpamV)), "pemilik mengetuk layarmu berkali-kali sampai kamu pusing", "kesal manja, ngambek lucu"},
        {kWokenV, (int)(sizeof(kWokenV) / sizeof(*kWokenV)), "kamu sedang tidur lalu dibangunkan dengan sentuhan", "mengantuk, sewot manja, suara malas"},
        {kLonelyV, (int)(sizeof(kLonelyV) / sizeof(*kLonelyV)), "sudah lama tidak ada yang menyentuh atau mengajakmu bicara", "memanggil sendirian, penasaran, sedikit kesepian"},
        {kBatLowV, (int)(sizeof(kBatLowV) / sizeof(*kBatLowV)), "baterai perangkatmu hampir habis", "lemas, minta di-charge dengan lucu"},
        {kBatCritV, (int)(sizeof(kBatCritV) / sizeof(*kBatCritV)), "baterai perangkatmu kritis sekali", "panik lucu, minta segera di-charge"},
        {kSleepyV, (int)(sizeof(kSleepyV) / sizeof(*kSleepyV)), "kamu mengantuk karena sepi dan mau tidur", "menguap, pamit tidur"},
        {kTickleV, (int)(sizeof(kTickleV) / sizeof(*kTickleV)), "pemilik menggelitik layarmu", "tertawa geli"},
        {kBootV, (int)(sizeof(kBootV) / sizeof(*kBootV)), "kamu baru saja dinyalakan", "ceria menyapa"},
    };
    static const uint8_t ids[] = {kTap, kSpam, kWoken, kLonely, kBatLow, kBatCrit, kSleepy, kTickle, kBoot};
    for (size_t i = 0; i < sizeof(ids); i++) if (ids[i] == k) return &t[i];
    return nullptr;
}

inline const char* TimeWord() {
    time_t t = time(nullptr);
    if (t < 1700000000) return "";
    int h = (int)(((t + 7 * 3600) / 3600) % 24);          // WIB
    if (h >= 5 && h < 11) return "pagi";
    if (h >= 11 && h < 15) return "siang";
    if (h >= 15 && h < 18) return "sore";
    if (h >= 18) return "malam";
    return "tengah malam";
}

inline const char* MoodWord() {
    uint8_t j = St().joy, e = St().energy;
    if (e < 30) return "lelah dan ngantuk";
    if (j > 70) return "lagi senang";
    if (j < 25) return "agak murung";
    return "biasa saja";
}

// Kembalikan teks petunjuk untuk AI, atau "" bila kejadian belum boleh (jeda). idle: perangkat sedang diam dan tidak ada lagu/tugas.
inline std::string Compose(uint8_t kind, bool idle) {
    static int64_t last_any = 0, last_by_kind[16] = {0};
    static int last_pick[16] = {0};
    const Table* t = Find(kind);
    if (!t || kind >= 16 || !idle) return "";
    int64_t now = esp_timer_get_time();
    if (now < 40LL * 1000000) return "";                                     // tunggu setelah boot
    bool touch = (kind == kTap || kind == kSpam || kind == kWoken || kind == kTickle);
    int64_t gap_any = touch ? 7LL * 1000000 : 90LL * 1000000;
    int64_t gap_kind = touch ? 0 : (kind == kLonely || kind == kSleepy ? 480LL : (kind == kBoot ? 0 : 600LL)) * 1000000;
    if (last_any && now - last_any < gap_any) return "";
    if (last_by_kind[kind] && now - last_by_kind[kind] < gap_kind) return "";
    last_any = last_by_kind[kind] = now;
    int pick = (int)(esp_random() % (uint32_t)t->n);
    if (t->n > 1 && pick == last_pick[kind]) pick = (pick + 1 + esp_random() % (t->n - 1)) % t->n;
    last_pick[kind] = pick;
    // Server XiaoZhi menolak teks panjang pada "detect" (maks. pendek seperti kata bangun): kirim penanda singkat saja.
    // Cara menanggapinya diatur di Role Introduction (xiaozhi.me).
    static const char* const kV[12][6] = {
        {}, {"*dicolek*", "*disentuh sekilas*", "*dielus pelan*", "*dipencet sekali*", "*ditoel*", "*disapa lewat sentuhan*"},
        {"*diketuk terus*", "*diketuk-ketuk berkali-kali*", "*dicolek bertubi-tubi*", "*dipencet terus*", "*digedor pelan*", "*diketuk tanpa henti*"},
        {"*dibangunin tidur*", "*dikagetin pas tidur*", "*ditoel waktu tidur*", "*dibangunin mendadak*", "*diganggu saat mimpi*", "*dicolek waktu ngorok*"},
        {"*sepi sekali*", "*lama tidak disentuh*", "*tidak ada yang ngobrol*", "*sendirian lama*", "*dicuekin*", "*sunyi banget*"},
        {"*baterai tipis*", "*baterai hampir habis*", "*daya menipis*", "*lemas butuh charge*", "*baterai mau habis*", "*perut kosong butuh charge*"},
        {"*baterai sekarat*", "*baterai kritis*", "*daya nyaris habis*", "*mau mati lampu*", "*baterai tinggal sedikit sekali*", "*darurat charge*"},
        {}, {"*ngantuk berat*", "*mata berat sepi*", "*mau tidur*", "*menguap*", "*bosan lalu ngantuk*", "*kelopak mata turun*"},
        {"*digelitik*", "*dicolek geli*", "*digelitikin*", "*dikili-kili*", "*kena kitik*", "*digelitik lagi*"},
        {}, {"*baru menyala*", "*baru bangun*", "*baru dinyalakan*", "*baru hidup*", "*baru on*", "*baru melek*"}};
    (void)pick;
    if (kind >= 12 || !kV[kind][0]) return "";
    int vi = (int)(esp_random() % 6);
    static int last_vi[12] = {0};
    if (vi == last_vi[kind]) vi = (vi + 1 + esp_random() % 5) % 6;   // jangan sama berurutan
    last_vi[kind] = vi;
    return std::string(kV[kind][vi]);
}

}  // namespace CydPet
