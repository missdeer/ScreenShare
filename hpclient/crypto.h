// Crypto primitives for the HP Screen Sharing client: AES-ECB/CTR (BCrypt), RFC 3711 KDF,
// SRTP/SRTCP AES-CM, and a Montgomery modpow for the DH (auth type 30) handshake.
#pragma once
#include <cstdint>
#include <cstddef>
#include <vector>

[[nodiscard]] bool rand_bytes(void* p, size_t n);

class AesEcb
{
  public:
    AesEcb() = default;
    ~AesEcb();
    AesEcb(const AesEcb&) = delete;
    AesEcb& operator=(const AesEcb&) = delete;
    bool init(const uint8_t* key, size_t keyLen);                    // 16 or 32 bytes
    bool encrypt(const uint8_t* in, uint8_t* out, size_t len) const; // len % 16 == 0
  private:
    void* hAlg_ = nullptr;
    void* hKey_ = nullptr;
};

// RFC 3711 KDF: derives n bytes with the given label (r = 0) from master key + 14-byte salt.
std::vector<uint8_t> srtp_kdf(const uint8_t* key, size_t keyLen, const uint8_t salt[14], uint8_t label, size_t n);

struct SrtpCrypto
{
    AesEcb aes;
    uint8_t salt[14]{};
    std::vector<uint8_t> authKey;
    bool tag(const uint8_t* data, size_t len, uint8_t out[10]) const;
    // labelKey / labelSalt: SRTP 0x00/0x02, SRTCP 0x03/0x05
    bool init(const uint8_t master[46], uint8_t labelKey, uint8_t labelSalt);
    // XORs buf[0..len) with the keystream for (ssrc, 48-bit index).
    [[nodiscard]] bool crypt(uint32_t ssrc, uint64_t index, uint8_t* buf, size_t len) const;
    static void build_iv(const uint8_t salt[14], uint32_t ssrc, uint64_t index, uint8_t iv[16]);
};

struct SrtpConn
{
    SrtpCrypto rx;     // SRTP, server->viewer key (S2V), labels 0/2
    SrtpCrypto rxRtcp; // SRTCP, server->viewer key (S2V), labels 3/5
    SrtpCrypto tx;     // SRTCP, viewer->server key (V2S), labels 3/5
    bool init(const uint8_t rxMaster[46], const uint8_t txMaster[46]);
    // Decrypts an SRTP packet in place; on success returns the RTP payload+header and
    // updates ROC/seq state only after authenticating the packet.
    bool unprotect_rtp(std::vector<uint8_t>& pkt);
    // Builds an SRTCP-protected RTCP packet from a plain RTCP packet.
    std::vector<uint8_t> protect_rtcp(const std::vector<uint8_t>& rtcp, uint32_t ssrc, uint32_t index);
    // RTCP replay/unprotect for incoming SRTCP (returns false on failure).
    bool unprotect_rtcp(std::vector<uint8_t>& pkt);
    uint32_t txIndex = 0;
    uint16_t lastSeq = 0;
    uint32_t roc = 0;
    bool haveSeq = false;
    uint32_t maxRtcpIndex = 0;
    bool haveRtcpIndex = false;
};

// Big-endian padded modpow: base^exp mod mod, returns mod.size() bytes (empty on error).
std::vector<uint8_t> bn_modpow(const std::vector<uint8_t>& base, const std::vector<uint8_t>& exp,
                               const std::vector<uint8_t>& mod);

// DH client with supplied private key: pub = g^priv mod p, shared = serverPub^priv mod p.
// Both outputs are big-endian, zero padded to prime.size() bytes.
bool dh_client(const std::vector<uint8_t>& prime, uint16_t gen, const std::vector<uint8_t>& serverPub,
               const std::vector<uint8_t>& priv, std::vector<uint8_t>& clientPubOut, std::vector<uint8_t>& sharedOut);

// MD5 digest (used for the type-30 auth AES key: MD5(shared secret)).
bool md5(const uint8_t* data, size_t len, uint8_t out[16]);
