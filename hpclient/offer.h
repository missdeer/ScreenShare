// AVCMediaStreamNegotiator-compatible offer blobs: template protobuf + stored zlib + bplist.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

// zlib stream using only stored (uncompressed) deflate blocks.
std::vector<uint8_t> zlib_store(const std::vector<uint8_t>& data);

// Builds the binary plist offer blob for the given negotiator mode (7 video, 8 audio).
// ssrc must be at least 2^28 so the varint is always 5 bytes (template layout).
std::vector<uint8_t> build_offer_blob(int mode, bool hdr, uint32_t ssrc, const std::string& callId, uint64_t ntp64,
                                      bool request420 = false);
std::string uuid_upper();
std::string uuid_upper_from(const uint8_t b[16]);

// Self-check helpers (used by --selfcheck)
std::vector<uint8_t> inflate_stored(const std::vector<uint8_t>& z, bool* ok);
std::vector<uint8_t> template_raw(int mode, bool hdr);
