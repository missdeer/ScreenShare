#include "media.h"
#include <cstring>

void HevcDepacketizer::reset() {
    au_.clear();
    haveTs_ = false;
    ts_ = 0;
    nalCount_ = 0;
}

void HevcDepacketizer::append_nal(const uint8_t* nal, size_t len) {
    static const uint8_t sc[4] = {0, 0, 0, 1};
    au_.insert(au_.end(), sc, sc + 4);
    au_.insert(au_.end(), nal, nal + len);
    nalCount_++;
}

bool HevcDepacketizer::feed(uint32_t timestamp, bool marker, const uint8_t* payload, size_t len,
                            std::vector<uint8_t>& au) {
    bool flush = false;
    if (haveTs_ && timestamp != ts_) {
        // timestamp change: previous access unit is complete
        flush = true;
    } else if (!haveTs_) {
        haveTs_ = true;
        ts_ = timestamp;
    }
    if (flush) {
        au.swap(au_);
        au_.clear();
        nalCount_ = 0;
        ts_ = timestamp;
    }
    if (len >= 2) {
        uint8_t nalType = (uint8_t)((payload[0] >> 1) & 0x3F);
        if (nalType == 48) { // AP: aggregation packet
            size_t off = 2;
            while (off + 2 <= len) {
                size_t sz = ((size_t)payload[off] << 8) | payload[off + 1];
                off += 2;
                if (off + sz > len) break;
                if (sz >= 2) append_nal(payload + off, sz);
                off += sz;
            }
        } else if (nalType == 49) { // FU: fragmentation unit
            if (len >= 4) {
                uint8_t fuHdr = payload[2];
                bool start = (fuHdr & 0x80) != 0;
                bool end = (fuHdr & 0x40) != 0;
                uint8_t type = fuHdr & 0x3F;
                if (start) {
                    uint8_t nalHdr[2] = {(uint8_t)((payload[0] & 0x81) | (type << 1)), payload[1]};
                    static const uint8_t sc[4] = {0, 0, 0, 1};
                    au_.insert(au_.end(), sc, sc + 4);
                    au_.insert(au_.end(), nalHdr, nalHdr + 2);
                    au_.insert(au_.end(), payload + 3, payload + len);
                    if (end && len >= 4) nalCount_++;
                } else if (!au_.empty()) {
                    au_.insert(au_.end(), payload + 3, payload + len);
                    if (end) nalCount_++;
                }
            }
        } else { // single NAL unit packet
            append_nal(payload, len);
        }
    }
    if (marker && !au_.empty() && !flush) {
        au.swap(au_);
        au_.clear();
        nalCount_ = 0;
        haveTs_ = false;
        return true;
    }
    return flush;
}
