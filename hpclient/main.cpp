// Windows (Win32) viewer implementing the Apple Screen Sharing "High Performance" (AVC) mode:
// RFB TCP control channel + DH auth + msg 0x1C + encoding-1010 media setup + SRTP/SRTCP +
// HEVC RTP depacketization + FFmpeg decode + Direct3D 11 render.
// See re_out/HP_PROTOCOL.md for the protocol notes.
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <shellapi.h>
#include <memory>
extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/pixdesc.h>
}
#include <cstdio>
#include <charconv>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <atomic>
#include <algorithm>
#include <array>
#include <chrono>
#include <climits>
#include <functional>
#include <utility>

#include "crypto.h"
#include "offer.h"
#include "media.h"
#include "renderer.h"
#include "qsv.h"
#include "input.h"
#include "clipboard.h"
#include "resource.h"
#include "templates.h"
#include "dh_vector.h"

static bool g_verbose = false;
#define LOG(...)                                                                                                       \
    do                                                                                                                 \
    {                                                                                                                  \
        fprintf(stderr, __VA_ARGS__);                                                                                  \
        fflush(stderr);                                                                                                \
    } while (0)
#define VLOG(...)                                                                                                      \
    do                                                                                                                 \
    {                                                                                                                  \
        if (g_verbose)                                                                                                 \
        {                                                                                                              \
            fprintf(stderr, __VA_ARGS__);                                                                              \
            fflush(stderr);                                                                                            \
        }                                                                                                              \
    } while (0)

