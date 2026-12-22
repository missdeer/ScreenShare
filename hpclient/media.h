// HEVC RTP (RFC 7798) depacketizer producing Annex-B access units.
#pragma once
#include <cstdint>
#include <cstddef>
#include <vector>

class HevcDepacketizer
{
  public:
    // Feeds one RTP payload (RTP header already stripped). Returns true and fills `au`
    // (Annex-B framed NAL units) when an access unit completes.
    bool feed(uint16_t sequence, uint32_t timestamp, bool marker, const uint8_t* payload, size_t len,
              std::vector<uint8_t>& au);
    void reset();
    uint32_t lastNalCount() const
    {
        return lastNalCount_;
    }

  private:
    bool append_nal(const uint8_t* nal, size_t len);
    std::vector<uint8_t> au_;
    bool dropping_ = false;
    int fragmentType_ = -1;
    uint16_t nextSeq_ = 0;
    uint32_t ts_ = 0;
    uint32_t nalCount_ = 0;
    uint32_t lastNalCount_ = 0;
};
