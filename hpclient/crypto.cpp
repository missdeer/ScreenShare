#include "crypto.h"
#include <windows.h>
#include <bcrypt.h>
#include <climits>
#include <cstring>
#include <algorithm>
#include <openssl/bn.h>
#include <openssl/hmac.h>

#ifndef NT_SUCCESS
#define NT_SUCCESS(s) (((NTSTATUS)(s)) >= 0)
#endif

bool rand_bytes(void* p, size_t n)
{
    return n <= ULONG_MAX && NT_SUCCESS(BCryptGenRandom(nullptr, (PUCHAR)p, (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG));
}

AesEcb::~AesEcb()
{
    if (hKey_)
    {
        BCryptDestroyKey((BCRYPT_KEY_HANDLE)hKey_);
    }
    if (hAlg_)
    {
        BCryptCloseAlgorithmProvider((BCRYPT_ALG_HANDLE)hAlg_, 0);
    }
}

bool AesEcb::init(const uint8_t* key, size_t keyLen)
{
    if (hKey_)
    {
        BCryptDestroyKey((BCRYPT_KEY_HANDLE)hKey_);
        hKey_ = nullptr;
    }
    if (hAlg_)
    {
        BCryptCloseAlgorithmProvider((BCRYPT_ALG_HANDLE)hAlg_, 0);
        hAlg_ = nullptr;
    }
    if (keyLen != 16 && keyLen != 32)
    {
        return false;
    }
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (!NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_AES_ALGORITHM, nullptr, 0)))
    {
        return false;
    }
    if (!NT_SUCCESS(BCryptSetProperty(alg, BCRYPT_CHAINING_MODE, (PUCHAR)BCRYPT_CHAIN_MODE_ECB,
                                      sizeof(BCRYPT_CHAIN_MODE_ECB), 0)))
    {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    BCRYPT_KEY_HANDLE key_h = nullptr;
    if (!NT_SUCCESS(BCryptGenerateSymmetricKey(alg, &key_h, nullptr, 0, (PUCHAR)key, (ULONG)keyLen, 0)))
    {
        BCryptCloseAlgorithmProvider(alg, 0);
        return false;
    }
    hAlg_ = alg;
    hKey_ = key_h;
    return true;
}

bool AesEcb::encrypt(const uint8_t* in, uint8_t* out, size_t len) const
{
    if (!hKey_ || len > ULONG_MAX || (len % 16) != 0)
    {
        return false;
    }
    if (len == 0)
    {
        return true;
    }
    ULONG cb = 0;
    return NT_SUCCESS(BCryptEncrypt((BCRYPT_KEY_HANDLE)hKey_, (PUCHAR)in, (ULONG)len, nullptr, nullptr, 0, out,
                                    (ULONG)len, &cb, 0)) &&
           cb == len;
}

std::vector<uint8_t> srtp_kdf(const uint8_t* key, size_t keyLen, const uint8_t salt[14], uint8_t label, size_t n)
{
    std::vector<uint8_t> out(n, 0);
    AesEcb aes;
    if (n == 0 || !aes.init(key, keyLen))
    {
        return {};
    }
    // x = master_salt XOR (label || r); key_id is right-aligned: label in byte 7, r (48-bit) in bytes 8..13.
    uint8_t iv[16] = {0};
    memcpy(iv, salt, 14);
    iv[7] ^= label;
    size_t done = 0;
    while (done < n)
    {
        uint8_t ks[16];
        if (!aes.encrypt(iv, ks, 16))
        {
            return {};
        }
        size_t c = std::min<size_t>(16, n - done);
        memcpy(out.data() + done, ks, c);
        done += c;
        for (int i = 15; i >= 0 && ++iv[i] == 0; --i)
        {
        }
    }
    return out;
}

bool SrtpCrypto::init(const uint8_t master[46], uint8_t labelKey, uint8_t labelSalt)
{
    authKey = srtp_kdf(master, 32, master + 32, labelKey + 1, 20);
    std::vector<uint8_t> k = srtp_kdf(master, 32, master + 32, labelKey, 32);
    std::vector<uint8_t> s = srtp_kdf(master, 32, master + 32, labelSalt, 14);
    if (authKey.empty() || k.empty() || s.empty())
    {
        return false;
    }
    memcpy(salt, s.data(), 14);
    return aes.init(k.data(), 32);
}

