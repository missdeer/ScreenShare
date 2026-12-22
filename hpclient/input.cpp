#include "input.h"
#include <windowsx.h>
#include <d3d11.h>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <utility>

static constexpr UINT WM_REMOTE_CURSOR = WM_APP + 3;
static std::mutex cursorMutex;
static CursorImage pendingCursor{};

bool update_cursor(HWND hwnd, CursorImage image)
{
    {
        std::lock_guard<std::mutex> lock(cursorMutex);
        pendingCursor = std::move(image);
    }
    return SendMessageW(hwnd, WM_REMOTE_CURSOR, 0, 0) != 0;
}

// All state below belongs to the window thread.
static int fbW, fbH;
static HCURSOR remoteCursor;
static bool cursorReceived;
static uint32_t pressed[512];
static UINT pendingAlt;
static uint8_t buttons;
static int mouseX, mouseY, wheelX, wheelY;

static HCURSOR make_cursor(const CursorImage& image)
{
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    info.bmiHeader.biWidth = image.width;
    info.bmiHeader.biHeight = -int(image.height);
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    void* pixels = nullptr;
    HBITMAP color = CreateDIBSection(nullptr, &info, DIB_RGB_COLORS, &pixels, nullptr, 0);
    if (!color)
    {
        return nullptr;
    }
    memcpy(pixels, image.pixels.data(), image.pixels.size() * sizeof(uint32_t));
    const size_t stride = ((size_t(image.width) + 15) / 16) * 2;
    std::vector<uint8_t> mask(stride * image.height, 0);
    HBITMAP mono = CreateBitmap(image.width, image.height, 1, 1, mask.data());
    ICONINFO icon{FALSE, image.hotX, image.hotY, mono, color};
    HCURSOR cursor = mono ? CreateIconIndirect(&icon) : nullptr;
    if (mono)
    {
        DeleteObject(mono);
    }
    DeleteObject(color);
    return cursor;
}

static bool inside(POINT p, const D3D11_VIEWPORT& vp)
{
    return p.x >= vp.TopLeftX && p.x < vp.TopLeftX + vp.Width && p.y >= vp.TopLeftY && p.y < vp.TopLeftY + vp.Height;
}

static void send_pointer(uint8_t mask)
{
    uint8_t packet[] = {5, mask, uint8_t(mouseX >> 8), uint8_t(mouseX), uint8_t(mouseY >> 8), uint8_t(mouseY)};
    queue_input(packet, sizeof packet);
}

static void release_mouse(HWND hwnd)
{
    if (buttons)
    {
        buttons = 0;
        send_pointer(0);
    }
    if (GetCapture() == hwnd)
    {
        ReleaseCapture();
    }
}

static void mouse_event_at(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, const D3D11_VIEWPORT& vp)
{
    POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
    bool wheel = msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL;
    if (wheel && !ScreenToClient(hwnd, &pt))
    {
        return;
    }
    if (!buttons && !inside(pt, vp))
    {
        return;
    }
    mouseX = int(std::clamp((pt.x - vp.TopLeftX) * fbW / vp.Width, 0.f, float(fbW - 1)));
    mouseY = int(std::clamp((pt.y - vp.TopLeftY) * fbH / vp.Height, 0.f, float(fbH - 1)));
    if (wheel)
    {
        bool vertical = msg == WM_MOUSEWHEEL;
        int& delta = vertical ? wheelY : wheelX;
        delta += GET_WHEEL_DELTA_WPARAM(wp);
        while (abs(delta) >= WHEEL_DELTA)
        {
            int bit = vertical ? (delta > 0 ? 8 : 16) : (delta > 0 ? 64 : 32);
            send_pointer(buttons | bit);
            send_pointer(buttons);
            delta += delta > 0 ? -WHEEL_DELTA : WHEEL_DELTA;
        }
        return;
    }
    switch (msg)
    {
    case WM_LBUTTONDOWN:
        buttons |= 1;
        break;
    case WM_MBUTTONDOWN:
        buttons |= 2;
        break;
    case WM_RBUTTONDOWN:
        buttons |= 4;
        break;
    case WM_LBUTTONUP:
        buttons &= ~1;
        break;
    case WM_MBUTTONUP:
        buttons &= ~2;
        break;
    case WM_RBUTTONUP:
        buttons &= ~4;
        break;
    }
    if (buttons && GetCapture() != hwnd)
    {
        SetCapture(hwnd);
    }
    send_pointer(buttons);
    if (!buttons && GetCapture() == hwnd)
    {
        ReleaseCapture();
    }
}

