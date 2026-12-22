#pragma once
#include <windows.h>
#include <cstdint>
#include <string>
#include <string_view>

constexpr uint32_t maxClipboardText = 1 << 20;
constexpr uint32_t maxClipboardBlob = 0x63fffff;

std::string clipboard_packet(std::wstring_view text, bool packed);
std::wstring clipboard_text(std::string_view payload, uint32_t unpackedSize = 0);
std::wstring read_clipboard_text();
bool write_clipboard_text(const std::wstring& text);
