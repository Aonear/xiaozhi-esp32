#ifndef WEBM_DEMUXER_H_
#define WEBM_DEMUXER_H_

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <functional>
#include <utility>

// Pembaca WebM (Matroska) streaming untuk satu trek audio Opus (mis. itag 251 YouTube).
// Parser datar: Segment/Cluster/BlockGroup hanya "dimasuki"; elemen lain dilewati sesuai ukuran, jadi ukuran tak diketahui (live) aman.
// Antarmuka sengaja sama dengan OggDemuxer. Paket Opus dikirim satu per satu lewat callback.
class WebmDemuxer {
public:
    WebmDemuxer() { Reset(); }
    void Reset();
    size_t Process(const uint8_t* data, size_t size);
    bool Finish() const { return !has_error_ && packet_count_ > 0; }
    bool HasError() const { return has_error_; }
    size_t PacketCount() const { return packet_count_; }
    void OnPacket(std::function<void(const uint8_t* data, int sample_rate, int frame_duration_ms, size_t len)> cb) {
        on_packet_ = std::move(cb);
    }
    static int OpusDurationMs(const uint8_t* data, size_t size);
    static constexpr int kDecodeRate = 16000;       // dekode langsung ke 16 kHz: hemat CPU dan sama dengan keluaran ke CYD

private:
    enum State : uint8_t { ST_ID, ST_SIZE, ST_BODY, ST_SKIP };
    static constexpr size_t kMaxBlock = 3072;
    State state_ = ST_ID;
    uint8_t hdr_[8];
    uint8_t hlen_ = 0, need_ = 0;
    uint32_t id_ = 0;
    uint64_t skip_ = 0;
    size_t body_len_ = 0, body_got_ = 0;
    uint8_t body_[kMaxBlock];
    bool has_error_ = false;
    size_t packet_count_ = 0;
    std::function<void(const uint8_t*, int, int, size_t)> on_packet_;
    void HandleBlock();
};

#endif