static uint32_t keysym(UINT vk, UINT scan, bool extended)
{
    if (vk >= VK_F1 && vk <= VK_F24)
    {
        return 0xffbe + (vk - VK_F1);
    }
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9)
    {
        return 0xffb0 + (vk - VK_NUMPAD0);
    }
    switch (vk)
    {
    case VK_BACK:
        return 0xff08;
    case VK_TAB:
        return 0xff09;
    case VK_RETURN:
        return extended ? 0xff8d : 0xff0d;
    case VK_PAUSE:
        return 0xff13;
    case VK_SCROLL:
        return 0xff14;
    case VK_ESCAPE:
        return 0xff1b;
    case VK_HOME:
        return 0xff50;
    case VK_LEFT:
        return 0xff51;
    case VK_UP:
        return 0xff52;
    case VK_RIGHT:
        return 0xff53;
    case VK_DOWN:
        return 0xff54;
    case VK_PRIOR:
        return 0xff55;
    case VK_NEXT:
        return 0xff56;
    case VK_END:
        return 0xff57;
    case VK_INSERT:
        return 0xff63;
    case VK_DELETE:
        return 0xffff;
    case VK_NUMLOCK:
        return 0xff7f;
    case VK_SHIFT:
        return scan == 0x36 ? 0xffe2 : 0xffe1;
    case VK_CONTROL:
        return extended ? 0xffe4 : 0xffe3;
    case VK_CAPITAL:
        return 0xffe5;
    case VK_MENU:
        return extended ? 0xffea : 0xffe9;
    case VK_LWIN:
        return 0xffeb;
    case VK_RWIN:
        return 0xffec;
    case VK_PROCESSKEY:
        return 0;
    }
    // Ctrl+C needs the keysym for 'c', not the control character ETX.
    BYTE state[256]{};
    GetKeyboardState(state);
    state[VK_CONTROL] = state[VK_LCONTROL] = state[VK_RCONTROL] = 0;
    state[VK_MENU] = state[VK_LMENU] = state[VK_RMENU] = 0;
    WCHAR text[4];
    if (ToUnicode(vk, scan, state, text, 4, 4) != 1 || text[0] < 32)
    {
        return 0;
    }
    return text[0] < 256 ? text[0] : 0x01000000 | text[0];
}

static void send_key(uint32_t symbol, bool down)
{
    uint8_t packet[] = {
        4, uint8_t(down), 0, 0, uint8_t(symbol >> 24), uint8_t(symbol >> 16), uint8_t(symbol >> 8), uint8_t(symbol)};
    queue_input(packet, sizeof packet);
}

static void toggle_fullscreen(HWND hwnd)
{
    static WINDOWPLACEMENT saved{sizeof(WINDOWPLACEMENT)};
    LONG style = GetWindowLongW(hwnd, GWL_STYLE);
    constexpr UINT flags = SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_NOACTIVATE;
    if (style & WS_OVERLAPPEDWINDOW)
    {
        MONITORINFO monitor{sizeof(MONITORINFO)};
        if (!GetWindowPlacement(hwnd, &saved) ||
            !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &monitor))
        {
            return;
        }
        const RECT& r = monitor.rcMonitor;
        SetWindowLongW(hwnd, GWL_STYLE, style & ~WS_OVERLAPPEDWINDOW);
        SetWindowPos(hwnd, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top, flags);
    }
    else
    {
        SetWindowLongW(hwnd, GWL_STYLE, style | WS_OVERLAPPEDWINDOW);
        if (!IsWindowVisible(hwnd))
        {
            saved.showCmd = SW_HIDE;
        }
        SetWindowPlacement(hwnd, &saved);
        SetWindowPos(hwnd, nullptr, 0, 0, 0, 0, flags | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER);
    }
    UpdateWindow(hwnd);
}

static void flush_alt()
{
    if (!pendingAlt)
    {
        return;
    }
    pressed[pendingAlt] = keysym(VK_MENU, 0, pendingAlt >= 256);
    send_key(pressed[pendingAlt], true);
    pendingAlt = 0;
}

