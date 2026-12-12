#include "wifi_board.h"
#include "uart_audio_codec.h"
#include "cyd_display.h"
#include "cyd_link.h"
#include "cyd_pet.h"
#include "application.h"
#include "mcp_server.h"
#include "button.h"
#include "config.h"
#include "cyd_status_led.h"
#include "cyd_setup.h"
#include "cyd_net.h"
#include "cyd_yt.h"
#include "music_mode.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_attr.h>
#include <esp_system.h>
#include <esp_wifi.h>
#include <esp_heap_caps.h>
#include <string>
#include <esp_sleep.h>
#include <driver/uart.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <cstring>
#include <cJSON.h>
#include <cstdio>
#include <vector>
#include <utility>
#include <cctype>

#define TAG "CydLinkC3Board"

// ---- Mode tidur C3 (diperintah dari CYD) ----
// Saat CYD mengirim perintah tidur, C3 restart lalu masuk "dormant" SEBELUM WiFi dinyalakan:
// tidak ada WiFi/hotspot, tidak ada mikrofon, hanya light sleep dan mendengarkan UART.
// CYD mengirim perintah bangun -> C3 restart normal. Cabut/pasang daya = C3 selalu hidup normal.
static RTC_NOINIT_ATTR uint32_t g_dormant_magic;
#define DORMANT_MAGIC 0xC3D0A5A5u

static void RunDormant() {
    ESP_LOGW(TAG, "C3 tidur: WiFi dan mikrofon tidak dinyalakan, menunggu perintah bangun dari CYD");
    uart_config_t cfg = {};
    cfg.baud_rate = CYD_UART_BAUD;
    cfg.data_bits = UART_DATA_8_BITS;
    cfg.parity = UART_PARITY_DISABLE;
    cfg.stop_bits = UART_STOP_BITS_1;
    cfg.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    cfg.source_clk = UART_SCLK_DEFAULT;
    uart_driver_install(UART_NUM_1, 1024, 0, 0, nullptr, 0);
    uart_param_config(UART_NUM_1, &cfg);
    uart_set_pin(UART_NUM_1, CYD_UART_TX_GPIO, CYD_UART_RX_GPIO, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    // paket bangun: A5 5A | 0x83 | panjang=1 | isi=0 | XOR
    static const uint8_t kWake[7] = {0xA5, 0x5A, 0x83, 0x01, 0x00, 0x00, 0x82};
    uint8_t win[7] = {0};
    for (;;) {
        int64_t until = esp_timer_get_time() + 40000;          // jendela baca 40 ms
        while (esp_timer_get_time() < until) {
            uint8_t b;
            if (uart_read_bytes(UART_NUM_1, &b, 1, pdMS_TO_TICKS(10)) > 0) {
                memmove(win, win + 1, 6);
                win[6] = b;
                if (memcmp(win, kWake, 7) == 0) {
                    ESP_LOGW(TAG, "Perintah bangun diterima, restart normal");
                    g_dormant_magic = 0;
                    esp_restart();
                }
            }
        }
        esp_sleep_enable_timer_wakeup(250000);                  // tidur ringan 250 ms (hemat daya)
        esp_light_sleep_start();
        vTaskDelay(1);
    }
}

static int64_t g_event_us = 0;   // waktu terakhir Boxmy memulai obrolan sendiri
static int64_t g_lite_hb_us = 0;   // detak terakhir dari slot 2 (mode ringan)

// Kirim perintah JSON ke Apps Script (token dari pengaturan). Pekerjaan berat dijadwalkan di sisi Apps Script, jawabannya cepat.
static bool AppsPost(const std::vector<std::pair<std::string, std::string>>& kv, int timeout_ms, std::string* err) {
    std::string url = CydSetup::Get("su", ""), tok = CydSetup::Get("sk", "");
    if (url.compare(0, 4, "http") != 0 || tok.empty()) { if (err) *err = "Belum diatur (URL/token Apps Script kosong)"; return false; }
    cJSON* root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "token", tok.c_str());
    for (auto& p : kv) cJSON_AddStringToObject(root, p.first.c_str(), p.second.c_str());
    char* js = cJSON_PrintUnformatted(root);
    std::string body = js ? js : "{}";
    if (js) cJSON_free(js);
    cJSON_Delete(root);
    bool ok = CydNet::PostJson(url.c_str(), body, timeout_ms);
    if (!ok && err) *err = "Gagal menghubungi Apps Script";
    return ok;
}