static uint16_t rd_be16(const uint8_t* p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}
static uint32_t rd_be32(const uint8_t* p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void wr_be16(uint8_t* p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}
static void wr_be32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static std::atomic<bool> g_stop{false};

static const char* ffmpeg_backend(HwDec mode)
{
    switch (mode)
    {
    case HwDec::D3d11va: return "d3d11va";
    case HwDec::D3d12va: return "d3d12va";
    case HwDec::Dxva2: return "dxva2";
    case HwDec::Amf: return "amf";
    default: return nullptr;
    }
}

static bool parse_hwdec(const char* value, HwDec& mode)
{
    for (HwDec backend : {HwDec::D3d11va, HwDec::D3d12va, HwDec::Dxva2, HwDec::Amf})
    {
        if (!_stricmp(value, ffmpeg_backend(backend)))
        {
            mode = backend;
            return true;
        }
    }
    if (!_stricmp(value, "auto"))
        mode = HwDec::Auto;
    else if (!_stricmp(value, "nvdec"))
        mode = HwDec::Nvdec;
    else if (!_stricmp(value, "qsv"))
        mode = HwDec::Qsv;
    else if (!_stricmp(value, "software"))
        mode = HwDec::Software;
    else
        return false;
    return true;
}

static bool parse_u16(std::string_view text, uint16_t& value)
{
    const char* begin = text.data();
    const char* end = begin + text.size();
    const auto result = std::from_chars(begin, end, value);
    return result.ec == std::errc{} && result.ptr == end;
}

static bool parse_banner(std::string_view banner, uint16_t& major, uint16_t& minor)
{
    return banner.size() == 12 && banner.substr(0, 4) == "RFB " && banner[7] == '.' && banner[11] == '\n' &&
           parse_u16(banner.substr(4, 3), major) && parse_u16(banner.substr(8, 3), minor);
}

static bool pack_credentials(const std::string& user, const std::string& pass, std::array<uint8_t, 128>& creds)
{
    constexpr size_t fieldSize = 64;
    if (user.size() >= fieldSize || pass.size() >= fieldSize)
    {
        return false;
    }
    creds.fill(0);
    memcpy(creds.data(), user.c_str(), user.size() + 1);
    memcpy(creds.data() + fieldSize, pass.c_str(), pass.size() + 1);
    return true;
}

static bool supports_dynamic_resolution(uint32_t serverFlags, const uint8_t* cmds)
{
    // ServerInit only defines the display limit when the display-info bit is set.
    const bool hasLimit = serverFlags & 0x10;
    const unsigned maxDisplays = (serverFlags >> 5) & 7;
    return (cmds[3] & 0x04) && (!hasLimit || maxDisplays > 0);
}

static SIZE display_pixels(LONG width, LONG height)
{
    if (width <= 0 || height <= 0)
    {
        return {};
    }
    // Keep HEVC dimensions even and within the Mac viewer's default dynamic range.
    return {std::clamp(width, 800L, 3840L) & ~1L, std::clamp(height, 600L, 2160L) & ~1L};
}

// ------------------------------------------------------------------ self check

static bool hex_eq(const std::vector<uint8_t>& v, const char* hex)
{
    std::string s;
    for (uint8_t b : v)
    {
        char t[3];
        snprintf(t, sizeof t, "%02x", b);
        s += t;
    }
    return s == hex;
}

static int run_selfcheck()
{
    int fails = 0;
    auto check = [&](bool ok, const char* name)
    {
        printf("%s %s\n", ok ? "PASS" : "FAIL", name);
        if (!ok)
        {
            fails++;
        }
    };

    {
        HwDec mode;
        check(parse_hwdec("auto", mode) && mode == HwDec::Auto &&
                  parse_hwdec("QSV", mode) && mode == HwDec::Qsv &&
                  parse_hwdec("nvdec", mode) && mode == HwDec::Nvdec &&
                  parse_hwdec("D3D11VA", mode) && mode == HwDec::D3d11va &&
                  parse_hwdec("d3d12va", mode) && mode == HwDec::D3d12va &&
                  parse_hwdec("dxva2", mode) && mode == HwDec::Dxva2 &&
                  parse_hwdec("amf", mode) && mode == HwDec::Amf &&
                  parse_hwdec("software", mode) && mode == HwDec::Software &&
                  !parse_hwdec("", mode) && !parse_hwdec("unknown", mode),
              "hardware decoder selection");
    }
    {
        const std::wstring sample = L"复制 \U0001f4cb\r\nsecond line";
        auto plain = clipboard_packet(sample, false);
        check(plain.size() > 8 && plain[0] == 6 && rd_be32((const uint8_t*)plain.data() + 4) == plain.size() - 8 &&
                  plain.substr(8) == u8"复制 \U0001f4cb\nsecond line" && clipboard_text(plain.substr(8)) == sample,
              "clipboard UTF-8 and line endings");
        auto packed = clipboard_packet(sample, true);
        if (packed.size() > 16) {
            const auto* header = reinterpret_cast<const uint8_t*>(packed.data());
            uint32_t size = rd_be32(header + 8);
            auto payload = packed.substr(16);
            check(header[0] == 0x1f && !header[2] && rd_be32(header + 12) == payload.size() &&
                      clipboard_text(payload, size) == sample, "packed clipboard round trip");
            check(clipboard_text(payload, size - 1).empty() && clipboard_text(payload, size + 1).empty() &&
                      clipboard_text(payload.substr(1), size).empty(), "reject malformed clipboard blobs");
        } else {
            check(false, "pack clipboard");
        }
        check(clipboard_text("\xff").empty() && clipboard_text(std::string("a\0b", 3)).empty() &&
                  clipboard_packet(std::wstring(maxClipboardText + 1, L'x'), false).empty(),
              "reject invalid and oversized clipboard text");
    }
    {
        uint8_t cmds[16]{};
        cmds[3] = 0x08;
        check(!supports_dynamic_resolution(0x30, cmds), "dynamic resolution requires command 29");
        cmds[3] |= 0x04;
        check(!supports_dynamic_resolution(0x10, cmds) && supports_dynamic_resolution(0x30, cmds) &&
                  supports_dynamic_resolution(0, cmds),
              "honor the advertised virtual display limit");
        const SIZE minimum = display_pixels(640, 480);
        const SIZE odd = display_pixels(1919, 1079);
        const SIZE large = display_pixels(5120, 2880);
        check(!display_pixels(0, 600).cx && !display_pixels(800, 0).cx && minimum.cx == 800 && minimum.cy == 600 &&
                  odd.cx == 1918 && odd.cy == 1078 && large.cx == 3840 && large.cy == 2160,
              "dynamic resolution bounds and even pixel dimensions");
    }
    {
        uint16_t major, minor, port;
        check(parse_banner("RFB 003.889\n", major, minor) && major == 3 && minor == 889 &&
                  !parse_banner("RFB 003.88x\n", major, minor) && !parse_banner("RFB 003.889", major, minor),
              "RFB version parsing");
        check(parse_u16("65535", port) && port == 65535 && !parse_u16("65536", port) && !parse_u16("5900x", port) &&
                  !parse_u16("-1", port),
              "port parsing");
        std::array<uint8_t, 128> creds;
        check(pack_credentials(std::string(63, 'a'), "b", creds) && creds[62] == 'a' && creds[63] == 0 &&
                  creds[64] == 'b' && creds[65] == 0 && creds[127] == 0 &&
                  !pack_credentials(std::string(64, 'a'), "", creds) &&
                  !pack_credentials("", std::string(64, 'b'), creds),
              "credential field boundaries");
    }

    // 1. RFC 3711 Appendix B KDF test vector (AES-128 master key)
    {
        const uint8_t key[16] = {0xE1, 0xF9, 0x7A, 0x0D, 0x3E, 0x01, 0x8B, 0xE0,
                                 0xD6, 0x4F, 0xA3, 0x2C, 0x06, 0xDE, 0x41, 0x39};
        const uint8_t salt[14] = {0x0E, 0xC6, 0x75, 0xAD, 0x49, 0x8A, 0xFE, 0xEB, 0xB6, 0x96, 0x0B, 0x3A, 0xAB, 0xE6};
        std::vector<uint8_t> k = srtp_kdf(key, 16, salt, 0x00, 16);
        std::vector<uint8_t> s = srtp_kdf(key, 16, salt, 0x02, 14);
        check(hex_eq(k, "c61e7a93744f39ee10734afe3ff7a087"), "kdf RFC3711 key label 0x00");
        check(hex_eq(s, "30cbbc08863d8c85d49db34a9ae1"), "kdf RFC3711 salt label 0x02");
    }

    // 2. SRTP/SRTCP roundtrip (AES-256-CM suite 5) + ROC rollover
    {
        uint8_t txMaster[46], junk[46];
        SrtpConn sender, receiver;
        SrtpCrypto snd;
        if (!rand_bytes(txMaster, sizeof txMaster) || !rand_bytes(junk, sizeof junk) || !sender.init(junk, txMaster) ||
            !receiver.init(txMaster, junk) || !snd.init(txMaster, 0x00, 0x02))
        {
            check(false, "srtp init");
            return 1;
        }
        // SRTCP RR roundtrip
        std::vector<uint8_t> rr = {0x80, 0xC9, 0x00, 0x01, 0x11, 0x22, 0x33, 0x44};
        std::vector<uint8_t> prot = sender.protect_rtcp(rr, 0x11223344, 7);
        bool ok = prot.size() == 22 && rd_be16(&prot[2]) == 1 && rd_be32(&prot[8]) == 0x80000007;
        std::vector<uint8_t> unp = prot;
        if (!(receiver.unprotect_rtcp(unp) && unp == rr))
        {
            ok = false;
            printf("     stage: rr unprotect\n");
        }
        // SRTCP with payload (encrypted region)
        std::vector<uint8_t> sr = {0x80, 0xC8, 0x00, 0x08, 0xAA, 0xBB, 0xCC, 0xDD, 1,  2,  3,  4,
                                   5,    6,    7,    8,    9,    10,   11,   12,   13, 14, 15, 16,
                                   17,   18,   19,   20,   21,   22,   23,   24,   25, 26, 27, 28};
        std::vector<uint8_t> prot2 = sender.protect_rtcp(sr, 0xAABBCCDD, 8);
        std::vector<uint8_t> unp2 = prot2;
        ok = ok && prot2.size() == sr.size() + 14 && receiver.unprotect_rtcp(unp2) && unp2 == sr;
        // SRTP encrypt/decrypt: sender uses txMaster's SRTP labels
        SrtpConn uninitialized;
        check(uninitialized.protect_rtcp(sr, 0xAABBCCDD, 8).empty(), "reject packet without initialized cipher");
        auto make_pkt = [](uint16_t seq, uint32_t ts)
        {
            std::vector<uint8_t> p = {0x80,
                                      0x64,
                                      (uint8_t)(seq >> 8),
                                      (uint8_t)seq,
                                      (uint8_t)(ts >> 24),
                                      (uint8_t)(ts >> 16),
                                      (uint8_t)(ts >> 8),
                                      (uint8_t)ts,
                                      0xDE,
                                      0xAD,
                                      0xBE,
                                      0xEF};
            for (int i = 0; i < 37; ++i)
            {
                p.push_back((uint8_t)(i * 7 + 3));
            }
            return p;
        };
        std::vector<uint8_t> orig1 = make_pkt(65535, 1000), orig2 = make_pkt(0, 1000), orig3 = make_pkt(5, 2000);
        std::vector<uint8_t> e1 = orig1, e2 = orig2, e3 = orig3;
        ok = ok && snd.crypt(0xDEADBEEF, 65535, e1.data() + 12, e1.size() - 12) &&
             snd.crypt(0xDEADBEEF, 1ULL << 16, e2.data() + 12, e2.size() - 12) &&
             snd.crypt(0xDEADBEEF, (1ULL << 16) | 5, e3.data() + 12, e3.size() - 12);
        auto sign = [&](std::vector<uint8_t>& packet, uint32_t roc)
        {
            const size_t len = packet.size();
            packet.resize(len + 10);
            wr_be32(packet.data() + len, roc);
            return snd.tag(packet.data(), len + 4, packet.data() + len);
        };
        ok = ok && e1 != orig1 && sign(e1, 0) && sign(e2, 1) && sign(e3, 1);
        auto tampered = e1;
        tampered[12] ^= 1;
        ok = ok && !receiver.unprotect_rtp(tampered) && !receiver.haveSeq;
        std::vector<uint8_t> d1 = e1, d2 = e2, d3 = e3;
        ok = ok && receiver.unprotect_rtp(d1) && d1 == orig1;
        ok = ok && receiver.unprotect_rtp(d2) && d2 == orig2; // seq wrap -> ROC 1
        ok = ok && receiver.unprotect_rtp(d3) && d3 == orig3;
        check(ok, "srtp/srtcp roundtrip + seq rollover");
    }

    // 3. MD5 + DH modpow vectors (1025-byte modulus and RFC 3526 group 14)
    {
        uint8_t dig[16];
        check(md5((const uint8_t*)"abc", 3, dig) &&
                  hex_eq(std::vector<uint8_t>(dig, dig + 16), "900150983cd24fb0d6963f7d28e17f72"),
              "md5 vector (\"abc\")");
        auto run_vec = [&](const uint8_t* p, int klen, int gen, const uint8_t* serverPub, const uint8_t* priv,
                           const uint8_t* expPub, const uint8_t* expShared16, const char* name)
        {
            std::vector<uint8_t> P(p, p + klen), SP(serverPub, serverPub + klen), X(priv, priv + klen);
            std::vector<uint8_t> pub, sh;
            bool ok = dh_client(P, (uint16_t)gen, SP, X, pub, sh);
            ok = ok && pub.size() == (size_t)klen && memcmp(pub.data(), expPub, klen) == 0 &&
                 sh.size() == (size_t)klen && memcmp(sh.data(), expShared16, 16) == 0;
            check(ok, name);
        };
        DWORD t0 = GetTickCount();
        run_vec(kVec1P, kVec1KeyLen, kVec1Gen, kVec1ServerPub, kVec1ClientPriv, kVec1ClientPub, kVec1Shared16,
                "dh modpow 1025-byte modulus");
        printf("     (%lu ms)\n", (unsigned long)(GetTickCount() - t0));
        run_vec(kVec2P, kVec2KeyLen, kVec2Gen, kVec2ServerPub, kVec2ClientPriv, kVec2ClientPub, kVec2Shared16,
                "dh modpow 2048-bit group14");
    }

    // 4. Offer blob builder: bplist -> zlib -> patched protobuf
    {
        check(build_offer_blob(7, false, 0x80000000u, "", 0).empty() &&
                  build_offer_blob(9, false, 0x80000000u, "test", 0).empty(),
              "reject missing call ID or invalid offer mode");
        bool ok = true;
        for (int mode : {7, 8})
        {
            for (int variant = 0; variant < (mode == 7 ? 4 : 1); ++variant)
            {
                bool hdr = (variant & 1) != 0;
                bool request420 = variant >= 2;
                uint32_t ssrc = 0x9ABCDEF0u ^ (uint32_t)variant;
                std::string callId = "12345678-1234-4234-8234-123456789ABC";
                uint64_t ntp = 0xEED38F41FB163800ULL;
                std::vector<uint8_t> blob = build_offer_blob(mode, hdr, ssrc, callId, ntp, request420);
                if (blob.size() < 60)
                {
                    ok = false;
                    printf("     offer stage: build mode=%d hdr=%d size=%zu\n", mode, (int)hdr, blob.size());
                    continue;
                }
                // parse bplist trailer: [6 zero][offsetIntSize][objectRefSize][numObjects 8B][top 8B][tableOff 8B]
                size_t n = blob.size();
                if (blob[n - 26] != 2 || blob[n - 25] != 1 || blob[n - 17] != 9)
                {
                    ok = false;
                    printf("     offer stage: trailer\n");
                    continue;
                }
                uint64_t tableOff = 0;
                for (int i = 24; i < 32; ++i)
                {
                    tableOff = (tableOff << 8) | blob[n - 32 + i];
                }
                if (tableOff != n - 32 - 18)
                {
                    ok = false;
                    printf("     offer stage: tableOff=%llu\n", (unsigned long long)tableOff);
                    continue;
                }
                size_t off7 = ((size_t)blob[tableOff + 14] << 8) | blob[tableOff + 15];
                if (off7 + 4 > tableOff)
                {
                    ok = false;
                    printf("     offer stage: invalid object offset %zu\n", off7);
                    continue;
                }
                size_t zlen = 0, zoff = 0;
                if (blob[off7] == 0x4F && blob[off7 + 1] == 0x10)
                {
                    zlen = blob[off7 + 2];
                    zoff = off7 + 3;
                }
                else if (blob[off7] == 0x4F && blob[off7 + 1] == 0x11)
                {
                    zlen = ((size_t)blob[off7 + 2] << 8) | blob[off7 + 3];
                    zoff = off7 + 4;
                }
                if (zoff == 0 || zoff + zlen > tableOff)
                {
                    ok = false;
                    printf("     offer stage: obj7 %02x %02x off=%zu\n", blob[off7], blob[off7 + 1], off7);
                    continue;
                }
                std::vector<uint8_t> z(blob.begin() + zoff, blob.begin() + zoff + zlen);
                bool inflOk = false;
                std::vector<uint8_t> raw = inflate_stored(z, &inflOk);
                std::vector<uint8_t> exp = template_raw(mode, hdr);
                if (!inflOk || raw.size() != exp.size())
                {
                    ok = false;
                    printf("     offer stage: inflate ok=%d size=%zu exp=%zu\n", (int)inflOk, raw.size(), exp.size());
                    continue;
                }
                if (mode == 7)
                {
                    exp[252] = 1;
                    if (request420 && !hdr)
                        exp[256] = 0xF7;
                }
                size_t ssrcOff = (mode == 8) ? 7 : 8;
                uint64_t v = 0;
                for (int i = 4; i >= 0; --i)
                {
                    v = (v << 7) | (raw[ssrcOff + i] & 0x7F);
                }
                if ((raw[ssrcOff + 4] & 0x7F) != (ssrc >> 28) || v != ssrc)
                {
                    ok = false;
                    printf("     offer stage: ssrc v=%llx\n", (unsigned long long)v);
                    continue;
                }
                if (raw[raw.size() - 19] != 0x68)
                {
                    ok = false;
                    printf("     offer stage: f13 tag %02x\n", raw[raw.size() - 19]);
                    continue;
                }
                uint64_t tv = 0;
                for (int i = 9; i >= 0; --i)
                {
                    tv = (tv << 7) | (raw[raw.size() - 18 + i] & 0x7F);
                }
                if (tv != ntp)
                {
                    ok = false;
                    printf("     offer stage: ntp %llx\n", (unsigned long long)tv);
                    continue;
                }
                // everything else must equal the template
                int diffAt = -1;
                for (size_t i = 0; i < exp.size(); ++i)
                {
                    if (i >= ssrcOff && i < ssrcOff + 5)
                    {
                        continue;
                    }
                    if (i >= exp.size() - 18 && i < exp.size() - 8)
                    {
                        continue;
                    }
                    if (raw[i] != exp[i])
                    {
                        diffAt = (int)i;
                        ok = false;
                        break;
                    }
                }
                if (diffAt >= 0)
                {
                    printf("     offer stage: raw diff at %d mode=%d\n", diffAt, mode);
                    continue;
                }
                // callId present in outer plist
                if (std::search(blob.begin(), blob.end(), callId.begin(), callId.end()) == blob.end())
                {
                    ok = false;
                    printf("     offer stage: callId\n");
                }
            }
        }
        check(ok, "offer blob build (video std/hdr, audio): bplist/zlib/protobuf roundtrip");
    }

    // 5. HEVC RTP depacketizer (RFC 7798): single, AP and FU
    {
        HevcDepacketizer d;
        std::vector<uint8_t> au;
        // single NAL (type 19 IDR_W_RADL: header byte0 = 19<<1 = 0x26), ts 100
        uint8_t single[] = {0x26, 0x01, 0xAA, 0xBB, 0xCC};
        bool r = !d.feed(65534, 100, false, single, sizeof single, au);
        // FU start of NAL type 19: payload hdr byte0 = 49<<1 = 0x62, byte1 = 0x01, fu hdr = 0x80|19
        uint8_t fu1[] = {0x62, 0x01, 0x80 | 19, 0x11, 0x22};
        uint8_t fu2[] = {0x62, 0x01, 19, 0x33, 0x44};
        uint8_t fu3[] = {0x62, 0x01, 0x40 | 19, 0x55};
        r = r && !d.feed(65535, 100, false, fu1, sizeof fu1, au);
        r = r && !d.feed(0, 100, false, fu2, sizeof fu2, au);
        r = r && !d.feed(1, 100, false, fu3, sizeof fu3, au);
        // AP with two NALs: type 48 payload hdr = 0x60, then [len][nal] [len][nal]
        uint8_t ap[] = {0x60, 0x01, 0x00, 0x03, 0x4E, 0x01, 0x99, 0x00, 0x03, 0x40, 0x01, 0x77};
        r = r && d.feed(2, 100, true, ap, sizeof ap, au);
        std::vector<uint8_t> exp = {0,    0,    0,    1,    0x26, 0x01, 0xAA,
                                    0xBB, 0xCC, 0,    0,    0,    1,    (uint8_t)((0x62 & 0x81) | (19 << 1)),
                                    0x01, 0x11, 0x22, 0x33, 0x44, 0x55, 0,
                                    0,    0,    1,    0x4E, 0x01, 0x99, 0,
                                    0,    0,    1,    0x40, 0x01, 0x77};
        check(r && au == exp && d.lastNalCount() == 4, "hevc rtp depacketizer single/FU/AP");
        check(!d.feed(3, 101, false, single, sizeof single, au) && !d.feed(4, 101, true, fu3, sizeof fu3, au) &&
                  !d.feed(5, 102, false, fu1, sizeof fu1, au) && !d.feed(7, 102, true, fu3, sizeof fu3, au) &&
                  !d.feed(8, 103, true, ap, sizeof ap - 1, au),
              "reject orphan, missing fragment and truncated AP");
        check(!d.feed(9, 104, false, fu1, sizeof fu1, au) && d.feed(10, 105, true, single, sizeof single, au) &&
                  d.lastNalCount() == 1 && au == std::vector<uint8_t>({0, 0, 0, 1, 0x26, 1, 0xAA, 0xBB, 0xCC}),
              "recover on first marked frame after incomplete FU");
    }

    printf(fails ? "SELFCHECK FAILED (%d)\n" : "SELFCHECK OK\n", fails);
    return fails ? 1 : 0;
}

// ------------------------------------------------------------------ RFB control channel

struct Conn
{
    SOCKET s = INVALID_SOCKET;
    std::mutex sendMutex;
    ~Conn()
    {
        if (s != INVALID_SOCKET)
        {
            closesocket(s);
        }
    }
    bool send_all(const void* d, size_t n)
    {
        std::lock_guard<std::mutex> lock(sendMutex);
        const uint8_t* p = (const uint8_t*)d;
        while (n > 0)
        {
            int r = send(s, (const char*)p, (int)std::min<size_t>(n, INT_MAX), 0);
            if (r <= 0)
            {
                return false;
            }
            p += r;
            n -= (size_t)r;
        }
        return true;
    }
    bool recv_all(void* d, size_t n)
    {
        uint8_t* p = (uint8_t*)d;
        while (n > 0)
        {
            if (g_stop)
            {
                return false;
            }
            int r = recv(s, (char*)p, (int)std::min<size_t>(n, INT_MAX), 0);
            if (r > 0)
            {
                p += r;
                n -= (size_t)r;
                continue;
            }
            if (r == 0)
            {
                return false;
            }
            int e = WSAGetLastError();
            if (e == WSAETIMEDOUT || e == WSAEWOULDBLOCK || e == WSAEINTR)
            {
                continue;
            }
            return false;
        }
        return true;
    }
    bool discard(size_t n)
    {
        uint8_t buffer[16384];
        while (n)
        {
            const size_t chunk = std::min(n, sizeof buffer);
            if (!recv_all(buffer, chunk))
            {
                return false;
            }
            n -= chunk;
        }
        return true;
    }
};

static bool connect_tcp(Conn& c, const std::string& host, int port)
{
    addrinfo hints = {};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    addrinfo* res = nullptr;
    char portStr[16];
    snprintf(portStr, sizeof portStr, "%d", port);
    if (getaddrinfo(host.c_str(), portStr, &hints, &res) != 0 || !res)
    {
        LOG("[rfb] cannot resolve %s\n", host.c_str());
        return false;
    }
    bool ok = false;
    for (addrinfo* ai = res; ai && !ok && !g_stop; ai = ai->ai_next)
    {
        SOCKET s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == INVALID_SOCKET)
        {
            continue;
        }
        if (connect(s, ai->ai_addr, (int)ai->ai_addrlen) == 0)
        {
            DWORD to = 500;
            if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&to, sizeof to) ||
                setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, (const char*)&to, sizeof to))
            {
                LOG("[rfb] cannot set TCP timeouts err=%d\n", WSAGetLastError());
                closesocket(s);
                continue;
            }
            int one = 1;
            setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one);
            c.s = s;
            ok = true;
        }
        else
        {
            closesocket(s);
        }
    }
    freeaddrinfo(res);
    return ok;
}