bool handle_input(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, const D3D11_VIEWPORT& vp)
{
    if (msg == WM_SYSKEYDOWN && wp == VK_RETURN && (lp & (1L << 29)))
    {
        pendingAlt = 0;
        if (!(lp & (1L << 30)))
        {
            toggle_fullscreen(hwnd);
        }
        return true;
    }
    if (msg == WM_SYSCHAR && wp == '\r')
    {
        return true;
    }
    switch (msg)
    {
    case WM_REMOTE_SIZE:
        // Capture can end before the next mouse event supplies fresh coordinates.
        if (buttons && fbW && fbH && wp && lp)
        {
            mouseX = int(int64_t(mouseX) * int(wp) / fbW);
            mouseY = int(int64_t(mouseY) * int(lp) / fbH);
        }
        fbW = int(wp);
        fbH = int(lp);
        if (!fbW || !fbH)
        {
            cursorReceived = false;
            if (remoteCursor)
            {
                DestroyIcon(remoteCursor);
            }
            remoteCursor = nullptr;
        }
        return true;
    case WM_REMOTE_CURSOR:
    {
        CursorImage image;
        {
            std::lock_guard<std::mutex> lock(cursorMutex);
            image = std::move(pendingCursor);
        }
        HCURSOR next = image.pixels.empty() ? nullptr : make_cursor(image);
        if (!next && !image.pixels.empty())
        {
            return false;
        }
        POINT pt;
        if (GetCursorPos(&pt) && WindowFromPoint(pt) == hwnd && ScreenToClient(hwnd, &pt) && inside(pt, vp))
        {
            SetCursor(next);
        }
        if (remoteCursor)
        {
            DestroyIcon(remoteCursor);
        }
        remoteCursor = next;
        cursorReceived = true;
        return true;
    }
    case WM_SETCURSOR:
    {
        POINT pt;
        if (cursorReceived && LOWORD(lp) == HTCLIENT && GetCursorPos(&pt) && ScreenToClient(hwnd, &pt) &&
            inside(pt, vp))
        {
            SetCursor(remoteCursor);
            return true;
        }
        return false;
    }
    case WM_DESTROY:
        if (remoteCursor)
        {
            DestroyIcon(remoteCursor);
        }
        remoteCursor = nullptr;
        [[fallthrough]];
    case WM_KILLFOCUS:
    case WM_CANCELMODE:
        pendingAlt = 0;
        for (auto& symbol : pressed)
        {
            if (symbol)
            {
                send_key(symbol, false);
            }
            symbol = 0;
        }
        wheelX = wheelY = 0;
        [[fallthrough]];
    case WM_CAPTURECHANGED:
        release_mouse(hwnd);
        return false;
    }
    if (!fbW || !fbH || !vp.Width || !vp.Height)
    {
        return false;
    }
    switch (msg)
    {
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        if (msg != WM_MOUSEMOVE || buttons)
        {
            flush_alt();
        }
        mouse_event_at(hwnd, msg, wp, lp, vp);
        return true;
    case WM_SYSKEYDOWN:
    case WM_SYSKEYUP:
        if (wp == VK_F4 && (lp & (1L << 29)))
        {
            return false;
        }
        [[fallthrough]];
    case WM_KEYDOWN:
    case WM_KEYUP:
    {
        if (wp > 255)
        {
            return false;
        }
        bool down = msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN;
        UINT scan = (lp >> 16) & 255;
        bool extended = (lp & (1L << 24)) != 0;
        // Keep the original symbol even when Shift is released before the character.
        UINT index = UINT(wp) + ((extended || (wp == VK_SHIFT && scan == 0x36)) ? 256 : 0);
        // Defer Alt until we know whether it belongs to the local fullscreen shortcut.
        if (down && wp == VK_MENU)
        {
            if (lp & (1L << 30))
            {
                return true;
            }
            flush_alt();
            pendingAlt = index;
            return true;
        }
        flush_alt();
        auto& symbol = pressed[index];
        if (down && !symbol)
        {
            symbol = keysym(UINT(wp), scan, extended);
        }
        if (symbol)
        {
            send_key(symbol, down);
        }
        if (!down)
        {
            symbol = 0;
        }
        return true;
    }
    case WM_IME_CHAR:
    {
        uint32_t symbol = wp < 256 ? uint32_t(wp) : 0x01000000 | uint32_t(wp);
        send_key(symbol, true);
        send_key(symbol, false);
        return true;
    }
    case WM_CHAR:
    case WM_SYSCHAR:
        return true;
    }
    return false;
}
