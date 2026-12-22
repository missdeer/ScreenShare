#include "offer.h"
#include "crypto.h"
#include "templates.h"
#include <cstring>
#include <algorithm>

static const uint8_t kRemoteEndpointInfo[37] = {0x08, 0x00, 0x10, 0x01, 0x1a, 0x0a, 'M', 'a', 'c', 'm', 'i', 'n', 'i',
                                                '9',  ',',  '1',  0x22, 0x0b, '2',  '2', '3', '5', '.', '6', '3', '.',
                                                '5',  '.',  '2',  0x2a, 0x06, '2',  '6', 'A', '4', '3', '4'};

std::vector<uint8_t> template_raw(int mode, bool hdr)
{
    const uint8_t* p = kOfferAudio;
    size_t n = sizeof(kOfferAudio);
    if (mode == 7)
    {
        p = hdr ? kOfferVideoHdr : kOfferVideoStd;
        n = hdr ? sizeof(kOfferVideoHdr) : sizeof(kOfferVideoStd);
    }
    else if (mode != 8)
    {
        return {};
    }
    return std::vector<uint8_t>(p, p + n);
}

static uint32_t adler32(const uint8_t* p, size_t n)
{
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; ++i)
    {
        a = (a + p[i]) % 65521;
        b = (b + a) % 65521;
    }
    return (b << 16) | a;
}

std::vector<uint8_t> zlib_store(const std::vector<uint8_t>& data)
{
    std::vector<uint8_t> out = {0x78, 0x01};
    size_t off = 0;
    do
    {
        size_t chunk = std::min<size_t>(65535, data.size() - off);
        bool final = (off + chunk == data.size());
        out.push_back(final ? 0x01 : 0x00); // BFINAL | BTYPE=00 (stored)
        out.push_back((uint8_t)(chunk & 0xFF));
        out.push_back((uint8_t)(chunk >> 8));
        uint16_t nlen = (uint16_t)~(uint16_t)chunk;
        out.push_back((uint8_t)(nlen & 0xFF));
        out.push_back((uint8_t)(nlen >> 8));
        out.insert(out.end(), data.begin() + off, data.begin() + off + chunk);
        off += chunk;
    } while (off < data.size());
    uint32_t ad = adler32(data.data(), data.size());
    out.push_back((uint8_t)(ad >> 24));
    out.push_back((uint8_t)(ad >> 16));
    out.push_back((uint8_t)(ad >> 8));
    out.push_back((uint8_t)ad);
    return out;
}

std::vector<uint8_t> inflate_stored(const std::vector<uint8_t>& z, bool* ok)
{
    *ok = false;
    std::vector<uint8_t> out;
    if (z.size() < 6 || (z[0] & 0x0F) != 8)
    {
        return out;
    }
    if ((((uint16_t)z[0] << 8) | z[1]) % 31 != 0)
    {
        return out;
    }
    size_t i = 2;
    for (;;)
    {
        if (i + 5 > z.size() - 4)
        {
            return out;
        }
        uint8_t hdr = z[i];
        if ((hdr & 6) != 0)
        {
            return out; // only stored blocks
        }
        size_t len = (size_t)z[i + 1] | ((size_t)z[i + 2] << 8);
        size_t nlen = (size_t)z[i + 3] | ((size_t)z[i + 4] << 8);
        if ((len ^ 0xFFFF) != nlen || i + 5 + len > z.size() - 4)
        {
            return out;
        }
        out.insert(out.end(), z.begin() + i + 5, z.begin() + i + 5 + len);
        i += 5 + len;
        if (hdr & 1)
        {
            break;
        }
    }
    if (i + 4 != z.size())
    {
        return out;
    }
    uint32_t ad = ((uint32_t)z[i] << 24) | ((uint32_t)z[i + 1] << 16) | ((uint32_t)z[i + 2] << 8) | z[i + 3];
    if (ad != adler32(out.data(), out.size()))
    {
        return out;
    }
    *ok = true;
    return out;
}

static void put_be_varint10(uint8_t* p, uint64_t v)
{
    for (int i = 0; i < 10; ++i)
    {
        uint8_t b = (uint8_t)(v & 0x7F);
        v >>= 7;
        if (i < 9)
        {
            b |= 0x80;
        }
        p[i] = b;
    }
}

std::string uuid_upper_from(const uint8_t b[16])
{
    static const char* hex = "0123456789ABCDEF";
    std::string s;
    for (int i = 0; i < 16; ++i)
    {
        if (i == 4 || i == 6 || i == 8 || i == 10)
        {
            s.push_back('-');
        }
        s.push_back(hex[b[i] >> 4]);
        s.push_back(hex[b[i] & 15]);
    }
    return s;
}

std::string uuid_upper()
{
    uint8_t b[16];
    if (!rand_bytes(b, sizeof b))
    {
        return {};
    }
    b[6] = (uint8_t)((b[6] & 0x0F) | 0x40);
    b[8] = (uint8_t)((b[8] & 0x3F) | 0x80);
    return uuid_upper_from(b);
}

static void emit_string(std::vector<uint8_t>& o, const std::string& s)
{
    if (s.size() < 15)
    {
        o.push_back((uint8_t)(0x50 | s.size()));
    }
    else if (s.size() < 256)
    {
        o.push_back(0x5F);
        o.push_back(0x10);
        o.push_back((uint8_t)s.size());
    }
    else
    {
        o.push_back(0x5F);
        o.push_back(0x11);
        o.push_back((uint8_t)(s.size() >> 8));
        o.push_back((uint8_t)s.size());
    }
    o.insert(o.end(), s.begin(), s.end());
}