static uint64_t ntp_now()
{
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime; // 100ns since 1601
    uint64_t unixSec = t / 10000000ULL - 11644473600ULL;
    uint64_t frac = ((t % 10000000ULL) << 32) / 10000000ULL;
    return ((unixSec + 2208988800ULL) << 32) | frac;
}

static bool dh_auth(Conn& c, const std::string& user, const std::string& pass)
{
    uint8_t hdr[4];
    if (!c.recv_all(hdr, 4))
    {
        LOG("[auth] DH: failed to read header\n");
        return false;
    }
    uint16_t gen = rd_be16(hdr), keyLen = rd_be16(hdr + 2);
    LOG("[auth] DH: generator=%u keyLen=%u\n", gen, keyLen);
    // client accepts keyLen in [0x40, 0x400] bytes (disasm: valid iff (keyLen-0x401)&0xFFFF >= 0xFC3F)
    if (keyLen < 64 || keyLen > 1024)
    {
        LOG("[auth] DH: invalid keyLen\n");
        return false;
    }
    std::vector<uint8_t> prime(keyLen), serverPub(keyLen), priv(2 * size_t(keyLen));
    if (!c.recv_all(prime.data(), keyLen) || !c.recv_all(serverPub.data(), keyLen))
    {
        LOG("[auth] DH: failed to read prime/server key\n");
        return false;
    }
    if (!rand_bytes(priv.data(), priv.size()))
    {
        return false;
    }
    std::vector<uint8_t> clientPub, shared;
    if (!dh_client(prime, gen, serverPub, priv, clientPub, shared))
    {
        LOG("[auth] DH: modexp failed\n");
        return false;
    }
    // AES-128-ECB key = MD5(keyLen-byte BE shared secret); server-side decryption confirmed on macOS 26.
    uint8_t aesKey[16];
    if (!md5(shared.data(), shared.size(), aesKey))
    {
        LOG("[auth] DH: md5 failed\n");
        return false;
    }
    std::array<uint8_t, 128> creds;
    if (!pack_credentials(user, pass, creds))
    {
        LOG("[auth] username and password must each fit in 63 bytes\n");
        return false;
    }
    AesEcb aes;
    if (!aes.init(aesKey, 16))
    {
        return false;
    }
    uint8_t ct[128];
    if (!aes.encrypt(creds.data(), ct, creds.size()))
    {
        return false;
    }
    std::vector<uint8_t> out;
    out.insert(out.end(), ct, ct + 128);
    out.insert(out.end(), clientPub.begin(), clientPub.end());
    if (!c.send_all(out.data(), out.size()))
    {
        return false;
    }
    LOG("[auth] DH: credentials sent (%zu bytes)\n", out.size());
    return true;
}

struct MediaParams
{
    uint16_t videoPort = 0;
    uint8_t v2s[46], s2v[46];
    uint32_t localSsrc = 0;
};

struct SharedState
{
    HwDec hwdec = HwDec::Auto;
    std::mutex frameMutex;
    std::shared_ptr<AVFrame> frame;
    std::atomic<bool> framePending{false};
    std::atomic<bool> hwDrawFailed{false};
    std::atomic<bool> sessionBusy{false};
    std::atomic<uint64_t> presented{0};
    std::atomic<uint64_t> framesDecoded{0};
    std::atomic<uint64_t> rtpPackets{0};
    std::atomic<uint64_t> ausPushed{0};
    std::mutex qMutex;
    std::condition_variable qCv;
    std::deque<std::vector<uint8_t>> queue;
    HWND hwnd = nullptr;
    std::thread mediaThread;
    std::thread decodeThread;
};
static SharedState g_sh;
static Renderer g_renderer;

static void update_window_title(const char* status)
{
    if (!g_sh.hwnd)
    {
        return;
    }
    char buf[256];
    snprintf(buf, sizeof buf, "HP Screen Sharing - %s", status);
    SetWindowTextA(g_sh.hwnd, buf);
}

