#include "notify_player.h"
#include <esp_heap_caps.h>
#include <esp_timer.h>
#include <esp_system.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>

#include <esp_log.h>

#include "board.h"
#include "http.h"
#include "ogg_demuxer.h"
#include "webm_demuxer.h"

namespace {
constexpr int kHttpTimeoutMs = 10000;
constexpr size_t kHttpReadBufferSize = 1024;
constexpr uint32_t kNotifyTaskStackSize = 8192;
constexpr UBaseType_t kNotifyTaskPriority = 2;
const char* TAG = "NotifyPlayer";

bool IsSupportedUrl(const std::string& url) {
    return url.compare(0, 7, "http://") == 0 || url.compare(0, 8, "https://") == 0;
}
}  // namespace

NotifyPlayer::NotifyPlayer(AudioService& audio_service) : audio_service_(audio_service) {}

NotifyPlayer::~NotifyPlayer() { Stop(); }

bool NotifyPlayer::Start(std::string audio_url, std::vector<NotifySubtitle> subtitles,
                         uint32_t playback_id, SubtitleCallback subtitle_callback,
                         FinishedCallback finished_callback) {
    if (playback_id == 0 || !IsSupportedUrl(audio_url)) {
        return false;
    }

    std::stable_sort(subtitles.begin(), subtitles.end(),
                     [](const NotifySubtitle& left, const NotifySubtitle& right) {
                         return left.start_ms < right.start_ms;
                     });

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (active_ || worker_running_) {
            return false;
        }
        audio_url_ = std::move(audio_url);
        subtitles_ = std::move(subtitles);
        displayed_text_.clear();
        subtitle_callback_ = std::move(subtitle_callback);
        finished_callback_ = std::move(finished_callback);
        playback_id_ = playback_id;
        last_playback_position_ms_ = 0;
        underrun_count_ = 0;
        next_subtitle_index_ = 0;
        active_ = true;
        worker_running_ = true;
        cancelled_ = false;
        http_finished_ = false;
        stream_started_ = false;
        playback_drained_ = false;
        completion_reported_ = false;
    }

    BaseType_t created = xTaskCreate(WorkerEntry, "notify_http", kNotifyTaskStackSize, this,
                                     kNotifyTaskPriority, &task_handle_);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "Failed to create notification HTTP task");
        std::lock_guard<std::mutex> lock(mutex_);
        active_ = false;
        worker_running_ = false;
        cancelled_ = true;
        task_handle_ = nullptr;
        return false;
    }
    return true;
}

void NotifyPlayer::Stop() {
    std::lock_guard<std::mutex> lock(mutex_);
    cancelled_ = true;
    active_ = false;
    subtitles_.clear();
    subtitle_callback_ = nullptr;
    finished_callback_ = nullptr;
}

bool NotifyPlayer::IsActive(uint32_t playback_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_ && (playback_id == 0 || playback_id == playback_id_);
}

bool NotifyPlayer::IsBusy() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_ || worker_running_;
}

bool NotifyPlayer::IsCancelled(uint32_t playback_id) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return cancelled_ || !active_ || playback_id != playback_id_;
}

void NotifyPlayer::OnPlaybackProgress(uint32_t playback_id, uint32_t media_position_ms) {
    SubtitleCallback callback;
    std::string text;
    bool subtitle_changed = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_ || playback_id != playback_id_) {
            return;
        }
        last_playback_position_ms_ = media_position_ms;
        while (next_subtitle_index_ < subtitles_.size() &&
               subtitles_[next_subtitle_index_].start_ms <= media_position_ms) {
            text = subtitles_[next_subtitle_index_].text;
            ++next_subtitle_index_;
            subtitle_changed = true;
        }
        if (!subtitle_changed || text == displayed_text_) {
            return;
        }
        displayed_text_ = text;
        callback = subtitle_callback_;
    }
    if (callback) {
        callback(playback_id, text);
    }
}

