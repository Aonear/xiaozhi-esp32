#include "webm_demuxer.h"

namespace {
constexpr uint32_t ID_SEGMENT = 0x18538067, ID_CLUSTER = 0x1F43B675, ID_BLOCKGROUP = 0xA0;
constexpr uint32_t ID_SIMPLEBLOCK = 0xA3, ID_BLOCK = 0xA1;
inline int VintLen(uint8_t b) {                   // panjang vint dari bit pertama yang bernilai 1; 0 kalau byte nol (tidak sah)
    for (int i = 0; i < 8; i++) if (b & (0x80 >> i)) return i + 1;
    return 0;
}
}  // namespace

void WebmDemuxer::Reset() {
    state_ = ST_ID; hlen_ = 0; need_ = 0; id_ = 0; skip_ = 0; body_len_ = 0; body_got_ = 0;
    has_error_ = false; packet_count_ = 0;
}

int WebmDemuxer::OpusDurationMs(const uint8_t* d, size_t n) {
    if (!d || n == 0) return -1;
    const uint8_t toc = d[0], cfg = toc >> 3;
    int us;
    if (cfg < 12) { static const int s[] = {10000, 20000, 40000, 60000}; us = s[cfg & 3]; }
    else if (cfg < 16) us = (cfg & 1) ? 20000 : 10000;
    else { static const int c[] = {2500, 5000, 10000, 20000}; us = c[cfg & 3]; }
    int frames;
    switch (toc & 3) {
        case 0: frames = 1; break;
        case 1: case 2: frames = 2; break;
        default: if (n < 2) return -1; frames = d[1] & 0x3f; break;
    }
    int total = us * frames;
    if (frames == 0 || total > 120000 || total % 1000 != 0) return -1;
    return total / 1000;
}

void WebmDemuxer::HandleBlock() {
    // [trek (vint)] [waktu 2 byte] [flag 1 byte] [data]; hanya tanpa lacing
    if (body_len_ < 5) return;
    int tl = VintLen(body_[0]);
    if (tl == 0 || body_len_ < (size_t)tl + 4) return;
    uint8_t flags = body_[tl + 2];
    if (flags & 0x06) return;                        // lacing: tidak dipakai YouTube untuk Opus
    const uint8_t* p = body_ + tl + 3;
    size_t n = body_len_ - (tl + 3);
    int ms = OpusDurationMs(p, n);
    if (ms < 10) return;                             // 2.5/5 ms atau rusak: lewati (dekoder disetel per 10 ms ke atas)
    packet_count_++;
    if (on_packet_) on_packet_(p, kDecodeRate, ms, n);
}

size_t WebmDemuxer::Process(const uint8_t* data, size_t size) {
    size_t i = 0;
    while (i < size && !has_error_) {
        switch (state_) {
        case ST_ID: {
            uint8_t b = data[i++];
            if (hlen_ == 0) {
                int l = VintLen(b);
                if (l == 0 || l > 4) { has_error_ = true; break; }
                need_ = (uint8_t)l;
            }
            hdr_[hlen_++] = b;
            if (hlen_ == need_) {
                id_ = 0;
                for (int k = 0; k < hlen_; k++) id_ = (id_ << 8) | hdr_[k];
                hlen_ = 0; need_ = 0; state_ = ST_SIZE;
            }
            break;
        }
        case ST_SIZE: {
            uint8_t b = data[i++];
            if (hlen_ == 0) {
                int l = VintLen(b);
                if (l == 0) { has_error_ = true; break; }
                need_ = (uint8_t)l;
            }
            hdr_[hlen_++] = b;
            if (hlen_ == need_) {
                int l = need_;
                uint64_t v = hdr_[0] & (0xFF >> l);
                bool unknown = (v == (uint64_t)(0xFF >> l));
                for (int k = 1; k < l; k++) { if (hdr_[k] != 0xFF) unknown = false; v = (v << 8) | hdr_[k]; }
                hlen_ = 0; need_ = 0;
                if (id_ == ID_SEGMENT || id_ == ID_CLUSTER || id_ == ID_BLOCKGROUP) { state_ = ST_ID; }    // masuk ke dalam
                else if (unknown) { has_error_ = true; }
                else if (id_ == ID_SIMPLEBLOCK || id_ == ID_BLOCK) {
                    if (v > kMaxBlock) { skip_ = v; state_ = ST_SKIP; }
                    else { body_len_ = (size_t)v; body_got_ = 0; state_ = body_len_ ? ST_BODY : ST_ID; }
                } else { skip_ = v; state_ = skip_ ? ST_SKIP : ST_ID; }
            }
            break;
        }
        case ST_BODY: {
            size_t take = body_len_ - body_got_;
            if (take > size - i) take = size - i;
            memcpy(body_ + body_got_, data + i, take);
            body_got_ += take; i += take;
            if (body_got_ == body_len_) { HandleBlock(); state_ = ST_ID; }
            break;
        }
        case ST_SKIP: {
            uint64_t take = skip_;
            if (take > size - i) take = size - i;
            skip_ -= take; i += (size_t)take;
            if (skip_ == 0) state_ = ST_ID;
            break;
        }
        }
    }
    return i;
}