static std::thread start_media(SOCKET control, const MediaParams& mp)
{
    // Apple uses the negotiated video port at both ends, on the RFB address pair.
    SOCKADDR_INET local{}, peer{};
    int localLen = sizeof local, peerLen = sizeof peer;
    if (getsockname(control, (sockaddr*)&local, &localLen) || getpeername(control, (sockaddr*)&peer, &peerLen))
    {
        LOG("[media] cannot get RFB addresses err=%d\n", WSAGetLastError());
        return {};
    }
    if (local.si_family == AF_INET6)
    {
        local.Ipv6.sin6_port = peer.Ipv6.sin6_port = htons(mp.videoPort);
    }
    else
    {
        local.Ipv4.sin_port = peer.Ipv4.sin_port = htons(mp.videoPort);
    }
    char src[NI_MAXHOST] = {}, dst[NI_MAXHOST] = {};
    getnameinfo((sockaddr*)&local, localLen, src, sizeof src, nullptr, 0, NI_NUMERICHOST);
    getnameinfo((sockaddr*)&peer, peerLen, dst, sizeof dst, nullptr, 0, NI_NUMERICHOST);
    SOCKET s = socket(local.si_family, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET)
    {
        LOG("[media] socket failed err=%d\n", WSAGetLastError());
        return {};
    }
    if (bind(s, (sockaddr*)&local, localLen))
    {
        LOG("[media] UDP bind %s:%u failed err=%d\n", src, mp.videoPort, WSAGetLastError());
        closesocket(s);
        return {};
    }
    DWORD to = 100;
    int receiveBuffer = 4 * 1024 * 1024;
    if (setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char*)&receiveBuffer, sizeof receiveBuffer))
    {
        VLOG("[media] SO_RCVBUF failed err=%d\n", WSAGetLastError());
    }
    if (connect(s, (sockaddr*)&peer, peerLen) || setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char*)&to, sizeof to))
    {
        LOG("[media] UDP setup for %s:%u failed err=%d\n", dst, mp.videoPort, WSAGetLastError());
        closesocket(s);
        return {};
    }
    LOG("[media] UDP %s:%u -> %s:%u, local SSRC %08x\n", src, mp.videoPort, dst, mp.videoPort, mp.localSsrc);
    return std::thread(
        [mp, s]()
        {
            SrtpConn srtp;
            if (!srtp.init(mp.s2v, mp.v2s))
            {
                LOG("[media] SRTP key init failed\n");
                g_stop = true;
                closesocket(s);
                return;
            }
            HevcDepacketizer depack;
            uint32_t videoSsrc = 0;
            bool haveVideo = false, extraSource = false;
            std::array<uint8_t, 65536> rtpBuf;
            std::vector<uint8_t> pkt;
            DWORD lastRr = 0, lastStats = GetTickCount();
            uint64_t bytes = 0, lastPkts = 0;
            while (!g_stop)
            {
                DWORD now = GetTickCount();
                if (now - lastStats >= 2000)
                {
                    uint64_t packets = g_sh.rtpPackets.load();
                    LOG("[media] pkts=%llu (+%llu) bytes=%llu aus=%llu decoded=%llu presented=%llu\n",
                        (unsigned long long)packets, (unsigned long long)(packets - lastPkts),
                        (unsigned long long)bytes, (unsigned long long)g_sh.ausPushed.load(),
                        (unsigned long long)g_sh.framesDecoded.load(), (unsigned long long)g_sh.presented.load());
                    lastPkts = packets;
                    lastStats = now;
                }
                if (now - lastRr >= 200)
                {
                    lastRr = now;
                    std::vector<uint8_t> rr = {0x80, 0xC9, 0x00, 0x01, 0, 0, 0, 0};
                    wr_be32(&rr[4], mp.localSsrc);
                    std::vector<uint8_t> prot = srtp.protect_rtcp(rr, mp.localSsrc, srtp.txIndex++);
                    if (prot.empty())
                    {
                        LOG("[media] SRTCP generation failed\n");
                        g_stop = true;
                        break;
                    }
                    if (send(s, (const char*)prot.data(), (int)prot.size(), 0) == SOCKET_ERROR)
                    {
                        VLOG("[media] UDP send failed err=%d\n", WSAGetLastError());
                    }
                }
                int n = recv(s, (char*)rtpBuf.data(), (int)rtpBuf.size(), 0);
                if (n == SOCKET_ERROR)
                {
                    int err = WSAGetLastError();
                    if (err != WSAETIMEDOUT && err != WSAEWOULDBLOCK)
                    {
                        VLOG("[media] UDP recv failed err=%d\n", err);
                    }
                    continue;
                }
                if (!n)
                {
                    continue;
                }
                bytes += (uint64_t)n;
                uint8_t b1 = n >= 2 ? rtpBuf[1] : 0;
                if (b1 >= 200 && b1 <= 206)
                { // RTCP (SR/SDES/...)
                    pkt.assign(rtpBuf.begin(), rtpBuf.begin() + n);
                    if (!srtp.unprotect_rtcp(pkt))
                    {
                        VLOG("[media] rejected SRTCP report\n");
                        continue;
                    }
                    uint8_t pt = b1;
                    uint32_t ssrc = n >= 8 ? rd_be32(&rtpBuf[4]) : 0;
                    if (pt == 200 && n >= 20)
                    {
                        VLOG("[media] RTCP SR len=%d ssrc=%08x\n", n, ssrc);
                    }
                    continue;
                }
                if (n < 12 || (rtpBuf[0] >> 6) != 2 || (b1 & 0x7F) != 100)
                {
                    continue;
                }
                uint32_t pktSsrc = rd_be32(&rtpBuf[8]);
                if (haveVideo && pktSsrc != videoSsrc)
                {
                    if (!extraSource)
                    {
                        LOG("[media] additional video SSRC %08x, using %08x only\n", pktSsrc, videoSsrc);
                    }
                    extraSource = true;
                    continue;
                }
                pkt.assign(rtpBuf.begin(), rtpBuf.begin() + n);
                if (!srtp.unprotect_rtp(pkt))
                {
                    continue;
                }
                if (!haveVideo)
                {
                    videoSsrc = pktSsrc;
                    haveVideo = true;
                    LOG("[media] first RTP: ssrc=%08x pt=%u\n", pktSsrc, b1 & 0x7F);
                }
                g_sh.rtpPackets++;
                bool marker = (pkt[1] & 0x80) != 0;
                uint32_t ts = rd_be32(&pkt[4]);
                size_t hdr = 12 + 4 * (size_t)(pkt[0] & 0x0F);
                if (pkt[0] & 0x10)
                {
                    if (hdr + 4 > pkt.size())
                    {
                        continue;
                    }
                    hdr += 4 + 4 * (((size_t)pkt[hdr + 2] << 8) | pkt[hdr + 3]);
                }
                if (hdr > pkt.size())
                {
                    continue;
                }
                size_t end = pkt.size();
                if (pkt[0] & 0x20)
                {
                    uint8_t pad = end > hdr ? pkt[end - 1] : 0;
                    if (!pad || pad > end - hdr)
                    {
                        continue;
                    }
                    end -= pad;
                }
                if (end < hdr + 2)
                {
                    continue;
                }
                if (g_sh.rtpPackets.load() <= 12)
                {
                    VLOG("[rtp] seq=%u ts=%u marker=%d hdr=%zu len=%zu nal=%u header=%02x%02x\n", rd_be16(&pkt[2]), ts,
                         (int)marker, hdr, end - hdr, (pkt[hdr] >> 1) & 63, pkt[hdr], pkt[hdr + 1]);
                }
                std::vector<uint8_t> au;
                if (depack.feed(rd_be16(&pkt[2]), ts, marker, pkt.data() + hdr, end - hdr, au))
                {
                    g_sh.ausPushed++;
                    std::lock_guard<std::mutex> lk(g_sh.qMutex);
                    if (g_sh.queue.size() >= 60)
                    {
                        g_sh.queue.pop_front();
                    }
                    g_sh.queue.push_back(std::move(au));
                    g_sh.qCv.notify_one();
                }
            }
            closesocket(s);
        });
}

static void publish_frame(std::shared_ptr<AVFrame> latest, const char* decoder)
{
    if (!latest)
    {
        return;
    }
    if (++g_sh.framesDecoded == 1)
    {
        const bool cuda = latest->format == AV_PIX_FMT_CUDA && latest->hw_frames_ctx;
        const bool qsv = latest->format == AV_PIX_FMT_D3D11;
        AVPixelFormat layout = cuda ? reinterpret_cast<AVHWFramesContext*>(latest->hw_frames_ctx->data)->sw_format
                                    : (AVPixelFormat)latest->format;
        LOG("[dec] first frame %dx%d %s (%s)\n", latest->width, latest->height,
            qsv ? "ayuv" : av_get_pix_fmt_name(layout), decoder);
    }
    {
        std::lock_guard<std::mutex> lock(g_sh.frameMutex);
        g_sh.frame.swap(latest);
    }
    if (!g_sh.framePending.exchange(true) && !PostMessageA(g_sh.hwnd, WM_APP + 1, 0, 0))
    {
        g_sh.framePending = false;
    }
}

static AVCodecContext* open_hevc_decoder(AVBufferRef* cuda, HwDec mode, const AVPacket& first)
{
    const char* backend = ffmpeg_backend(mode);
    const AVCodec* codec = mode == HwDec::Amf ? avcodec_find_decoder_by_name("hevc_amf")
                                             : avcodec_find_decoder(AV_CODEC_ID_HEVC);
    if (!codec && mode == HwDec::Amf)
        LOG("[dec] FFmpeg does not include hevc_amf\n");
    AVCodecContext* dec = codec ? avcodec_alloc_context3(codec) : nullptr;
    if (!dec)
    {
        return nullptr;
    }
    dec->max_pixels = 8192LL * 8192;
    if (mode == HwDec::Amf)
    {
        // AMF allocates its surface pool at open, before the decoder sees the in-band SPS.
        AVCodecParserContext* parser = av_parser_init(AV_CODEC_ID_HEVC);
        if (!parser)
        {
            avcodec_free_context(&dec);
            return nullptr;
        }
        parser->flags |= PARSER_FLAG_COMPLETE_FRAMES;
        uint8_t* data = nullptr;
        int size = 0;
        int parsed = av_parser_parse2(parser, dec, &data, &size, first.data, first.size, AV_NOPTS_VALUE,
                                      AV_NOPTS_VALUE, -1);
        dec->width = parser->width;
        dec->height = parser->height;
        dec->coded_width = parser->coded_width;
        dec->coded_height = parser->coded_height;
        av_parser_close(parser);
        if (parsed < 0 || dec->width <= 0 || dec->height <= 0)
        {
            avcodec_free_context(&dec);
            return nullptr;
        }
        VLOG("[dec] AMF input %dx%d\n", dec->width, dec->height);
    }
    if (cuda)
    {
        dec->hw_device_ctx = av_buffer_ref(cuda);
    }
    else if (backend)
    {
        AVHWDeviceType type = av_hwdevice_find_type_by_name(backend);
        if (type == AV_HWDEVICE_TYPE_NONE ||
            av_hwdevice_ctx_create(&dec->hw_device_ctx, type, nullptr, nullptr, 0) < 0)
        {
            avcodec_free_context(&dec);
            return nullptr;
        }
    }
    dec->thread_count = cuda || backend ? 1 : 3;
    if ((cuda && !dec->hw_device_ctx) || avcodec_open2(dec, codec, nullptr) < 0)
    {
        avcodec_free_context(&dec);
    }
    return dec;
}

static int decode_ffmpeg(AVCodecContext* dec, AVPacket* packet, AVFrame* frame)
{
    int result = avcodec_send_packet(dec, packet);
    if (result < 0)
    {
        LOG("[dec] HEVC input error %d\n", result);
        return result;
    }
    while ((result = avcodec_receive_frame(dec, frame)) >= 0)
    {
        const bool download = frame->hw_frames_ctx && frame->format != AV_PIX_FMT_CUDA;
        std::shared_ptr<AVFrame> latest(download ? av_frame_alloc() : av_frame_clone(frame),
                                        [](AVFrame* f)
                                        {
                                            av_frame_free(&f);
                                        });
        const char* decoder = frame->format == AV_PIX_FMT_CUDA ? "NVDEC" : "software";
        if (download)
        {
            auto* frames = reinterpret_cast<AVHWFramesContext*>(frame->hw_frames_ctx->data);
            decoder = av_hwdevice_get_type_name(frames->device_ctx->type);
            if (!latest || frame->width > frames->width || frame->height > frames->height ||
                av_hwframe_transfer_data(latest.get(), frame, 0) < 0 ||
                av_frame_copy_props(latest.get(), frame) < 0)
            {
                av_frame_unref(frame);
                return AVERROR_EXTERNAL;
            }
        }
        av_frame_unref(frame);
        publish_frame(std::move(latest), decoder);
    }
    if (result != AVERROR(EAGAIN))
    {
        LOG("[dec] HEVC output error %d\n", result);
        return result;
    }
    return 0;
}