static void emit_bytes(std::vector<uint8_t>& o, const uint8_t* p, size_t n)
{
    if (n < 15)
    {
        o.push_back((uint8_t)(0x40 | n));
    }
    else if (n < 256)
    {
        o.push_back(0x4F);
        o.push_back(0x10);
        o.push_back((uint8_t)n);
    }
    else if (n < 65536)
    {
        o.push_back(0x4F);
        o.push_back(0x11);
        o.push_back((uint8_t)(n >> 8));
        o.push_back((uint8_t)n);
    }
    else
    {
        o.push_back(0x4F);
        o.push_back(0x12);
        o.push_back((uint8_t)(n >> 24));
        o.push_back((uint8_t)(n >> 16));
        o.push_back((uint8_t)(n >> 8));
        o.push_back((uint8_t)n);
    }
    o.insert(o.end(), p, p + n);
}

static void emit_int(std::vector<uint8_t>& o, uint64_t v)
{
    if (v < 256)
    {
        o.push_back(0x10);
        o.push_back((uint8_t)v);
    }
    else
    {
        o.push_back(0x11);
        o.push_back((uint8_t)(v >> 8));
        o.push_back((uint8_t)v);
    }
}

std::vector<uint8_t> build_offer_blob(int mode, bool hdr, uint32_t ssrc, const std::string& callId, uint64_t ntp64,
                                      bool request420)
{
    if (callId.empty() || callId.size() > UINT16_MAX || (ssrc & 0xF0000000u) == 0)
    {
        return {}; // must be a 5-byte varint to keep template layout
    }
    std::vector<uint8_t> raw = template_raw(mode, hdr);
    if (raw.size() < 32)
    {
        return {};
    }
    if (mode == 7)
    {
        // Request a single video tile (field 5.6) for the full-frame decoder.
        if (raw.size() <= 252 || raw[251] != 0x30 || raw[252] != 4)
        {
            return {};
        }
        raw[252] = 1;
        if (request420 && !hdr)
        {
            // Clearing bit 3 of field 5.8 requests HEVC Main 4:2:0 in SDR.
            if (raw.size() <= 257 || raw[255] != 0x40 || raw[256] != 0xFF || raw[257] != 0x01)
            {
                return {};
            }
            raw[256] = 0xF7;
        }
    }
    size_t ssrcOff = (mode == 8) ? 7 : 8;
    if (raw[ssrcOff - 1] != 0x08)
    {
        return {};
    }
    uint32_t v = ssrc;
    for (int i = 0; i < 5; ++i)
    {
        uint8_t b = (uint8_t)(v & 0x7F);
        v >>= 7;
        raw[ssrcOff + i] = i < 4 ? (uint8_t)(b | 0x80) : b;
    }
    // field 13 (NTP timestamp) is a fixed 10-byte varint; tag 0x68 sits 19 bytes before the end.
    if (raw[raw.size() - 19] != 0x68)
    {
        return {};
    }
    put_be_varint10(&raw[raw.size() - 18], ntp64);

    std::vector<uint8_t> z = zlib_store(raw);

    std::vector<uint8_t> o;
    const char hdrMagic[] = "bplist00";
    o.insert(o.end(), hdrMagic, hdrMagic + 8);
    std::vector<size_t> offs(9);
    offs[0] = o.size();
    // object 0: dict {1:5, 2:6, 3:7, 4:8}
    o.push_back(0xD4);
    o.insert(o.end(), {1, 2, 3, 4, 5, 6, 7, 8});
    offs[1] = o.size();
    emit_string(o, "avcMediaStreamOptionRemoteEndpointInfo");
    offs[2] = o.size();
    emit_string(o, "avcMediaStreamNegotiatorMode");
    offs[3] = o.size();
    emit_string(o, "avcMediaStreamNegotiatorMediaBlob");
    offs[4] = o.size();
    emit_string(o, "avcMediaStreamOptionCallID");
    offs[5] = o.size();
    emit_bytes(o, kRemoteEndpointInfo, sizeof(kRemoteEndpointInfo));
    offs[6] = o.size();
    emit_int(o, (uint64_t)mode);
    offs[7] = o.size();
    emit_bytes(o, z.data(), z.size());
    offs[8] = o.size();
    emit_string(o, callId);
    size_t tableOff = o.size();
    for (size_t i = 0; i < 9; ++i)
    {
        o.push_back((uint8_t)(offs[i] >> 8));
        o.push_back((uint8_t)offs[i]);
    }
    uint8_t trailer[32] = {0};
    trailer[6] = 2;  // offsetIntSize
    trailer[7] = 1;  // objectRefSize
    trailer[15] = 9; // numObjects
    trailer[23] = 0; // topObject
    trailer[24] = (uint8_t)(tableOff >> 56);
    trailer[25] = (uint8_t)(tableOff >> 48);
    trailer[26] = (uint8_t)(tableOff >> 40);
    trailer[27] = (uint8_t)(tableOff >> 32);
    trailer[28] = (uint8_t)(tableOff >> 24);
    trailer[29] = (uint8_t)(tableOff >> 16);
    trailer[30] = (uint8_t)(tableOff >> 8);
    trailer[31] = (uint8_t)tableOff;
    o.insert(o.end(), trailer, trailer + 32);
    return o;
}
