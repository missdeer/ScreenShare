#pragma once
#include <windows.h>
#include <cstdint>
#include <vector>

struct D3D11_VIEWPORT;

constexpr UINT WM_REMOTE_SIZE = WM_APP + 2;

struct CursorImage
{
    unsigned width, height, hotX, hotY;
    std::vector<uint32_t> pixels;
};

void queue_input(const uint8_t* bytes, size_t size);
bool update_cursor(HWND hwnd, CursorImage image);
bool handle_input(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, const D3D11_VIEWPORT& vp);