static void decode_thread_fn()
{
    auto* intel = g_renderer.qsvDevice();
    auto* cuda = g_renderer.cudaDevice();
    HwDec mode = g_sh.hwdec;
    const char* backend = cuda ? "NVDEC" : ffmpeg_backend(mode);
    std::shared_ptr<QsvDecoder> qsv;
    AVCodecContext* dec = nullptr;
    AVFrame* frame = av_frame_alloc();
    AVPacket* packet = av_packet_alloc();
    if (!frame || !packet)
    {
        LOG("[dec] FFmpeg HEVC initialization failed\n");
        g_stop = true;
    }
    while (!g_stop)
    {
        std::vector<uint8_t> au;
        {
            std::unique_lock<std::mutex> lk(g_sh.qMutex);
            g_sh.qCv.wait_for(lk, std::chrono::milliseconds(200),
                              []
                              {
                                  return !g_sh.queue.empty() || g_stop;
                              });
            if (g_stop)
            {
                break;
            }
            if (g_sh.queue.empty())
            {
                continue;
            }
            au = std::move(g_sh.queue.front());
            g_sh.queue.pop_front();
        }
        if (au.size() > INT_MAX - AV_INPUT_BUFFER_PADDING_SIZE)
        {
            continue;
        }
        if (intel)
        {
            std::shared_ptr<AVFrame> output;
            if (!g_sh.hwDrawFailed && decode_qsv(qsv, intel, au.data(), uint32_t(au.size()), output))
            {
                publish_frame(std::move(output), "QSV");
                continue;
            }
            LOG("[dec] QSV failed, falling back to software\n");
            intel = nullptr;
            qsv.reset();
        }
        packet->size = (int)au.size();
        au.resize(au.size() + AV_INPUT_BUFFER_PADDING_SIZE, 0);
        packet->data = au.data();
        if (!dec)
        {
            dec = open_hevc_decoder(cuda, mode, *packet);
        }
        if (backend)
        {
            int result = dec && !g_sh.hwDrawFailed ? decode_ffmpeg(dec, packet, frame) : AVERROR_EXTERNAL;
            if (result < 0 && result != AVERROR_INVALIDDATA)
            {
                LOG("[dec] %s failed, falling back to software\n", backend);
                backend = nullptr;
                cuda = nullptr;
                mode = HwDec::Software;
                avcodec_free_context(&dec);
                dec = open_hevc_decoder(nullptr, mode, *packet);
            }
        }
        if (!dec)
        {
            LOG("[dec] FFmpeg HEVC initialization failed\n");
            g_stop = true;
            break;
        }
        if (!backend)
        {
            decode_ffmpeg(dec, packet, frame);
        }
        av_packet_unref(packet);
    }
    av_packet_free(&packet);
    av_frame_free(&frame);
    avcodec_free_context(&dec);
}

// Handles an encoding-1010 AVCMediaEncoding payload (see HP_PROTOCOL.md section 2).
static bool handle_avc_msg(Conn& c, const std::vector<uint8_t>& payload, MediaParams& mp, bool& mediaStarted)
{
    if (payload.size() < 8)
    {
        LOG("[avc] short payload\n");
        return false;
    }
    uint16_t type = rd_be16(&payload[2]);
    uint16_t ver = rd_be16(&payload[4]);
    VLOG("[avc] msg size=%zu type=%u version=%u\n", payload.size() - 2, type, ver);
    if (type == 1)
    {
        if (payload.size() < 0x26)
        {
            LOG("[avc] type1 short\n");
            return false;
        }
        uint16_t audioPort = rd_be16(&payload[0xA]);
        uint32_t audioFlags = rd_be32(&payload[0xC]);
        uint16_t v1Port = rd_be16(&payload[0x10]);
        uint32_t v1Flags = rd_be32(&payload[0x12]);
        uint16_t v2Port = rd_be16(&payload[0x16]);
        uint32_t v2Flags = rd_be32(&payload[0x18]);
        LOG("[avc] type1: audio port=%u flags=%x | video1 port=%u flags=%x | video2 port=%u flags=%x\n", audioPort,
            audioFlags, v1Port, v1Flags, v2Port, v2Flags);
        if (!(audioFlags & 1) || !(v1Flags & 1))
        {
            LOG("[avc] stream flags missing bit0\n");
            return false;
        }
        bool hdr = (v1Flags & 2) != 0;
        uint8_t uuid[16];
        uint32_t aSsrc, vSsrc;
        uint8_t aV2S[46], aS2V[46], vV2S[46], vS2V[46];
        if (!rand_bytes(uuid, sizeof uuid) || !rand_bytes(&aSsrc, sizeof aSsrc) || !rand_bytes(&vSsrc, sizeof vSsrc) ||
            !rand_bytes(aV2S, sizeof aV2S) || !rand_bytes(aS2V, sizeof aS2V) || !rand_bytes(vV2S, sizeof vV2S) ||
            !rand_bytes(vS2V, sizeof vS2V))
        {
            LOG("[avc] random generation failed\n");
            return false;
        }
        uuid[6] = (uint8_t)((uuid[6] & 0x0F) | 0x40);
        uuid[8] = (uint8_t)((uuid[8] & 0x3F) | 0x80);
        // random SSRCs with bit 31 set so varint stays 5 bytes
        aSsrc |= 0x80000000u;
        vSsrc |= 0x80000000u;
        uint64_t ntpA = ntp_now(), ntpV = ntp_now();
        std::vector<uint8_t> audioOffer = build_offer_blob(8, false, aSsrc, uuid_upper(), ntpA);
        const bool request420 = ffmpeg_backend(g_sh.hwdec) && !hdr;
        std::vector<uint8_t> videoOffer = build_offer_blob(7, hdr, vSsrc, uuid_upper(), ntpV, request420);
        if (request420)
            LOG("[avc] requesting HEVC 4:2:0 (SDR)\n");
        if (audioOffer.empty() || videoOffer.empty())
        {
            LOG("[avc] offer build failed\n");
            return false;
        }
        uint32_t flags = 0;
        flags |= 1u; // video1 60fps
        // bit2: suppress cursor (keep 0), bit3: AppleRemoteDesktop viewer (keep 0)
        size_t audioLen = audioOffer.size(), videoLen = videoOffer.size();
        size_t totalLen = 0xDC + audioLen + videoLen;
        std::vector<uint8_t> m(totalLen, 0);
        m[0] = 0x1C;
        wr_be16(&m[2], (uint16_t)(totalLen - 4));
        wr_be16(&m[4], 3);
        wr_be32(&m[6], flags);
        wr_be16(&m[0xA], (uint16_t)audioLen);
        wr_be16(&m[0xC], (uint16_t)videoLen);
        wr_be16(&m[0xE], 0);
        memcpy(&m[0x14], uuid, 16);
        memcpy(&m[0x24], aV2S, 46);
        memcpy(&m[0x52], aS2V, 46);
        size_t off = 0x52 + sizeof aS2V;
        memcpy(&m[off], audioOffer.data(), audioLen);
        off += audioLen;
        memcpy(&m[off], vV2S, 46);
        off += 46;
        memcpy(&m[off], vS2V, 46);
        off += 46;
        memcpy(&m[off], videoOffer.data(), videoLen);
        if (!c.send_all(m.data(), m.size()))
        {
            LOG("[avc] failed to send msg 0x1C\n");
            return false;
        }
        LOG("[avc] sent msg 0x1C: len=%zu audioOffer=%zu videoOffer=%zu hdr=%d vSsrc=%08x\n", totalLen, audioLen,
            videoLen, (int)hdr, vSsrc);
        mp.videoPort = v1Port;
        memcpy(mp.v2s, vV2S, 46);
        memcpy(mp.s2v, vS2V, 46);
        mp.localSsrc = vSsrc;
    }
    else if (type == 2)
    {
        if (payload.size() < 0x14)
        {
            LOG("[avc] type2 short\n");
            return false;
        }
        uint32_t flags = rd_be32(&payload[6]);
        uint16_t aLen = rd_be16(&payload[0xA]);
        uint16_t v1Len = rd_be16(&payload[0xC]);
        uint16_t v2Len = rd_be16(&payload[0xE]);
        if (0x14u + aLen + v1Len + v2Len > payload.size())
        {
            LOG("[avc] truncated answers\n");
            return false;
        }
        LOG("[avc] type2: flags=%x audioAnswer=%u video1Answer=%u video2Answer=%u\n", flags, aLen, v1Len, v2Len);
        if (!mediaStarted)
        {
            if (mp.videoPort == 0)
            {
                LOG("[avc] type2 without type1 port; cannot start media\n");
                return false;
            }
            g_sh.mediaThread = start_media(c.s, mp);
            if (!g_sh.mediaThread.joinable())
            {
                update_window_title("UDP setup failed");
                return false;
            }
            g_sh.decodeThread = std::thread(decode_thread_fn);
            mediaStarted = true;
            update_window_title("streaming");
        }
    }
    else if (type == 3)
    {
        if (payload.size() < 0x12)
        {
            LOG("[avc] type3 short\n");
            return false;
        }
        uint32_t errType = rd_be32(&payload[0xA]);
        uint32_t sub = rd_be32(&payload[0xE]);
        LOG("[avc] server error: type=%u subCode=%u\n", errType, sub);
        if (ver == 1 && errType == 1 && sub == 1)
        {
            g_sh.sessionBusy = true;
            LOG("[avc] High Performance session already active on the Mac. "
                "Disconnect the existing session before reconnecting.\n");
        }
        return false;
    }
    else
    {
        LOG("[avc] unknown message type %u\n", type);
    }
    return true;
}

static std::mutex inputMutex;
static std::condition_variable inputReady;
static std::vector<uint8_t> pendingInput;
static size_t pendingClipboardBytes;

void queue_input(const uint8_t* bytes, size_t size)
{
    std::lock_guard<std::mutex> lock(inputMutex);
    if (g_stop)
    {
        return;
    }
    if (pendingInput.size() - pendingClipboardBytes + size > 65536)
    {
        LOG("[rfb] input backlog exceeded, closing session\n");
        g_stop = true;
    }
    else
    {
        pendingInput.insert(pendingInput.end(), bytes, bytes + size);
    }
    inputReady.notify_one();
}

static void send_input(Conn& c)
{
    std::vector<uint8_t> batch;
    for (;;)
    {
        {
            std::unique_lock<std::mutex> lock(inputMutex);
            inputReady.wait(lock,
                            []
                            {
                                return g_stop || !pendingInput.empty();
                            });
            if (pendingInput.empty())
            {
                return;
            }
            batch.swap(pendingInput);
            pendingClipboardBytes = 0;
        }
        if (!c.send_all(batch.data(), batch.size()))
        {
            LOG("[rfb] input send failed\n");
            shutdown(c.s, SD_BOTH);
            return;
        }
        batch.clear();
    }
}

