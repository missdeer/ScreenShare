#include "media.h"

// Bound a single unfinished frame even if the sender never sets the RTP marker.
static constexpr size_t maxAccessUnit = 64 * 1024 * 1024;

void HevcDepacketizer::reset()
{
    au_.clear();
    dropping_ = false;
    fragmentType_ = -1;
    nalCount_ = 0;
    lastNalCount_ = 0;
}

bool HevcDepacketizer::append_nal(const uint8_t* nal, size_t len)
{
    static constexpr uint8_t sc[] = {0, 0, 0, 1};
    if (len < 2 || len > maxAccessUnit - sizeof sc || au_.size() > maxAccessUnit - sizeof sc - len)
    {
        return false;
    }
    au_.insert(au_.end(), sc, sc + sizeof sc);
    au_.insert(au_.end(), nal, nal + len);
    ++nalCount_;
    return true;
}

bool HevcDepacketizer::feed(uint16_t sequence, uint32_t timestamp, bool marker, const uint8_t* payload, size_t len,
                            std::vector<uint8_t>& au)
{
    if (timestamp != ts_)
    {
        // A new timestamp cannot complete a previous frame with a missing marker.
        reset();
        ts_ = timestamp;
    }
    auto discard = [&]()
    {
        reset();
        dropping_ = !marker;
        return false;
    };
    if (dropping_ || (!au_.empty() && sequence != nextSeq_) || len < 2 || len > maxAccessUnit)
    {
        return discard();
    }
    nextSeq_ = uint16_t(sequence + 1);
    const uint8_t nalType = (payload[0] >> 1) & 0x3F;
    if (fragmentType_ >= 0 && nalType != 49)
    {
        return discard();
    }
    if (nalType == 48)
    {
        size_t off = 2;
        unsigned count = 0;
        while (off + 2 <= len)
        {
            const size_t sz = (size_t(payload[off]) << 8) | payload[off + 1];
            off += 2;
            if (sz > len - off || !append_nal(payload + off, sz))
            {
                return discard();
            }
            ++count;
            off += sz;
        }
        if (off != len || count < 2)
        {
            return discard();
        }
    }
    else if (nalType == 49)
    {
        if (len < 4)
        {
            return discard();
        }
        const bool start = (payload[2] & 0x80) != 0;
        const bool end = (payload[2] & 0x40) != 0;
        const uint8_t type = payload[2] & 0x3F;
        if (start)
        {
            const uint8_t header[] = {uint8_t((payload[0] & 0x81) | (type << 1)), payload[1]};
            if (end || fragmentType_ >= 0 || !append_nal(header, sizeof header))
            {
                return discard();
            }
            fragmentType_ = type;
        }
        else if (fragmentType_ != type)
        {
            return discard();
        }
        if (len - 3 > maxAccessUnit - au_.size() || (marker && !end))
        {
            return discard();
        }
        au_.insert(au_.end(), payload + 3, payload + len);
        if (end)
        {
            fragmentType_ = -1;
        }
    }
    else if (nalType >= 50 || !append_nal(payload, len))
    {
        return discard();
    }

    if (!marker)
    {
        return false;
    }
    au.swap(au_);
    au_.clear();
    lastNalCount_ = nalCount_;
    nalCount_ = 0;
    return true;
}