void SrtpCrypto::build_iv(const uint8_t salt[14], uint32_t ssrc, uint64_t index, uint8_t iv[16])
{
    memset(iv, 0, 16);
    memcpy(iv, salt, 14);
    iv[4] ^= (uint8_t)(ssrc >> 24);
    iv[5] ^= (uint8_t)(ssrc >> 16);
    iv[6] ^= (uint8_t)(ssrc >> 8);
    iv[7] ^= (uint8_t)ssrc;
    iv[8] ^= (uint8_t)(index >> 40);
    iv[9] ^= (uint8_t)(index >> 32);
    iv[10] ^= (uint8_t)(index >> 24);
    iv[11] ^= (uint8_t)(index >> 16);
    iv[12] ^= (uint8_t)(index >> 8);
    iv[13] ^= (uint8_t)index;
}

bool SrtpCrypto::crypt(uint32_t ssrc, uint64_t index, uint8_t* buf, size_t len) const
{
    uint8_t iv[16], ks[16];
    build_iv(salt, ssrc, index, iv);
    for (size_t off = 0; off < len; off += 16)
    {
        if (!aes.encrypt(iv, ks, 16))
        {
            return false;
        }
        size_t c = std::min<size_t>(16, len - off);
        for (size_t i = 0; i < c; ++i)
        {
            buf[off + i] ^= ks[i];
        }
        for (int i = 15; i >= 0 && ++iv[i] == 0; --i)
        {
        }
    }
    return true;
}

bool SrtpCrypto::tag(const uint8_t* data, size_t len, uint8_t out[10]) const
{
    uint8_t digest[EVP_MAX_MD_SIZE];
    if (authKey.empty() || !HMAC(EVP_sha1(), authKey.data(), (int)authKey.size(), data, len, digest, nullptr))
    {
        return false;
    }
    memcpy(out, digest, 10);
    return true;
}

static uint32_t be32(const uint8_t* p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}
static void put_be32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

bool SrtpConn::init(const uint8_t rxMaster[46], const uint8_t txMaster[46])
{
    return rx.init(rxMaster, 0x00, 0x02) && rxRtcp.init(rxMaster, 0x03, 0x05) && tx.init(txMaster, 0x03, 0x05);
}

bool SrtpConn::unprotect_rtp(std::vector<uint8_t>& pkt)
{
    if (pkt.size() < 22 || (pkt[0] >> 6) != 2)
    {
        return false;
    }
    size_t hdr = 12 + 4 * (size_t)(pkt[0] & 0x0F);
    if (hdr > pkt.size())
    {
        return false;
    }
    if (pkt[0] & 0x10)
    { // header extension
        if (hdr + 4 > pkt.size())
        {
            return false;
        }
        size_t extWords = ((size_t)pkt[hdr + 2] << 8) | pkt[hdr + 3];
        hdr += 4 + 4 * extWords;
        if (hdr > pkt.size())
        {
            return false;
        }
    }
    uint16_t seq = (uint16_t)((pkt[2] << 8) | pkt[3]);
    const size_t len = pkt.size() - 10;
    if (hdr > len)
    {
        return false;
    }
    uint32_t packetRoc = roc;
    if (haveSeq && lastSeq - seq > 32768)
    {
        ++packetRoc;
    }
    if (haveSeq && seq - lastSeq > 32768 && packetRoc)
    {
        --packetRoc;
    }
    // Authenticate the ciphertext followed by the implicit rollover counter.
    uint8_t expected[10], actual[10];
    memcpy(actual, pkt.data() + len, 10);
    put_be32(pkt.data() + len, packetRoc);
    if (!rx.tag(pkt.data(), len + 4, expected) || CRYPTO_memcmp(actual, expected, 10))
    {
        return false;
    }
    const uint64_t index = (uint64_t(packetRoc) << 16) | seq;
    if (!rx.crypt(be32(&pkt[8]), index, pkt.data() + hdr, len - hdr))
    {
        return false;
    }
    pkt.resize(len);
    if (!haveSeq || packetRoc > roc || (packetRoc == roc && seq > lastSeq))
    {
        haveSeq = true;
        roc = packetRoc;
        lastSeq = seq;
    }
    return true;
}