// RFB RichCursor (-239) uses the ServerInit pixel format and an MSB-first visibility mask.
static bool read_cursor(Conn& c, const uint8_t* rh, const uint8_t* format)
{
    unsigned w = rd_be16(rh + 4), h = rd_be16(rh + 6);
    if (w > 1000 || h > 1000)
    {
        return false;
    }
    CursorImage image{w, h, rd_be16(rh), rd_be16(rh + 2), {}};
    if (w && h)
    {
        if (format[0] != 8 && format[0] != 16 && format[0] != 32)
        {
            return false;
        }
        const size_t pixelCount = size_t(w) * h;
        const size_t bpp = format[0] / 8, stride = (w + 7) / 8;
        std::vector<uint8_t> data(pixelCount * bpp + stride * h);
        if (!c.recv_all(data.data(), data.size()))
        {
            return false;
        }
        if (!format[3])
        {
            return true;
        }
        unsigned maxima[] = {rd_be16(format + 4), rd_be16(format + 6), rd_be16(format + 8)};
        for (int k = 0; k < 3; ++k)
        {
            if (!maxima[k] || format[10 + k] >= format[0])
            {
                return false;
            }
        }
        image.hotX = std::min(image.hotX, w - 1);
        image.hotY = std::min(image.hotY, h - 1);
        image.pixels.resize(pixelCount);
        const uint8_t* mask = data.data() + pixelCount * bpp;
        for (size_t i = 0; i < pixelCount; ++i)
        {
            size_t x = i % w;
            if (!(mask[i / w * stride + x / 8] & (0x80 >> (x % 8))))
            {
                continue;
            }
            uint32_t value = 0, argb = 0xff;
            for (unsigned j = 0; j < bpp; ++j)
            {
                value = (value << 8) | data[i * bpp + (format[2] ? j : bpp - j - 1)];
            }
            for (int k = 0; k < 3; ++k)
            {
                unsigned channel = (value >> format[10 + k]) & maxima[k];
                argb = (argb << 8) | (channel * 255 / maxima[k]);
            }
            image.pixels[i] = argb;
        }
        if (std::all_of(image.pixels.begin(), image.pixels.end(),
                        [](uint32_t p)
                        {
                            return !p;
                        }))
        {
            image.pixels.clear();
        }
    }
    VLOG("[rfb] cursor %ux%u hotspot %u,%u\n", w, h, image.hotX, image.hotY);
    if (!update_cursor(g_sh.hwnd, std::move(image)))
    {
        LOG("[rfb] could not apply cursor\n");
    }
    return true;
}

static constexpr UINT WM_DISPLAY_READY = WM_APP + 4;
static constexpr UINT_PTR resizeTimer = 1;

static constexpr UINT WM_REMOTE_CLIPBOARD = WM_APP + 5;
static constexpr UINT_PTR clipboardTimer = 2;
static std::wstring pendingRemoteText;
static bool sendClipboard, packedClipboard;
static std::atomic<DWORD> clipboardSequence;

static bool receive_clipboard(Conn& c, uint8_t type, bool enabled, uint32_t session) {
    // The framework reads 15 more bytes after consuming the 0x1f message type.
    uint8_t header[16]{};
    const bool packed = type == 0x1f;
    if (!c.recv_all(header + 1, packed ? 15 : 7)) {
        return false;
    }
    uint32_t length = rd_be32(header + (packed ? 12 : 4));
    uint32_t size = packed ? rd_be32(header + 8) : 0;
    uint32_t id = packed ? rd_be32(header + 4) : 0;
    if (!enabled || !length || (id && id != session) || length > (packed ? maxClipboardBlob : maxClipboardText) ||
        (packed && (!size || size > maxClipboardBlob))) {
        return c.discard(length);
    }
    std::string payload(length, 0);
    if (!c.recv_all(payload.data(), length)) {
        return false;
    }
    auto text = clipboard_text(payload, size);
    if (!text.empty()) {
        std::lock_guard<std::mutex> lock(inputMutex);
        pendingRemoteText = std::move(text);
        PostMessageW(g_sh.hwnd, WM_REMOTE_CLIPBOARD, 0, 0);
    }
    return true;
}

static void sync_clipboard(HWND hwnd) {
    static int retries;
    KillTimer(hwnd, clipboardTimer);
    if (g_stop) {
        return;
    }
    if (!OpenClipboard(hwnd)) {
        if (++retries <= 10) {
            SetTimer(hwnd, clipboardTimer, 25, nullptr);
        } else {
            retries = 0;
            std::lock_guard<std::mutex> lock(inputMutex);
            pendingRemoteText.clear();
            VLOG("[clipboard] clipboard busy\n");
        }
        return;
    }
    retries = 0;
    std::wstring remote;
    bool send, packed;
    {
        std::lock_guard<std::mutex> lock(inputMutex);
        remote.swap(pendingRemoteText);
        send = sendClipboard;
        packed = packedClipboard;
    }
    std::wstring local;
    if (!remote.empty()) {
        if (!write_clipboard_text(remote)) {
            VLOG("[clipboard] could not set clipboard text\n");
        }
    } else if (send && GetClipboardOwner() != hwnd && GetClipboardSequenceNumber() != clipboardSequence &&
               IsClipboardFormatAvailable(CF_UNICODETEXT)) {
        local = read_clipboard_text();
    }
    clipboardSequence = GetClipboardSequenceNumber();
    CloseClipboard();
    if (!local.empty()) {
        auto packet = clipboard_packet(local, packed);
        std::lock_guard<std::mutex> lock(inputMutex);
        if (!g_stop && !packet.empty() && pendingClipboardBytes + packet.size() <= 7 * 1024 * 1024) {
            pendingInput.insert(pendingInput.end(), packet.begin(), packet.end());
            pendingClipboardBytes += packet.size();
            inputReady.notify_one();
        }
    }
}

static SIZE display_size(HWND hwnd)
{
    RECT rc{};
    if (IsIconic(hwnd) || !GetClientRect(hwnd, &rc))
    {
        return {};
    }
    return display_pixels(rc.right, rc.bottom);
}

// Apple RFBSetDisplayConfiguration v1: one virtual display with one 1:1 SDR mode.
static auto display_config(SIZE size)
{
    std::array<uint8_t, 12 + 0x9c + 28> msg{};
    msg[0] = 0x1d;
    wr_be16(msg.data() + 2, uint16_t(msg.size() - 4));
    wr_be16(msg.data() + 4, 1);
    wr_be16(msg.data() + 6, 1);
    auto* display = msg.data() + 12;
    wr_be16(display, uint16_t(msg.size() - 12));
    memcpy(display + 2, "HP Screen Sharing", sizeof("HP Screen Sharing"));
    wr_be32(display + 0x7a, 1); // dynamic resolution
    auto millimeters = [](LONG pixels)
    {
        float mm = pixels * 25.4f / 264.f;
        uint32_t bits;
        memcpy(&bits, &mm, sizeof bits);
        return bits;
    };
    wr_be32(display + 0x82, millimeters(size.cx));
    wr_be32(display + 0x86, millimeters(size.cy));
    wr_be32(display + 0x8a, size.cx);
    wr_be32(display + 0x8e, size.cy);
    wr_be32(display + 0x96, 7);
    wr_be16(display + 0x9a, 1);
    auto* mode = display + 0x9c;
    wr_be32(mode, size.cx);
    wr_be32(mode + 4, size.cy);
    wr_be32(mode + 8, size.cx);
    wr_be32(mode + 12, size.cy);
    wr_be32(mode + 16, 0x404e0000); // big-endian double 60.0, low word already zero
    return msg;
}