class CydLinkC3Board : public WifiBoard {
private:
    Button boot_button_;
    CydDisplay* display_ = nullptr;

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
    }

    // Status CYD: 0 diam, 1 mendengarkan, 2 berpikir, 3 berbicara, 4 menghubungkan
    static uint8_t ComputeState() {
        auto& link = CydLink::GetInstance();
        auto s = Application::GetInstance().GetDeviceState();
        if (s == kDeviceStateSpeaking || s == kDeviceStateNotifying) {   // memutar lagu juga tampil sebagai "berbicara"
            link.thinking = false;
            return 3;
        }
        if (s == kDeviceStateListening) {
            return link.thinking ? 2 : 1;
        }
        if (s == kDeviceStateIdle) {
            link.thinking = false;
            return 0;
        }
        return 4;
    }

    void InitializeLink() {
        auto& link = CydLink::GetInstance();
        link.Init(CYD_UART_TX_GPIO, CYD_UART_RX_GPIO, CYD_UART_BAUD);
        MusicMode::StartHook() = []() { CydYt::MusicStart(); };
        link.SetTouchCallback([](uint8_t action) {
            // 1 = mulai/berhenti bicara, 2 = hentikan jawaban: keduanya lewat ToggleChatState
            // Ketukan beruntun pada Boxmy jangan memutus obrolan yang baru dimulai oleh kejadian (reaksi sendiri) selama 6 detik.
            if (MusicMode::Lite()) return;
            if (MusicMode::Active()) {                    // mode musik: tombol Berhenti = keluar; ketuk gelembung teks = lagu berikutnya
                if (action == 1) CydYt::MusicExit();
                else if (action == 3) {                    // ketuk karakter: jeda / lanjut
                    auto& lk = CydLink::GetInstance();
                    bool np = !lk.Paused();
                    lk.SetPaused(np);
                    lk.SendText(1, np ? "Jeda - ketuk karakter untuk lanjut" : "Lanjut");
                } else CydYt::MusicNext();
                return;
            }
            if (g_event_us && esp_timer_get_time() - g_event_us < 6LL * 1000000) return;
            Application::GetInstance().ToggleChatState();
        });
        link.SetPowerCallback([](uint8_t cmd) {
            if (cmd == 1) {
                ESP_LOGW(TAG, "Perintah tidur dari CYD");
                g_dormant_magic = DORMANT_MAGIC;
                vTaskDelay(pdMS_TO_TICKS(100));
                esp_restart();
            }
        });
        CydNet::Init();
        link.SetCtrlCallback([](uint8_t item, uint8_t val) {
            if (item == 3) CydSetup::Request(val != 0);            // mode pengaturan (hotspot CYD-Setup)
            else if (item == 7) {                                  // detak dari slot 2: C3 masuk mode ringan (tanpa asisten suara) agar RAM lega untuk sinkron lagu/lirik
                g_lite_hb_us = esp_timer_get_time();
                if (!MusicMode::Lite() && !CydSetup::Active() && (MusicMode::Active() || !CydYt::Busy())) {   // lagu/film YouTube juga harus berhenti saat CYD pindah ke slot 2
                    ESP_LOGW(TAG, "Slot 2 terdeteksi: restart ke mode ringan");
                    vTaskDelay(pdMS_TO_TICKS(300));
                    MusicMode::RequestLite();                      // tidak kembali (esp_restart)
                }
            }
            else if (item == 4) CydSetup::ApplyToCyd();            // CYD minta judul/warna/status terbaru
        });
        link.SetPetCallback([](const uint8_t* p, uint16_t n) {          // kejadian Boxmy dari CYD (sentuhan, sepi, baterai)
            if (MusicMode::Lite()) return;
            auto& st = CydPet::St();
            st.joy = p[1]; st.energy = p[2]; st.bat = p[3];
            if (p[0] == 0) return;                                        // 0 = hanya status
            ESP_LOGI(TAG, "Boxmy: kejadian %u dari CYD (keadaan C3 %d)", (unsigned)p[0], (int)Application::GetInstance().GetDeviceState());
            bool idle = Application::GetInstance().GetDeviceState() == kDeviceStateIdle && !CydYt::Busy() && !CydNet::Busy() &&
                        !CydSetup::Active();
            std::string t = CydPet::Compose(p[0], idle);
            if (t.empty()) ESP_LOGI(TAG, "Boxmy: kejadian %u dilewati (idle=%d, jeda/boot)", (unsigned)p[0], (int)idle);
            if (!t.empty()) {
                ESP_LOGI(TAG, "Kejadian Boxmy %u -> AI", (unsigned)p[0]);
                g_event_us = esp_timer_get_time();
                Application::GetInstance().EventInvoke(t);
            }
        });
        link.SetTickCallback([]() {
            static bool boot_greeted = false;                             // sapaan sekali setelah menyala
            if (MusicMode::Lite()) {                                      // keluar dari mode ringan bila slot 2 berhenti mengirim detak (CYD pindah ke slot 1)
                int64_t t = esp_timer_get_time();
                if (!g_lite_hb_us) g_lite_hb_us = t;
                if (t - g_lite_hb_us > 30LL * 1000000) { ESP_LOGW(TAG, "Detak slot 2 hilang: restart ke mode normal"); esp_restart(); }
                boot_greeted = true;
            }
            if (!boot_greeted && esp_timer_get_time() > 45LL * 1000000) {
                boot_greeted = true;
                bool idle = Application::GetInstance().GetDeviceState() == kDeviceStateIdle && !CydYt::Busy() && !CydNet::Busy();
                std::string t = CydPet::Compose(CydPet::kBoot, idle);
                if (!t.empty()) Application::GetInstance().EventInvoke(t);
            }
            static uint8_t last_state = 255, last_emo = 255;
            static int64_t last_send_us = 0;
            auto& l = CydLink::GetInstance();
            uint8_t st = ComputeState();
            uint8_t emo = l.emotion;
            int64_t now = esp_timer_get_time();
            if (st != last_state || emo != last_emo || now - last_send_us >= 2000000) {
                l.SendState(st, emo);
                last_state = st;
                last_emo = emo;
                last_send_us = now;
            }

            // 1) WiFi tanpa hemat daya saat sedang bercakap (suara tidak tertahan), hemat daya saat diam
            static int last_ps = -1;
            int want_ps = (st == 1 || st == 2 || st == 3 || CydSetup::Active() || CydNet::Busy()) ? 0 : 1;
            if (want_ps != last_ps &&
                esp_wifi_set_ps(want_ps == 0 ? WIFI_PS_NONE : WIFI_PS_MIN_MODEM) == ESP_OK) {
                last_ps = want_ps;
            }

            // 2) Kirim info C3 ke CYD tiap 2 detik: memori bebas, sinyal WiFi, level mikrofon
            static int64_t last_info_us = 0;
            uint32_t free_b = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
            if (now - last_info_us >= 2000000) {
                last_info_us = now;
                wifi_ap_record_t ap;
                int8_t rssi = (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) ? ap.rssi : 0;
                uint8_t peak = l.mic_peak.exchange(0);
                l.SendInfo((uint16_t)(free_b / 1024), rssi, peak, l.mic_clips.load());
            }

            // (Dengar otomatis di halaman AI sudah dihapus: pemanggilan lewat wake word "Hi ESP" atau tombol bicara)

            // 3) Pemulihan memori: kalau memori bebas turun jauh dan asisten benar-benar diam, restart C3.
            //    Tidak aktif saat YouTube/pemutaran URL berjalan dan 45 detik sesudahnya (wake word dimuat ulang, memori sempat turun ~20 KB),
            //    dan baru memicu kalau memori rendah terus-menerus lebih dari 10 detik.
            static uint32_t baseline = 0;
            static int64_t idle_since_us = 0, last_media_us = 0, low_since_us = 0;
            const bool media_active = CydYt::Busy() || CydNet::Busy() || Application::GetInstance().IsAudioUrlPlaying();
            if (media_active) last_media_us = now;
            if (st == 0) { if (!idle_since_us) idle_since_us = now; } else idle_since_us = 0;
            if (baseline == 0 && st == 0 && now > 90000000LL) baseline = free_b;
            const uint32_t largest_b = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            // TLS butuh blok utuh ~17 KB: kalau saat idle blok terbesar < 20 KB (terpecah), koneksi aman dan MQTT akan gagal -> restart
            const bool low = !MusicMode::Active() && ((baseline && st == 0 && free_b < baseline * 60 / 100) || (st == 0 && now > 120000000LL && largest_b < 20000));
            if (low) { if (!low_since_us) low_since_us = now; } else low_since_us = 0;
            if (low && idle_since_us && now - idle_since_us > 30000000LL && now - last_media_us > 45000000LL &&
                now - low_since_us > 10000000LL) {
                ESP_LOGW(TAG, "Memori bebas turun (%u < %u, blok terbesar %u) saat benar-benar idle, restart C3", (unsigned)free_b, (unsigned)baseline, (unsigned)largest_b);
                esp_restart();
            }
        });
    }