std::vector<uint8_t> SrtpConn::protect_rtcp(const std::vector<uint8_t>& rtcp, uint32_t ssrc, uint32_t index)
{
    std::vector<uint8_t> out = rtcp;
    if (out.size() < 8 || out.size() % 4)
    {
        return {};
    }
    if (!tx.crypt(ssrc, index & 0x7FFFFFFF, out.data() + 8, out.size() - 8))
    {
        return {};
    }
    uint8_t trailer[4];
    put_be32(trailer, 0x80000000u | (index & 0x7FFFFFFFu));
    out.insert(out.end(), trailer, trailer + 4);
    uint8_t tag[10];
    if (!tx.tag(out.data(), out.size(), tag))
    {
        return {};
    }
    out.insert(out.end(), tag, tag + 10);
    return out;
}

bool SrtpConn::unprotect_rtcp(std::vector<uint8_t>& pkt)
{
    if (pkt.size() < 22 || (pkt.size() - 10) % 4)
    {
        return false;
    }
    uint8_t tag[10];
    const size_t len = pkt.size() - 10;
    if (!rxRtcp.tag(pkt.data(), len, tag) || CRYPTO_memcmp(tag, pkt.data() + len, 10))
    {
        return false;
    }
    pkt.resize(len);
    uint32_t trailer = be32(&pkt[pkt.size() - 4]);
    uint32_t index = trailer & 0x7FFFFFFFu;
    if (haveRtcpIndex && index <= maxRtcpIndex)
    {
        return false; // replay
    }
    pkt.resize(pkt.size() - 4);
    if ((trailer & 0x80000000u) && !rxRtcp.crypt(be32(&pkt[4]), index, pkt.data() + 8, pkt.size() - 8))
    {
        return false;
    }
    haveRtcpIndex = true;
    maxRtcpIndex = index;
    return true;
}

std::vector<uint8_t> bn_modpow(const std::vector<uint8_t>& base, const std::vector<uint8_t>& exp,
                               const std::vector<uint8_t>& mod)
{
    if (base.empty() || exp.empty() || mod.empty() || !(mod.back() & 1) || base.size() > INT_MAX ||
        exp.size() > INT_MAX || mod.size() > INT_MAX)
    {
        return {};
    }
    std::vector<uint8_t> out(mod.size());
    BN_CTX* ctx = BN_CTX_new();
    if (!ctx)
    {
        return {};
    }
    BN_CTX_start(ctx);
    BIGNUM *b = BN_CTX_get(ctx), *e = BN_CTX_get(ctx), *m = BN_CTX_get(ctx), *r = BN_CTX_get(ctx);
    if (!r || !BN_bin2bn(base.data(), (int)base.size(), b) || !BN_bin2bn(exp.data(), (int)exp.size(), e) ||
        !BN_bin2bn(mod.data(), (int)mod.size(), m) || BN_cmp(b, m) >= 0 ||
        !BN_mod_exp_mont_consttime(r, b, e, m, ctx, nullptr) ||
        BN_bn2binpad(r, out.data(), (int)out.size()) != (int)out.size())
    {
        out.clear();
    }
    BN_CTX_end(ctx);
    BN_CTX_free(ctx);
    return out;
}

bool dh_client(const std::vector<uint8_t>& prime, uint16_t gen, const std::vector<uint8_t>& serverPub,
               const std::vector<uint8_t>& priv, std::vector<uint8_t>& clientPubOut, std::vector<uint8_t>& sharedOut)
{
    if (prime.size() < 2 || serverPub.size() != prime.size() || priv.empty())
    {
        return false;
    }
    std::vector<uint8_t> g = {(uint8_t)(gen >> 8), (uint8_t)gen};
    clientPubOut = bn_modpow(g, priv, prime);
    if (clientPubOut.size() != prime.size())
    {
        return false;
    }
    sharedOut = bn_modpow(serverPub, priv, prime);
    return sharedOut.size() == prime.size();
}

bool md5(const uint8_t* data, size_t len, uint8_t out[16])
{
    if (len > ULONG_MAX)
    {
        return false;
    }
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE h = nullptr;
    bool ok = false;
    if (NT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_MD5_ALGORITHM, nullptr, 0)) &&
        NT_SUCCESS(BCryptCreateHash(alg, &h, nullptr, 0, nullptr, 0, 0)) &&
        NT_SUCCESS(BCryptHashData(h, (PUCHAR)data, (ULONG)len, 0)) && NT_SUCCESS(BCryptFinishHash(h, out, 16, 0)))
    {
        ok = true;
    }
    if (h)
    {
        BCryptDestroyHash(h);
    }
    if (alg)
    {
        BCryptCloseAlgorithmProvider(alg, 0);
    }
    return ok;
}