static void ctrl_thread_fn(const std::string& host, int port, const std::string& user, const std::string& pass,
                           bool observe, bool clipboard)
{
    Conn c;
    if (!connect_tcp(c, host, port))
    {
        LOG("[rfb] TCP connect to %s:%d failed\n", host.c_str(), port);
        update_window_title("connect failed");
        return;
    }
    LOG("[rfb] connected to %s:%d\n", host.c_str(), port);
    char banner[13] = {};
    if (!c.recv_all(banner, 12))
    {
        LOG("[rfb] no banner\n");
        return;
    }
    uint16_t maj, min;
    if (!parse_banner(banner, maj, min))
    {
        LOG("[rfb] bad banner\n");
        return;
    }
    LOG("[rfb] server banner %.12s", banner);
    bool modern = (maj == 3 && min >= 888);
    const char* ours = modern ? "RFB 003.889\n" : "RFB 003.003\n";
    if (!c.send_all(ours, 12))
    {
        return;
    }

    int authType = -1;
    if (modern)
    {
        uint8_t n = 0;
        if (!c.recv_all(&n, 1))
        {
            LOG("[rfb] no security type count\n");
            return;
        }
        if (n == 0)
        {
            LOG("[rfb] server refused connection\n");
            return;
        }
        std::vector<uint8_t> types(n);
        if (!c.recv_all(types.data(), n))
        {
            return;
        }
        std::string ts;
        for (auto& t : types)
        {
            if (min == 888 && t >= 3 && t <= 5)
            {
                t += 27;
            }
            ts += std::to_string(t) + " ";
        }
        LOG("[rfb] security types: %s\n", ts.c_str());
        for (auto t : types)
        {
            if (t == 30)
            {
                authType = 30;
                break;
            }
        }
        if (authType < 0)
        {
            for (auto t : types)
            {
                if (t == 1)
                {
                    authType = 1;
                    break;
                }
            }
        }
        if (authType < 0)
        {
            LOG("[rfb] unsupported security types (need 30 or 1)\n");
            return;
        }
        uint8_t at = (uint8_t)authType;
        if (!c.send_all(&at, 1))
        {
            return;
        }
    }
    else
    {
        uint8_t t4[4];
        if (!c.recv_all(t4, 4))
        {
            return;
        }
        uint32_t t = rd_be32(t4);
        if (t == 0)
        {
            LOG("[rfb] connection refused by server\n");
            return;
        }
        if (t == 1)
        {
            authType = 1;
        }
        else if (t == 2)
        {
            LOG("[rfb] legacy VNC DES auth not supported\n");
            return;
        }
        else
        {
            LOG("[rfb] unsupported legacy auth type %u\n", t);
            return;
        }
    }
    if (authType == 30)
    {
        if (!dh_auth(c, user, pass))
        {
            return;
        }
    }
    uint8_t res4[4];
    if (!c.recv_all(res4, 4))
    {
        LOG("[rfb] no auth result\n");
        return;
    }
    uint32_t authResult = rd_be32(res4);
    LOG("[rfb] authResult=%u\n", authResult);
    if (authResult != 0)
    {
        LOG("[rfb] authentication failed\n");
        update_window_title("auth failed");
        return;
    }

    // viewer flags byte: bit0=1 (credentials present), no session-select request
    uint8_t flags = 0x01;
    if (!c.send_all(&flags, 1))
    {
        return;
    }
    uint8_t si[24];
    if (!c.recv_all(si, 24))
    {
        LOG("[rfb] no server init\n");
        return;
    }
    uint16_t fbW = rd_be16(si), fbH = rd_be16(si + 2);
    uint32_t nameLen = rd_be32(si + 20);
    LOG("[rfb] server init: %ux%u nameLen=%u\n", fbW, fbH, nameLen);
    if (fbW > 0xEA60 || fbH > 0xEA60 || nameLen >= 0x401)
    {
        LOG("[rfb] invalid server init\n");
        return;
    }
    std::string name;
    uint32_t serverFlags = 0;
    uint8_t cmds[16] = {0};
    if (nameLen != 0)
    {
        if (modern && nameLen >= 0x16)
        {
            uint8_t t2[2];
            if (!c.recv_all(t2, 2))
            {
                return;
            }
            uint16_t temp = rd_be16(t2);
            if (temp != 0)
            {
                std::vector<uint8_t> nb(nameLen - 1);
                if (!c.recv_all(nb.data(), nb.size()))
                {
                    return;
                }
                name.assign((const char*)nb.data(), nb.size());
            }
            else
            {
                uint8_t sf[4];
                if (!c.recv_all(sf, 4))
                {
                    return;
                }
                serverFlags = rd_be32(sf);
                if (!c.recv_all(cmds, 16))
                {
                    return;
                }
                LOG("[rfb] extended info: serverFlags=%x cmds28=%d cmds29=%d\n", serverFlags,
                    !!(cmds[3] & 0x08), !!(cmds[3] & 0x04));
                if (serverFlags & 8)
                {
                    LOG("[rfb] server unable to read the screen\n");
                    return;
                }
            }
        }
        else
        {
            std::vector<uint8_t> nb(nameLen);
            if (!c.recv_all(nb.data(), nb.size()))
            {
                return;
            }
            name.assign((const char*)nb.data(), nb.size());
        }
    }
    LOG("[rfb] desktop name: '%s'\n", name.c_str());
    if (!name.empty() && name.size() < 100)
    {
        update_window_title(name.c_str());
    }

    // ViewerInformation (type 0x21, 66 bytes)
    uint8_t vi[66] = {0};
    vi[0] = 0x21;
    vi[2] = 0x00;
    vi[3] = 0x3E;
    vi[4] = 0x00;
    vi[5] = 0x01;
    wr_be32(vi + 6, 2);     // viewerApp = Screen Sharing app
    wr_be32(vi + 0xA, 7);   // app major
    wr_be32(vi + 0xE, 0);   // app minor
    wr_be32(vi + 0x12, 0);  // app bugfix
    wr_be32(vi + 0x16, 26); // OS major (macOS 26)
    wr_be32(vi + 0x1A, 0);
    wr_be32(vi + 0x1E, 1);
    vi[0x22] = 0xB0;
    vi[0x24] = 0x0C;
    vi[0x25] = 0x03;
    vi[0x26] = 0x90;
    vi[0x2C] = 0x40;
    if (!c.send_all(vi, sizeof vi))
    {
        return;
    }

    // SetMode (0x0A): mode u16be at offset 2 (1 = control, 2 = observe).
    // Server: LDRH [buf+2]; REV16; CMP #2; B.HI -> -2, so the mode must be 00 01 / 00 02.
    uint8_t sm[4] = {0x0A, 0x00, 0x00, 0x00};
    wr_be16(sm + 2, observe ? 2 : 1);
    if (!c.send_all(sm, 4))
    {
        return;
    }

    const bool canResize = !observe && supports_dynamic_resolution(serverFlags, cmds);
    SIZE initialSize{};
    if (canResize)
    {
        initialSize = display_size(g_sh.hwnd);
        if (initialSize.cx)
        {
            auto config = display_config(initialSize);
            if (!c.send_all(config.data(), config.size()))
            {
                return;
            }
            LOG("[rfb] requested virtual display %ldx%ld\n", initialSize.cx, initialSize.cy);
        }
    }
    else if (!observe)
    {
        LOG("[rfb] virtual display configuration unavailable, using local scaling\n");
    }

    // Only request a local cursor shape in control mode.
    {
        int32_t encs[] = {1010, 0, -223, -239};
        uint16_t count = observe ? 3 : 4;
        uint8_t se[4 + sizeof(encs)];
        se[0] = 0x02;
        se[1] = 0x00;
        wr_be16(se + 2, count);
        for (size_t i = 0; i < count; ++i)
        {
            wr_be32(se + 4 + 4 * i, (uint32_t)encs[i]);
        }
        if (!c.send_all(se, 4 + count * 4))
        {
            return;
        }
    }
    auto send_fbur = [&](bool incremental)
    {
        uint8_t f[10];
        f[0] = 0x03;
        f[1] = incremental ? 1 : 0;
        wr_be16(f + 2, 0);
        wr_be16(f + 4, 0);
        wr_be16(f + 6, fbW);
        wr_be16(f + 8, fbH);
        return c.send_all(f, 10);
    };
    if (!send_fbur(false))
    {
        return;
    }
    LOG("[rfb] configuration sent (ViewerInformation, SetMode=%s, SetEncodings, FBUpdateRequest)\n",
        observe ? "observe" : "control");

    clipboard = clipboard && modern && !observe;
    const bool autoClipboard = clipboard && (cmds[14] & 0x04);
    uint32_t clipboardSession = 0;
    if (autoClipboard) {
        const uint8_t enable[8] = {0x15, 0, 0, 1};
        if (!c.send_all(enable, sizeof enable)) {
            return;
        }
    }
    if (clipboard && ((cmds[12] & 2) || (cmds[15] & 1))) {
        std::lock_guard<std::mutex> lock(inputMutex);
        packedClipboard = (cmds[15] & 1) != 0;
        clipboardSequence = GetClipboardSequenceNumber();
        sendClipboard = AddClipboardFormatListener(g_sh.hwnd) != FALSE;
        if (!sendClipboard) {
            LOG("[clipboard] could not monitor local changes (%lu)\n", GetLastError());
        }
    }
    MediaParams mp{};
    bool mediaStarted = false;
    std::thread writer;
    if (!observe)
    {
        writer = std::thread(send_input, std::ref(c));
        PostMessageW(g_sh.hwnd, WM_REMOTE_SIZE, fbW, fbH);
    }
    while (!g_stop)
    {
        uint8_t type;
        if (!c.recv_all(&type, 1))
        {
            if (g_stop)
            {
                break;
            }
            LOG("[rfb] control connection closed\n");
            break;
        }
        if (type == 0)
        { // FramebufferUpdate
            uint8_t hdr[3];
            if (!c.recv_all(hdr, 3))
            {
                break;
            }
            uint16_t nRects = rd_be16(hdr + 1);
            for (uint16_t r = 0; r < nRects && !g_stop; ++r)
            {
                uint8_t rh[12];
                if (!c.recv_all(rh, 12))
                {
                    goto done;
                }
                uint16_t rw = rd_be16(rh + 4), rhh = rd_be16(rh + 6);
                int32_t enc = (int32_t)rd_be32(rh + 8);
                if (enc == 1010)
                {
                    uint8_t pl[2];
                    if (!c.recv_all(pl, 2))
                    {
                        goto done;
                    }
                    uint16_t P = rd_be16(pl);
                    // AVC offsets include the length word, but its value excludes it.
                    std::vector<uint8_t> payload(P + 2);
                    memcpy(payload.data(), pl, 2);
                    if (!c.recv_all(payload.data() + 2, P))
                    {
                        goto done;
                    }
                    bool wasStarted = mediaStarted;
                    if (!handle_avc_msg(c, payload, mp, mediaStarted))
                    {
                        goto done;
                    }
                    if (canResize && !wasStarted && mediaStarted)
                    {
                        PostMessageW(g_sh.hwnd, WM_DISPLAY_READY, initialSize.cx, initialSize.cy);
                    }
                }
                else if (enc == -239)
                {
                    if (!read_cursor(c, rh, si + 4))
                    {
                        goto done;
                    }
                }
                else if (enc == -223)
                {
                    if (!rw || !rhh)
                    {
                        goto done;
                    }
                    fbW = rw;
                    fbH = rhh;
                    LOG("[rfb] desktop size %ux%u\n", fbW, fbH);
                    if (!observe)
                    {
                        PostMessageW(g_sh.hwnd, WM_REMOTE_SIZE, fbW, fbH);
                    }
                }
                else if (enc == 0)
                { // raw rect: skip
                    if ((si[4] != 8 && si[4] != 16 && si[4] != 32) || !c.discard(size_t(rw) * rhh * (si[4] / 8)))
                    {
                        goto done;
                    }
                }
                else
                {
                    LOG("[rfb] unsupported framebuffer encoding %d (%ux%u)\n", enc, rw, rhh);
                    goto done;
                }
            }
            if (!send_fbur(true))
            {
                break;
            }
        }
        else if (type == 1)
        { // SetColourMapEntries
            uint8_t b[5];
            if (!c.recv_all(b, sizeof b) || !c.discard(size_t(rd_be16(b + 3)) * 6))
            {
                break;
            }
        }
        else if (type == 2)
        { // Bell
            MessageBeep(MB_OK);
        }
        else if (type == 3 || type == 0x1f)
        {
            if (!receive_clipboard(c, type, clipboard, clipboardSession))
            {
                break;
            }
        }
        else if (type == 20)
        { // Apple MiscStateChange
            uint8_t b[7];
            if (!c.recv_all(b, sizeof b))
            {
                break;
            }
            uint16_t len = rd_be16(b + 1), state = rd_be16(b + 5);
            if (len < 4)
            {
                LOG("[rfb] invalid state change length %u\n", len);
                break;
            }
            if (!c.discard(len - 4))
            {
                break;
            }
            VLOG("[rfb] state change %u\n", state);
            if (state == 2 && autoClipboard && (cmds[13] & 0x10)) {
                // A pasteboard change notification requests a fresh full-data transfer.
                uint8_t request[8] = {0x0b};
                if (!rand_bytes(&clipboardSession, sizeof clipboardSession) || !clipboardSession) {
                    continue;
                }
                wr_be32(request + 4, clipboardSession);
                if (!c.send_all(request, sizeof request)) {
                    break;
                }
            }
            if (state == 1)
            {
                LOG("[rfb] remote user closed connection\n");
                break;
            }
        }
        else
        {
            LOG("[rfb] unknown server message type %u\n", type);
            break;
        }
    }
done:
    if (sendClipboard) {
        RemoveClipboardFormatListener(g_sh.hwnd);
    }
    {
        std::lock_guard<std::mutex> lock(inputMutex);
        g_stop = true;
    }
    inputReady.notify_one();
    if (writer.joinable())
    {
        writer.join();
    }
    PostMessageW(g_sh.hwnd, WM_REMOTE_SIZE, 0, 0);
    g_sh.qCv.notify_all();
}

