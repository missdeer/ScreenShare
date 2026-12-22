#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include "clipboard.h"
#include <zlib.h>
#include <algorithm>
#include <cstring>

static constexpr std::string_view utf8Type = "public.utf8-plain-text";

static std::string be32(uint32_t value) {
    value = htonl(value);
    return std::string(reinterpret_cast<const char*>(&value), sizeof value);
}

std::string clipboard_packet(std::wstring_view text, bool packed) {
    if (text.empty() || text.size() > maxClipboardText || text.find(L'\0') != text.npos) {
        return {};
    }
    std::wstring normalized;
    normalized.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] != L'\r' || i + 1 == text.size() || text[i + 1] != L'\n') {
            normalized += text[i];
        }
    }
    int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, normalized.data(), int(normalized.size()),
                                   nullptr, 0, nullptr, nullptr);
    if (!size || size > maxClipboardText) {
        return {};
    }
    std::string bytes(size, 0);
    if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, normalized.data(), int(normalized.size()),
                             bytes.data(), size, nullptr, nullptr)) {
        return {};
    }
    if (!packed) {
        return be32(0x06000000) + be32(size) + bytes;
    }

    // CopyPackedScrapData stores one flavor count per item, then UTI, flags, tag pairs and data.
    std::string scrap = be32(1) + be32(uint32_t(utf8Type.size())) + std::string(utf8Type) +
                        be32(0) + be32(0) + be32(size) + bytes;
    uLongf length = compressBound(uLong(scrap.size()));
    std::string packet(16 + length, 0);
    if (compress(reinterpret_cast<Bytef*>(packet.data() + 16), &length,
                 reinterpret_cast<const Bytef*>(scrap.data()), uLong(scrap.size())) != Z_OK) {
        return {};
    }
    packet.resize(16 + length);
    packet[0] = 0x1f;
    packet.replace(8, 8, be32(uint32_t(scrap.size())) + be32(length));
    return packet;
}

static std::wstring decode_utf8(std::string_view bytes) {
    if (bytes.empty() || bytes.size() > maxClipboardText) {
        return {};
    }
    std::wstring text(bytes.size(), 0);
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, bytes.data(), int(bytes.size()),
                                text.data(), int(text.size()));
    text.resize(n);
    return text;
}

static std::wstring unpack_text(std::string_view data) {
    auto read_word = [&](uint32_t& value) {
        if (data.size() < 4) {
            return false;
        }
        memcpy(&value, data.data(), 4);
        value = ntohl(value);
        data.remove_prefix(4);
        return true;
    };
    auto read_field = [&](std::string_view& field) {
        uint32_t size;
        if (!read_word(size) || size > data.size()) {
            return false;
        }
        field = data.substr(0, size);
        data.remove_prefix(size);
        return true;
    };
    std::wstring text;
    while (!data.empty()) {
        uint32_t count;
        if (!read_word(count)) {
            return {};
        }
        for (uint32_t i = 0; i < count; ++i) {
            std::string_view type, field;
            uint32_t flags, tags;
            if (!read_field(type) || !read_word(flags) || !read_word(tags)) {
                return {};
            }
            for (uint32_t j = 0; j < tags; ++j) {
                if (!read_field(field) || !read_field(field)) {
                    return {};
                }
            }
            if (!read_field(field)) {
                return {};
            }
            if (!text.empty() || field.empty()) {
                continue;
            }
            if (type == utf8Type) {
                text = decode_utf8(field);
            } else if ((type == "public.utf16-plain-text" || type == "public.utf16-external-plain-text") &&
                       field.size() % 2 == 0 && field.size() <= maxClipboardText * 2) {
                text.resize(field.size() / 2);
                memcpy(text.data(), field.data(), field.size());
                if (text.front() == 0xfffe) {
                    for (auto& ch : text) {
                        ch = _byteswap_ushort(ch);
                    }
                }
                if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), int(text.size()),
                                         nullptr, 0, nullptr, nullptr)) {
                    return {};
                }
            }
        }
    }
    return text;
}

std::wstring clipboard_text(std::string_view payload, uint32_t unpackedSize) {
    std::wstring text;
    if (unpackedSize) {
        if (unpackedSize > maxClipboardBlob || payload.size() > maxClipboardBlob) {
            return {};
        }
        std::string scrap(unpackedSize, 0);
        uLongf size = unpackedSize;
        uLong length = uLong(payload.size());
        if (uncompress2(reinterpret_cast<Bytef*>(scrap.data()), &size,
                        reinterpret_cast<const Bytef*>(payload.data()), &length) != Z_OK ||
            size != unpackedSize || length != payload.size()) {
            return {};
        }
        text = unpack_text(scrap);
    } else {
        text = decode_utf8(payload);
    }
    if (!text.empty() && text.back() == 0) {
        text.pop_back();
    }
    if (text.find(L'\0') != text.npos) {
        return {};
    }
    std::wstring result;
    size_t start = !text.empty() && text.front() == 0xfeff ? 1 : 0;
    for (size_t i = start; i < text.size(); ++i) {
        if (text[i] == L'\n' && (!i || text[i - 1] != L'\r')) {
            result += L'\r';
        }
        result += text[i];
    }
    return result;
}

// The window thread holds the clipboard open for these two operations.
std::wstring read_clipboard_text() {
    HANDLE data = GetClipboardData(CF_UNICODETEXT);
    if (!data) {
        return {};
    }
    size_t capacity = std::min<size_t>(GlobalSize(data) / sizeof(wchar_t), maxClipboardText + 1);
    auto p = static_cast<const wchar_t*>(GlobalLock(data));
    if (!p) {
        return {};
    }
    size_t n = wcsnlen(p, capacity);
    std::wstring text(p, n < capacity ? n : 0);
    GlobalUnlock(data);
    return text;
}

bool write_clipboard_text(const std::wstring& text) {
    size_t size = (text.size() + 1) * sizeof(wchar_t);
    HGLOBAL data = GlobalAlloc(GMEM_MOVEABLE, size);
    if (!data) {
        return false;
    }
    if (void* p = GlobalLock(data)) {
        memcpy(p, text.c_str(), size);
        GlobalUnlock(data);
        if (EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, data)) {
            return true;
        }
    }
    GlobalFree(data);
    return false;
}