public:
    // Perintah suara: AI memanggil fungsi ini untuk mengontrol layar CYD.
    void InitializeTools() {
        auto& mcp = McpServer::GetInstance();
        mcp.AddTool("self.cyd.open_page",
            "Open a page or app on the motorcycle dashboard screen (the CYD). Use when the user asks to open, show, go to, "
            "or switch to any app or page. page must be exactly one of: home, map, chronos, music, clock, calendar, "
            "info, settings, menu, menu2, assistant, calculator, notes, counter, savings, games, animations, alarm, "
            "stopwatch, timer, ebook, mp3, connections, power. 'menu' is the first app menu and 'menu2' the second app "
            "menu. 'map' opens the Montirin navigation map. 'music' is the phone media remote, 'mp3' is the music player "
            "for songs on the SD card. 'ebook' opens the e-book reader. 'savings' is the savings book (tabungan), "
            "'counter' the tally counter, 'animations' the live wallpaper animations. 'chronos', 'mp3' and 'ebook' "
            "switch the dashboard to its second firmware and restart it.",
            PropertyList({Property("page", kPropertyTypeString)}),
            [](const PropertyList& properties) -> ReturnValue {
                std::string page = properties["page"].value<std::string>();
                struct PageId { const char* name; uint8_t id; };
                static const PageId kPages[] = {
                    {"home", 0}, {"map", 1}, {"clock", 2}, {"calendar", 3}, {"music", 4}, {"info", 5},
                    {"assistant", 6}, {"settings", 7}, {"menu", 8}, {"chronos", 9},
                    {"calculator", 10}, {"notes", 11}, {"counter", 12}, {"savings", 13}, {"games", 14},
                    {"animations", 15}, {"menu2", 16}, {"alarm", 17}, {"stopwatch", 18}, {"timer", 19},
                    {"ebook", 20}, {"mp3", 21}, {"connections", 22}, {"power", 23},
                };
                for (const auto& p : kPages) {
                    if (page == p.name) {
                        CydLink::GetInstance().SendNav(p.id);
                        return true;
                    }
                }
                return false;
            });
        mcp.AddTool("self.cyd.get_status",
            "Check your own body state: battery percent, how happy you feel and how much energy you have, and the time of day. "
            "Call this when the user asks how you are, whether you are tired or hungry, how much battery is left, or when "
            "you want your reply to reflect your real mood. Values are 0-100; battery -1 means unknown.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                auto& st = CydPet::St();
                int bat = st.bat.load() == 255 ? -1 : (int)st.bat.load();
                char b[200];
                snprintf(b, sizeof(b), "{\"battery_percent\":%d,\"happiness\":%u,\"energy\":%u,\"time_of_day\":\"%s\",\"mood\":\"%s\"}",
                         bat, (unsigned)st.joy.load(), (unsigned)st.energy.load(), CydPet::TimeWord(), CydPet::MoodWord());
                return std::string(b);
            });
        mcp.AddTool("self.cyd.set_volume",
            "Set the volume of the assistant voice on the dashboard speaker, from 0 to 100 percent.",
            PropertyList({Property("volume", kPropertyTypeInteger, 0, 100)}),
            [](const PropertyList& properties) -> ReturnValue {
                CydLink::GetInstance().SendSet(2, (uint8_t)properties["volume"].value<int>());
                return true;
            });
        mcp.AddTool("self.cyd.set_brightness",
            "Set the screen brightness of the motorcycle dashboard, from 5 to 100 percent.",
            PropertyList({Property("brightness", kPropertyTypeInteger, 5, 100)}),
            [](const PropertyList& properties) -> ReturnValue {
                CydLink::GetInstance().SendSet(1, (uint8_t)properties["brightness"].value<int>());
                return true;
            });

        // ---- alat AI: tulis ke CYD (perintah suara 0x0D) ----
        mcp.AddTool("self.cyd.add_saving",
            "Record a savings-book (tabungan) entry on the dashboard. type is 'masuk' (money in) or 'keluar' (money out); "
            "amount in rupiah as a whole number; description is a short label.",
            PropertyList({Property("type", kPropertyTypeString), Property("amount", kPropertyTypeInteger, 1, 999999999),
                          Property("description", kPropertyTypeString, std::string(""))}),
            [](const PropertyList& p) -> ReturnValue {
                std::string t = p["type"].value<std::string>();
                std::string d = p["description"].value<std::string>();
                if (d.size() > 40) d.resize(40);
                uint32_t a = (uint32_t)p["amount"].value<int>();
                uint8_t b[160]; size_t n = 0;
                b[n++] = 1; b[n++] = (t == "keluar") ? 1 : 0;
                for (int i = 0; i < 4; i++) b[n++] = (a >> (8 * i)) & 0xFF;
                memcpy(b + n, d.c_str(), d.size()); n += d.size(); b[n++] = 0;
                CydLink::GetInstance().SendCmd(b, n);
                return true;
            });
        mcp.AddTool("self.cyd.counter_add",
            "Change one tally counter on the dashboard. category is A, B, C, D or E; delta is the amount to add (negative to subtract).",
            PropertyList({Property("category", kPropertyTypeString), Property("delta", kPropertyTypeInteger, 1, -100, 100)}),
            [](const PropertyList& p) -> ReturnValue {
                std::string c = p["category"].value<std::string>();
                if (c.empty() || c[0] < 'A' || (c[0] > 'E' && (c[0] < 'a' || c[0] > 'e'))) return false;
                uint8_t row = (c[0] >= 'a' ? c[0] - 'a' : c[0] - 'A');
                uint8_t b[3] = {2, row, (uint8_t)(int8_t)p["delta"].value<int>()};
                CydLink::GetInstance().SendCmd(b, 3);
                return true;
            });
        mcp.AddTool("self.cyd.add_note",
            "Save a new note on the dashboard notes app. title may be empty; text is the note body.",
            PropertyList({Property("title", kPropertyTypeString, std::string("")), Property("text", kPropertyTypeString)}),
            [](const PropertyList& p) -> ReturnValue {
                std::string t = p["title"].value<std::string>(), x = p["text"].value<std::string>();
                if (t.size() > 30) t.resize(30);
                if (x.size() > 110) x.resize(110);
                uint8_t b[160]; size_t n = 0;
                b[n++] = 3;
                memcpy(b + n, t.c_str(), t.size()); n += t.size(); b[n++] = 0;
                memcpy(b + n, x.c_str(), x.size()); n += x.size(); b[n++] = 0;
                CydLink::GetInstance().SendCmd(b, n);
                return true;
            });
        mcp.AddTool("self.cyd.take_screenshot",
            "Take a screenshot of the dashboard screen. It is saved to the user's Google Drive AND forwarded to the user's Telegram.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                uint8_t b[1] = {4};
                CydLink::GetInstance().SendCmd(b, 1);
                return true;
            });
        mcp.AddTool("self.cyd.send_telegram_message",
            "Send a short text message to the user's own Telegram chat (not a screenshot). Use it to send reminders, results or anything the user asks to be sent to Telegram.",
            PropertyList({Property("text", kPropertyTypeString)}),
            [](const PropertyList& p) -> ReturnValue {
                std::string url = CydSetup::Get("su", ""), tok = CydSetup::Get("sk", "");
                if (url.compare(0, 4, "http") != 0 || tok.empty()) return "Belum diatur (URL/token Apps Script kosong)";
                std::string t = p["text"].value<std::string>();
                if (t.size() > 500) t.resize(500);
                cJSON* root = cJSON_CreateObject();
                cJSON_AddStringToObject(root, "token", tok.c_str());
                cJSON_AddStringToObject(root, "pesan", t.c_str());
                char* js = cJSON_PrintUnformatted(root);
                std::string body = js ? js : "{}";
                if (js) cJSON_free(js);
                cJSON_Delete(root);
                bool ok = CydNet::PostJson(url.c_str(), body, 10000);
                return ok ? ReturnValue(true) : ReturnValue(std::string("Gagal mengirim ke Telegram"));
            });
        mcp.AddTool("self.cyd.send_telegram_photo",
            "Send an image from the internet to the user's own Telegram chat. url must be a direct link to an image file (jpg/png/webp). caption is optional text. "
            "Use it when the user asks to send a picture they found or you found online.",
            PropertyList({Property("url", kPropertyTypeString), Property("caption", kPropertyTypeString, std::string(""))}),
            [](const PropertyList& p) -> ReturnValue {
                std::string u = p["url"].value<std::string>(), c = p["caption"].value<std::string>(), err;
                if (u.compare(0, 4, "http") != 0) return std::string("URL gambar harus diawali http");
                if (c.size() > 200) c.resize(200);
                return AppsPost({{"foto", u}, {"caption", c}}, 12000, &err) ? ReturnValue(true) : ReturnValue(err);
            });
        mcp.AddTool("self.cyd.generate_image",
            "Create a NEW image from a text description with AI (Gemini) and send the result to the user's Telegram. The picture arrives in about one minute, "
            "so tell the user to check Telegram. prompt = detailed description in any language.",
            PropertyList({Property("prompt", kPropertyTypeString)}),
            [](const PropertyList& p) -> ReturnValue {
                std::string q = p["prompt"].value<std::string>(), err;
                if (q.size() > 400) q.resize(400);
                return AppsPost({{"gambar", q}}, 12000, &err) ? ReturnValue(std::string("Diterima. Gambar dikirim ke Telegram sekitar satu menit lagi.")) : ReturnValue(err);
            });
        mcp.AddTool("self.cyd.read_telegram_messages",
            "Read the latest messages (up to 8) the user received on the Telegram bot, newest last. Use it to read, summarize or answer them; reply with send_telegram_message.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue { return CydNet::RecentMessages(); });
        mcp.AddTool("self.data.read_sheet",
            "Read the user's Google Sheet tab (default 'tabungan' = savings summary) and return its latest rows as text so you can answer questions about savings, balance or targets. "
            "Never repeat numbers you did not read here.",
            PropertyList({Property("tab", kPropertyTypeString, std::string("tabungan"))}),
            [](const PropertyList& p) -> ReturnValue {
                std::string url = CydSetup::Get("su", ""), tok = CydSetup::Get("sk", "");
                if (url.compare(0, 4, "http") != 0 || tok.empty()) return std::string("Belum diatur (URL/token Apps Script kosong)");
                std::string tab = p["tab"].value<std::string>(), enc;
                for (unsigned char ch : tab) {
                    if (isalnum(ch)) enc += (char)ch;
                    else { char b[4]; snprintf(b, sizeof b, "%%%02X", ch); enc += b; }
                }
                std::string full = url + (url.find('?') == std::string::npos ? "?" : "&") + "token=" + tok + "&baca=" + enc, out;
                if (!CydNet::GetFollow(full.c_str(), out, 3000, 12000)) return std::string("Gagal membaca sheet.");
                return out.empty() ? std::string("Sheet kosong.") : out;
            });
        mcp.AddTool("self.cyd.play_youtube",
            "Play a song from YouTube through the dashboard speaker. query = song title and artist (e.g. 'Beanie Chezile') or a YouTube link. "
            "If the user asks for a random, any, surprise or unspecified song (or just says play music), choose one well-known song yourself and call this tool immediately: do NOT search the web and do NOT ask which song. "
            "Tell the user what you are about to play; playback starts a few seconds after this conversation turn ends. "
            "May fail if the third-party service is down; then say so honestly.",
            PropertyList({Property("query", kPropertyTypeString)}),
            [](const PropertyList& p) -> ReturnValue {
                std::string q = p["query"].value<std::string>();
                if (q.size() > 120) q.resize(120);
                return CydYt::Play(q);
            });
        mcp.AddTool("self.cyd.stop_music",
            "Stop the YouTube music that is playing from the dashboard speaker.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                CydYt::Stop();
                return true;
            });
        mcp.AddTool("self.cyd.media_control",
            "Control phone media playback from the dashboard. action: 'playpause', 'next' or 'previous'.",
            PropertyList({Property("action", kPropertyTypeString)}),
            [](const PropertyList& p) -> ReturnValue {
                std::string a = p["action"].value<std::string>();
                uint8_t k = a == "next" ? 2 : a == "previous" ? 3 : 1;
                uint8_t b[2] = {5, k};
                CydLink::GetInstance().SendCmd(b, 2);
                return true;
            });

        // ---- alat AI: data online (hasil dibacakan AI) ----
        mcp.AddTool("self.data.get_weather",
            "Get current weather and today's forecast for Tangerang (temperature, rain chance, wind).",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                std::string s;
                if (!CydNet::FetchText("https://api.open-meteo.com/v1/forecast?latitude=-6.18&longitude=106.63"
                        "&current=temperature_2m,relative_humidity_2m,wind_speed_10m,weather_code"
                        "&daily=temperature_2m_max,temperature_2m_min,precipitation_probability_max&timezone=Asia%2FJakarta&forecast_days=1",
                        s, 3000, 8000)) return std::string("Gagal mengambil data cuaca.");
                return s;
            });
        mcp.AddTool("self.data.get_prayer_times",
            "Get today's prayer (sholat) times for Tangerang.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                std::string s;
                if (!CydNet::FetchText("https://api.aladhan.com/v1/timingsByCity?city=Tangerang&country=Indonesia&method=20",
                        s, 3000, 8000)) return std::string("Gagal mengambil jadwal sholat.");
                size_t i = s.find("\"timings\"");
                if (i != std::string::npos) { size_t e = s.find('}', i); if (e != std::string::npos) return s.substr(i, e - i + 1); }
                return s.substr(0, 600);
            });
        mcp.AddTool("self.data.get_exchange_rate",
            "Get the rupiah (IDR) exchange rate of USD, EUR, SGD, JPY and others.",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                std::string s;
                if (!CydNet::FetchText("https://open.er-api.com/v6/latest/USD", s, 6000, 8000))
                    return std::string("Gagal mengambil kurs.");
                cJSON* r = cJSON_Parse(s.c_str());
                std::string out = "Gagal membaca kurs.";
                if (r) {
                    cJSON* rt = cJSON_GetObjectItem(r, "rates");
                    cJSON* idr = cJSON_GetObjectItem(rt, "IDR");
                    if (cJSON_IsNumber(idr)) {
                        char buf[200];
                        double u = idr->valuedouble;
                        snprintf(buf, sizeof buf, "1 USD = %.0f IDR", u);
                        out = buf;
                        static const char* cur[] = {"EUR", "SGD", "JPY", "MYR", "SAR", "AUD"};
                        for (auto c : cur) {
                            cJSON* x = cJSON_GetObjectItem(rt, c);
                            if (cJSON_IsNumber(x) && x->valuedouble > 0) { snprintf(buf, sizeof buf, "; 1 %s = %.0f IDR", c, u / x->valuedouble); out += buf; }
                        }
                    }
                    cJSON_Delete(r);
                }
                return out;
            });
        mcp.AddTool("self.data.get_news",
            "Get the latest Indonesian news headlines (Antara).",
            PropertyList(),
            [](const PropertyList&) -> ReturnValue {
                std::string s;
                CydNet::FetchText("https://www.antaranews.com/rss/terkini.xml", s, 9000, 8000);
                if (s.empty()) return std::string("Gagal mengambil berita.");
                std::string out; int cnt = 0; size_t pos = s.find("<item>");
                while (pos != std::string::npos && cnt < 6) {
                    size_t a = s.find("<title>", pos), e = a == std::string::npos ? a : s.find("</title>", a);
                    if (e == std::string::npos) break;
                    std::string t = s.substr(a + 7, e - a - 7);
                    if (t.rfind("<![CDATA[", 0) == 0) { t = t.substr(9); size_t k = t.find("]]>"); if (k != std::string::npos) t.resize(k); }
                    out += std::to_string(++cnt) + ". " + t + "\n";
                    pos = s.find("<item>", e);
                }
                return out.empty() ? std::string("Tidak ada berita.") : out;
            });
    }

public:
    CydLinkC3Board() : boot_button_(BOOT_BUTTON_GPIO) {
        if (g_dormant_magic == DORMANT_MAGIC && esp_reset_reason() == ESP_RST_SW) {
            RunDormant();            // tidak kembali: keluar lewat restart
        }
        g_dormant_magic = 0;
        display_ = new CydDisplay();
        InitializeButtons();
        CydSetup::SeedWifi();
        InitializeLink();
        InitializeTools();
    }

    virtual Led* GetLed() override {
        static CydStatusLed led(LED_GPIO, LED_ACTIVE_LOW != 0);
        return &led;
    }

    virtual Display* GetDisplay() override {
        return display_;
    }

    virtual AudioCodec* GetAudioCodec() override {
        static UartAudioCodec audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            MIC_I2S_GPIO_SCK, MIC_I2S_GPIO_WS, MIC_I2S_GPIO_DIN);
        return &audio_codec;
    }
};

DECLARE_BOARD(CydLinkC3Board);