// ------------------------------------------------------------------ Win32 window

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    static bool displayReady = false;
    static SIZE requested{};
    static bool renderFailed = false;
    if (msg == WM_REMOTE_SIZE && !wp && !lp && !renderFailed)
    {
        update_window_title(g_sh.sessionBusy ? "High Performance session already active on the Mac" : "session ended");
    }
    if (handle_input(hwnd, msg, wp, lp, g_renderer.viewport()))
    {
        return TRUE;
    }
    switch (msg)
    {
    case WM_CLIPBOARDUPDATE:
    case WM_REMOTE_CLIPBOARD:
        sync_clipboard(hwnd);
        return 0;
    case WM_DISPLAY_READY:
        displayReady = true;
        requested = {LONG(wp), LONG(lp)};
        // The window may have changed size during media negotiation.
        SetTimer(hwnd, resizeTimer, 200, nullptr);
        return 0;
    case WM_DPICHANGED:
    {
        RECT bounds = *reinterpret_cast<const RECT*>(lp);
        if (!(GetWindowLongW(hwnd, GWL_STYLE) & WS_OVERLAPPEDWINDOW))
        {
            MONITORINFO monitor{sizeof(MONITORINFO)};
            if (GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor))
            {
                bounds = monitor.rcMonitor;
            }
        }
        SetWindowPos(hwnd, nullptr, bounds.left, bounds.top, bounds.right - bounds.left, bounds.bottom - bounds.top,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        return 0;
    }
    case WM_SIZE:
        InvalidateRect(hwnd, nullptr, FALSE);
        if (displayReady && wp != SIZE_MINIMIZED)
        {
            SetTimer(hwnd, resizeTimer, 200, nullptr);
        }
        return 0;
    case WM_TIMER:
    {
        if (wp == clipboardTimer) {
            sync_clipboard(hwnd);
            return 0;
        }
        if (wp != resizeTimer)
        {
            break;
        }
        KillTimer(hwnd, resizeTimer);
        SIZE size = display_size(hwnd);
        if (displayReady && !g_stop && size.cx && (size.cx != requested.cx || size.cy != requested.cy))
        {
            auto config = display_config(size);
            queue_input(config.data(), config.size());
            requested = size;
            LOG("[rfb] requested virtual display %ldx%ld\n", size.cx, size.cy);
        }
        return 0;
    }
    case WM_APP + 1:
        g_sh.framePending = false;
        [[fallthrough]];
    case WM_PAINT:
    {
        if (msg == WM_PAINT)
        {
            ValidateRect(hwnd, nullptr);
        }
        std::shared_ptr<AVFrame> frame;
        {
            std::lock_guard<std::mutex> lock(g_sh.frameMutex);
            frame = g_sh.frame;
        }
        if (frame && !renderFailed && !IsIconic(hwnd))
        {
            HRESULT hr = g_renderer.draw(hwnd, *frame);
            if (FAILED(hr))
            {
                LOG("[d3d11] draw failed 0x%08lx\n", (unsigned long)hr);
                if (frame->format == AV_PIX_FMT_D3D11 || frame->format == AV_PIX_FMT_CUDA)
                {
                    g_sh.hwDrawFailed = true;
                    return 0;
                }
                update_window_title("D3D11 render failed");
                renderFailed = true;
                g_stop = true;
                g_sh.qCv.notify_all();
            }
            else if (hr == S_OK && ++g_sh.presented == 1)
            {
                LOG("[d3d11] first frame presented\n");
            }
        }
        return 0;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        g_stop = true;
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void usage()
{
    printf("usage: hpclient.exe <host> [port] -u <user> -p <password> [options]\n"
           "  Control mode requests the window size on supported Macs (800x600 to 3840x2160).\n"
           "  --observe          view without sending mouse or keyboard input\n"
           "  --hwdec MODE       auto (default), nvdec, qsv (Intel oneVPL), software,\n"
           "                     d3d11va, d3d12va, dxva2 or amf (AMD). The latter four request SDR 4:2:0.\n"
           "                     Auto prefers NVIDIA then Intel. Hardware failure falls back to software.\n"
           "  --clipboard        share plain text both ways in control mode (unencrypted, off by default)\n"
           "  Alt+Enter toggles fullscreen. Alt+F4 closes the viewer. Esc goes to the remote desktop.\n"
           "  --verbose          verbose logs\n"
           "  --selfcheck        run built-in self checks\n"
           "  --emit-offer DIR   write sample offer blobs to DIR and exit\n");
}

static int emit_offers(const char* dir)
{
    struct E
    {
        const char* name;
        int mode;
        bool hdr;
        uint32_t ssrc;
    };
    E list[] = {{"offer_v7_ours.bin", 7, false, 0x9ABCDEF0u},
                {"offer_v7hdr_ours.bin", 7, true, 0x9ABCDEF1u},
                {"offer_a8_ours.bin", 8, false, 0x9ABCDEF2u}};
    for (auto& e : list)
    {
        std::vector<uint8_t> b =
            build_offer_blob(e.mode, e.hdr, e.ssrc, "12345678-1234-4234-8234-123456789ABC", 0xEED38F41FB163800ULL);
        std::string path = std::string(dir) + "/" + e.name;
        if (b.empty())
        {
            LOG("cannot generate %s\n", path.c_str());
            return 1;
        }
        FILE* f = fopen(path.c_str(), "wb");
        if (!f)
        {
            LOG("cannot write %s\n", path.c_str());
            return 1;
        }
        const size_t written = fwrite(b.data(), 1, b.size(), f);
        if (fclose(f) != 0 || written != b.size())
        {
            LOG("cannot finish writing %s\n", path.c_str());
            return 1;
        }
        printf("wrote %s (%zu bytes)\n", path.c_str(), b.size());
    }
    return 0;
}

static bool has_std_handle(DWORD id)
{
    HANDLE h = GetStdHandle(id);
    return h && h != INVALID_HANDLE_VALUE && GetFileType(h) != FILE_TYPE_UNKNOWN;
}

static void attach_parent_console()
{
    const bool needOut = !has_std_handle(STD_OUTPUT_HANDLE);
    const bool needErr = !has_std_handle(STD_ERROR_HANDLE);
    if ((!needOut && !needErr) || !AttachConsole(ATTACH_PARENT_PROCESS))
    {
        return;
    }
    FILE* stream = nullptr;
    if (needOut)
    {
        freopen_s(&stream, "CONOUT$", "w", stdout);
    }
    if (needErr)
    {
        freopen_s(&stream, "CONOUT$", "w", stderr);
    }
}

static std::vector<std::string> command_line_args()
{
    int argc = 0;
    LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!wargv)
    {
        return {};
    }
    std::vector<std::string> args;
    args.reserve(size_t(argc));
    for (int i = 0; i < argc; ++i)
    {
        int len = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
        if (len > 1)
        {
            std::string s(size_t(len - 1), '\0');
            WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), len, nullptr, nullptr);
            args.push_back(std::move(s));
        }
        else
        {
            args.emplace_back();
        }
    }
    LocalFree(wargv);
    return args;
}

static int run_app(const std::vector<std::string>& args, HINSTANCE hInstance, int nCmdShow)
{
    std::string host, user, pass;
    uint16_t port = 0;
    bool observe = false;
    bool clipboard = false;
    HwDec& hwdec = g_sh.hwdec;
    if (args.size() < 2)
    {
        usage();
        return 2;
    }
    for (size_t i = 1; i < args.size(); ++i)
    {
        const std::string& a = args[i];
        if (a == "--selfcheck")
        {
            return run_selfcheck();
        }
        if (a == "--emit-offer" && i + 1 < args.size())
        {
            return emit_offers(args[++i].c_str());
        }
        if (a == "--hwdec")
        {
            if (++i == args.size() || !parse_hwdec(args[i].c_str(), hwdec))
            {
                LOG("--hwdec requires auto, nvdec, qsv, software, d3d11va, d3d12va, dxva2 or amf\n");
                return 2;
            }
            continue;
        }
        if (a == "--observe")
        {
            observe = true;
            continue;
        }
        if (a == "--clipboard")
        {
            clipboard = true;
            continue;
        }
        if (a == "--verbose")
        {
            g_verbose = true;
            continue;
        }
        if ((a == "-u" || a == "--user") && i + 1 < args.size())
        {
            user = args[++i];
            continue;
        }
        if ((a == "-p" || a == "--password") && i + 1 < args.size())
        {
            pass = args[++i];
            continue;
        }
        if (a == "-h" || a == "--help")
        {
            usage();
            return 0;
        }
        if (host.empty())
        {
            host = a;
            continue;
        }
        if (!port)
        {
            if (!parse_u16(a, port) || !port)
            {
                LOG("invalid port (expected 1-65535)\n");
                return 2;
            }
            continue;
        }
        LOG("unknown argument %s\n", a.c_str());
        usage();
        return 2;
    }
    if (host.empty())
    {
        usage();
        return 2;
    }
    if (!port)
    {
        port = 5900;
    }

    // Use physical pixels for the remote display, D3D viewport and mouse on every monitor.
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2))
    {
        VLOG("[window] could not enable per-monitor DPI awareness (%lu)\n", GetLastError());
    }
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = hInstance;
    wc.hIcon = static_cast<HICON>(LoadImageW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                                             GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), LR_SHARED));
    wc.hIconSm = static_cast<HICON>(LoadImageW(hInstance, MAKEINTRESOURCEW(IDI_APP_ICON), IMAGE_ICON,
                                               GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), LR_SHARED));
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    wc.lpszClassName = L"HpClientWnd";
    RegisterClassExW(&wc);
    g_sh.hwnd = CreateWindowExW(0, wc.lpszClassName, L"HP Screen Sharing", WS_OVERLAPPEDWINDOW, CW_USEDEFAULT,
                                CW_USEDEFAULT, 1280, 800, nullptr, nullptr, wc.hInstance, nullptr);
    if (!g_sh.hwnd)
    {
        LOG("CreateWindow failed\n");
        return 1;
    }
    HRESULT hr = g_renderer.init(g_sh.hwnd, hwdec);
    if (FAILED(hr))
    {
        LOG("[d3d11] init failed 0x%08lx\n", (unsigned long)hr);
        DestroyWindow(g_sh.hwnd);
        return 1;
    }
    if (hwdec != HwDec::Software && !ffmpeg_backend(hwdec) && !g_renderer.cudaDevice() && !g_renderer.qsvDevice())
    {
        LOG("[dec] hardware decoder unavailable, falling back to software\n");
    }
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
    {
        LOG("WSAStartup failed\n");
        DestroyWindow(g_sh.hwnd);
        return 1;
    }
    LOG("[d3d11] renderer ready\n");
    ShowWindow(g_sh.hwnd, nCmdShow);

    std::thread ctrl(ctrl_thread_fn, host, port, user, pass, observe, clipboard);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0)
    {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    g_stop = true;
    g_sh.qCv.notify_all();
    if (ctrl.joinable())
    {
        ctrl.join();
    }
    if (g_sh.mediaThread.joinable())
    {
        g_sh.mediaThread.join();
    }
    if (g_sh.decodeThread.joinable())
    {
        g_sh.decodeThread.join();
    }
    g_sh.frame.reset();
    WSACleanup();
    return 0;
}

int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE, LPSTR, int nCmdShow)
{
    attach_parent_console();
    return run_app(command_line_args(), hInstance, nCmdShow);
}