NotifyPlayer::FinishedCallback NotifyPlayer::CompleteLocked(uint32_t& playback_id) {
    if (completion_reported_ || !active_) {
        return nullptr;
    }
    completion_reported_ = true;
    active_ = false;
    playback_id = playback_id_;
    return finished_callback_;
}

void NotifyPlayer::OnPlaybackDrained() {
    FinishedCallback callback;
    uint32_t playback_id = 0;
    uint32_t underrun_count = 0;
    uint32_t media_position_ms = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!active_) {
            return;
        }
        playback_drained_ = true;
        if (http_finished_) {
            callback = CompleteLocked(playback_id);
        } else if (stream_started_) {
            underrun_count = ++underrun_count_;
            media_position_ms = last_playback_position_ms_;
        }
    }
    if (underrun_count != 0) {
        ESP_LOGW(TAG, "Notification playback underrun #%lu at %lu ms",
                 static_cast<unsigned long>(underrun_count),
                 static_cast<unsigned long>(media_position_ms));
    }
    if (callback) {
        callback(playback_id, true);
    }
}

void NotifyPlayer::WorkerEntry(void* arg) {
    auto* player = static_cast<NotifyPlayer*>(arg);
    player->WorkerTask();
    vTaskDelete(nullptr);
}

void NotifyPlayer::WorkerTask() {
    std::string audio_url;
    uint32_t playback_id = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        audio_url = audio_url_;
        playback_id = playback_id_;
    }

    bool success = false;
    std::string alt_url;                   // alamat cadangan (klien YouTube lain), dipisah dengan \x01; dipakai bila yang pertama ditolak (403)
    {
        size_t sep = audio_url.find('\x01');
        if (sep != std::string::npos) { alt_url = audio_url.substr(sep + 1); audio_url.resize(sep); }
    }
    int last_status = 0;
    // googlevideo (YouTube) menolak permintaan tanpa batas atau terlalu besar (403, dites 2026-12-02); permintaan ber-range 1 MB diterima.
    // Jadi audio YouTube diambil per potongan 1 MB lewat parameter &range=awal-akhir, dengan demuxer yang sama untuk seluruh aliran.
    const bool is_yt = audio_url.find("videoplayback") != std::string::npos;
    const size_t kChunk = 1024 * 1024;
    std::unique_ptr<OggDemuxer> ogg;
    std::unique_ptr<WebmDemuxer> webm;     // dipilih dari byte pertama: "OggS" atau header EBML (WebM)
    uint32_t media_position_ms = 0;
    bool packet_error = false;
    auto on_packet =
        [this, playback_id, &media_position_ms, &packet_error](
            const uint8_t* data, int sample_rate, int frame_duration_ms, size_t size) {
            if (packet_error || IsCancelled(playback_id)) {
                packet_error = true;
                return;
            }

            auto packet = std::make_unique<AudioStreamPacket>();
            packet->sample_rate = sample_rate;
            packet->frame_duration = frame_duration_ms;
            packet->playback_id = playback_id;
            packet->media_position_ms = media_position_ms;
            packet->payload.assign(data, data + size);

            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (cancelled_ || !active_ || playback_id != playback_id_) {
                    packet_error = true;
                    return;
                }
                playback_drained_ = false;
            }

            if (!audio_service_.PushPacketToDecodeQueue(std::move(packet), true)) {
                packet_error = true;
                return;
            }
            {
                std::lock_guard<std::mutex> lock(mutex_);
                stream_started_ = true;
            }
            media_position_ms += frame_duration_ms;
        };

    if (is_yt) {
        // Decoder 16 kHz / 20 ms disiapkan SEBELUM koneksi TLS: kalau dibuat setelah paket pertama, alokasinya menghabiskan blok 16 KB
        // yang dibutuhkan TLS untuk record berikutnya (alloc gagal, aliran putus, dites 2026-12-02).
        if (audio_url.compare(0, 8, "https://") == 0) audio_service_.ReleaseEncoder();   // HTTP polos tidak butuh blok TLS; mikrofon tidak dipakai saat lagu; bebaskan puluhan KB untuk TLS
        audio_service_.PrepareDecoder(16000, 20);
        ESP_LOGI(TAG, "RAM sebelum TLS: bebas %u, blok terbesar %u", (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    uint64_t pos = 0;
    int retries = 0;
    bool finished = false;
    for (int part = 0; !finished && !packet_error && !IsCancelled(playback_id); part++) {
        auto http = Board::GetInstance().GetNetwork()->CreateHttp(0);
        if (!http) break;
        http->SetTimeout(is_yt ? kHttpTimeoutMs : 45000);   // server HP (HTTP polos) boleh jeda sesaat tanpa memutus lagu
        http->SetHeader("Accept", "audio/ogg, application/ogg, audio/webm, */*");
        std::string url = audio_url;
        if (is_yt) {
            url += "&range=" + std::to_string(pos) + "-" + std::to_string(pos + kChunk - 1);
            // URL googlevideo terikat ke klien yang memintanya (parameter c=IOS / c=ANDROID); samakan User-Agent
            if (audio_url.find("c=ANDROID_VR") != std::string::npos)
                http->SetHeader("User-Agent", "com.google.android.apps.youtube.vr.oculus/1.65.10 (Linux; U; Android 12L; eureka-user Build/SQ3A.220605.009.A1) gzip");
            else if (audio_url.find("c=ANDROID") != std::string::npos)
                http->SetHeader("User-Agent", "com.google.android.youtube/20.10.38 (Linux; U; Android 14) gzip");
            else if (audio_url.find("c=IOS") != std::string::npos)
                http->SetHeader("User-Agent", "com.google.ios.youtube/20.10.4 (iPhone16,2; U; CPU iOS 18_3_2 like Mac OS X;)");
        }
        http->SetHeader("Accept-Encoding", "identity");
        last_status = 0;
        bool bad = false;
        bool ended = false;          // server menutup aliran dengan bersih (read mengembalikan 0)
        size_t got = 0;
        auto opened = http->Open("GET", url);
        if (is_yt) ESP_LOGI(TAG, "potongan %d dibuka: RAM bebas %u, blok terbesar %u", part, (unsigned)esp_get_free_heap_size(),
                            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        if (opened) {
            auto status = http->GetStatusCode();
            if (is_yt) {
                size_t cp = audio_url.find("&c=");
                if (cp == std::string::npos) cp = audio_url.find("?c=");
                if (cp != std::string::npos) cp += 1;
                ESP_LOGI(TAG, "potongan %d: HTTP %d, klien %s", part, status ? *status : -1,
                         cp == std::string::npos ? "?" : audio_url.substr(cp + 2, audio_url.find('&', cp) == std::string::npos ? 12 : audio_url.find('&', cp) - cp - 2).c_str());
            }
            if (status && *status >= 200 && *status < 300 && !IsCancelled(playback_id)) {
                std::array<char, kHttpReadBufferSize> buffer;
                while (!packet_error && !IsCancelled(playback_id)) {
                    auto size = http->Read(buffer.data(), buffer.size());
                    if (!size) {
                        ESP_LOGE(TAG, "Notification HTTP read failed: %s", size.error().ToString().c_str());
                        bad = true;
                        break;
                    }
                    if (*size == 0) { ended = true; break; }
                    got += *size;
                    if (is_yt) {                                  // diagnosa RAM: catat tiap ~1 detik selama pemutaran
                        static int64_t last_log_us = 0;
                        int64_t nowu = esp_timer_get_time();
                        if (nowu - last_log_us > 1000000) {
                            last_log_us = nowu;
                            ESP_LOGI(TAG, "RAM main: unduh %u KB, bebas %u, blok terbesar %u, terkecil-pernah %u, tugas %u",
                                     (unsigned)((pos + got) / 1024), (unsigned)esp_get_free_heap_size(),
                                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                                     (unsigned)esp_get_minimum_free_heap_size(), (unsigned)uxTaskGetNumberOfTasks());
                        }
                    }
                    const uint8_t* bytes = reinterpret_cast<const uint8_t*>(buffer.data());
                    if (!ogg && !webm) {
                        if (*size >= 4 && bytes[0] == 0x1A && bytes[1] == 0x45 && bytes[2] == 0xDF && bytes[3] == 0xA3) {
                            webm = std::make_unique<WebmDemuxer>();
                            webm->OnPacket(on_packet);
                        } else {
                            ogg = std::make_unique<OggDemuxer>();
                            ogg->OnPacket(on_packet);
                        }
                    }
                    if (webm) {
                        webm->Process(bytes, *size);
                        if (webm->HasError()) packet_error = true;
                    } else {
                        ogg->Process(bytes, *size);
                        if (ogg->HasError()) packet_error = true;
                    }
                }
            } else if (!status) {
                ESP_LOGE(TAG, "Notification HTTP status failed: %s", status.error().ToString().c_str());
                bad = true;
            } else if (is_yt && pos > 0 && *status == 416) {
                ended = true;          // potongan berikutnya di luar ukuran berkas: aliran sudah habis
            } else {
                ESP_LOGE(TAG, "Notification HTTP request returned status %d", *status);
                last_status = *status;
                bad = true;
            }
        } else {
            ESP_LOGE(TAG, "Failed to open notification HTTP request: %s", opened.error().ToString().c_str());
            bad = true;
        }
        http->Close();
        http.reset();
        if (is_yt && bad && !packet_error && !IsCancelled(playback_id) && retries < 4 && (got > 0 || part == 0 || last_status == 403)) {
            if ((last_status == 403 || got == 0) && !alt_url.empty()) {   // ditolak/macet tanpa data: coba alamat klien lain
                ESP_LOGW(TAG, "YouTube menolak/macet (status %d): pakai alamat klien cadangan", last_status);
                size_t sp = alt_url.find('\x01');
                if (sp == std::string::npos) { audio_url = alt_url; alt_url.clear(); }
                else { audio_url = alt_url.substr(0, sp); alt_url.erase(0, sp + 1); }
            }
            // putus karena RAM/jaringan: sambung lagi tepat di byte terakhir yang sudah diterima (aliran demuxer tetap utuh)
            retries++;
            pos += got;
            ESP_LOGW(TAG, "Sambung ulang %d/4 di byte %llu: RAM bebas %u, blok terbesar %u", retries, (unsigned long long)pos,
                     (unsigned)esp_get_free_heap_size(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            vTaskDelay(pdMS_TO_TICKS(400));
            continue;
        }
        if (bad || packet_error || IsCancelled(playback_id)) break;
        pos += got;
        if (!is_yt || got < kChunk) {   // bukan YouTube: satu permintaan utuh; YouTube: potongan terakhir lebih pendek dari 1 MB
            if (ended || (is_yt && got < kChunk)) {
                success = webm ? webm->Finish() : (ogg ? ogg->Finish() : false);
                if (!success) ESP_LOGE(TAG, "Notification Ogg stream ended before a complete audio stream");
            }
            finished = true;
        }
    }

    if (is_yt) {
        audio_service_.RestoreEncoder();
        if (!audio_service_.HasEncoder()) {              // RAM terlalu terpecah: mulai ulang sekarang agar mikrofon pulih
            ESP_LOGE(TAG, "Encoder tak pulih setelah lagu, restart");
            vTaskDelay(pdMS_TO_TICKS(1500));
            esp_restart();
        }
    }

    FinishedCallback callback;
    uint32_t completed_playback_id = 0;
    bool report_success = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        worker_running_ = false;
        task_handle_ = nullptr;
        if (!cancelled_ && active_ && playback_id == playback_id_) {
            if (!success) {
                callback = CompleteLocked(completed_playback_id);
            } else {
                http_finished_ = true;
                if (playback_drained_) {
                    callback = CompleteLocked(completed_playback_id);
                    report_success = true;
                }
            }
        }
    }
    if (callback) {
        callback(completed_playback_id, report_success);
    }
}
