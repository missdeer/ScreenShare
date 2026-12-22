"""Run with python test_avc.py path/to/hpclient.exe [--hwdec MODE] [--observe] [--no-display-config] [--busy] [--expect-fallback]."""
import ctypes
from ctypes import wintypes
import hmac
import plistlib
import socket
import struct
import subprocess
import sys
import time
import zlib
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes


def avc(body):
    # One framebuffer rectangle, encoding 1010.
    return struct.pack(">BB5HIH", 0, 0, 1, 0, 0, 0, 0, 1010, len(body)) + body


def send_frames(video, dest, master, resized=False):
    # Red x265 IDRs with new parameter sets after DesktopSize.
    if main420 and not resized:
        params = ["40010c01ffff01600000030090000003000003003f959809",
                  "42010101600000030090000003000003003fa00808040596566924caf016c080000003008000001e04",
                  "4401c172b42240"]
        data = bytes.fromhex(
            "af0a60fa36823ff5709f4760344f7cee29c295c11c7d4604e86897c000000300000300000644")
    elif main420:
        params = ["40010c01ffff01600000030090000003000003005d959809",
                  "42010101600000030090000003000003005da006420096596566924caf016c08000003000800000301e040",
                  "4401c172b42240"]
        data = bytes.fromhex(
            "af0a60fa36823ff5709f4760344f7cee29c295c11c7d4604e86894200000030000030000030000030000030000030000"
            "030000030000030000030000030000030000030000030000030000030000030000030000030000030000030000030000"
            "030000030000030000030000030000030000030000030000030000030000030000030000030000030000030000030000"
            "0300000300000300000300000300000494")
    elif resized:  # 800x600
        params = ["40010c01ffff0408000003009e0800000300005a959809",
                  "4201010408000003009e0800000300005a9000c84012cb2cacd24995e02d010000030001000003001908",
                  "4401c172860c4624"]
        data = bytes.fromhex(
            "af1d145f41ef7358c640f7cf80fff1cc1fca5e173395aebeb3586d78f04086498c0000030000030386a81796034c4e1a"
            "80000003000003000908930b93400000030000030000030026e08700000300000300000300000300b380000003000003"
            "000003000003003520000003000003000003000003031e00000300000300000300000f08000003000003000003000033"
            "6000000300000300000300006840000003000003000003000003000003000003000003000003000003000003000003000175")
    else:  # 256x256
        params = ["40010c01ffff0408000003009e0800000300003c959409",
                  "4201010408000003009e0800000300003c9001010080b2caca94985e02d0100000030010000003019080",
                  "4401c07318301890"]
        data = bytes.fromhex("ac74413951110e242bff8209f7e505a4aa77fca6b5600ebf94cf9488"
                             "115e31912913f0f40ae8151400534000000301150000059400001150")
    params = map(bytes.fromhex, params)
    ap = b"\x60\x01" + b"".join(struct.pack(">H", len(p)) + p for p in params)
    split = len(data) // 2
    fragments = [ap, b"\x62\x01\x94" + data[:split], b"\x62\x01\x54" + data[split:]]

    def crypt(key, iv, data):
        return Cipher(algorithms.AES(key), modes.CTR(iv.to_bytes(16, "big"))).encryptor().update(data)

    base = int.from_bytes(master[32:], "big") << 16
    key = crypt(master[:32], base, bytes(32))
    auth = crypt(master[:32], base ^ (1 << 64), bytes(20))
    salt = int.from_bytes(crypt(master[:32], base ^ (2 << 64), bytes(14)), "big") << 16
    start = 8 if resized else 0
    for frame in range(start, start + 8):
        for i, payload in enumerate(fragments):
            seq = frame * 3 + i
            header = struct.pack(">BBHIIHHI", 0x90, 228 if i == 2 else 100, seq,
                                 frame * 1500, 12345, 0xbede, 1, 0)
            packet = header + crypt(key, salt ^ (12345 << 64) ^ (seq << 16), payload)
            tag = hmac.digest(auth, packet + bytes(4), "sha1")[:10]
            video.sendto(packet + tag, dest)
        time.sleep(.02)


def check_display(reader, hwnd):
    rect = wintypes.RECT()
    assert ctypes.windll.user32.GetClientRect(hwnd, ctypes.byref(rect))
    w = min(3840, max(800, rect.right)) & ~1
    h = min(2160, max(600, rect.bottom)) & ~1
    header = struct.unpack(">BBHHHI", reader.read(12))
    assert header == (29, 0, 192, 1, 1, 0), header
    display = reader.read(156)
    assert struct.unpack_from(">H", display)[0] == 184
    flags, _, mm_w, mm_h, *layout = struct.unpack_from(">IIffIIHHIH", display, 122)
    assert flags == 1 and mm_w > 0 and mm_h > 0
    assert layout == [w, h, 0, 0, 7, 1]
    assert struct.unpack(">IIIIdI", reader.read(28)) == (w, h, w, h, 60., 0)
    return w, h


def test_fullscreen(user, hwnd, reader):
    class MonitorInfo(ctypes.Structure):
        _fields_ = [("size", wintypes.DWORD), ("screen", wintypes.RECT),
                    ("work", wintypes.RECT), ("flags", wintypes.DWORD)]

    def bounds():
        rect = wintypes.RECT()
        assert user.GetWindowRect(hwnd, ctypes.byref(rect))
        return bytes(rect)

    info = MonitorInfo(ctypes.sizeof(MonitorInfo))
    user.MonitorFromWindow.restype = wintypes.HANDLE
    monitor = wintypes.HANDLE(user.MonitorFromWindow(hwnd, 2))
    assert user.GetMonitorInfoW(monitor, ctypes.byref(info))
    original = bounds()
    visible = user.IsWindowVisible(hwnd)
    send = user.SendMessageW
    for expected in [bytes(info.screen), original]:
        send(hwnd, 0x104, 0x12, 1)  # Alt down
        send(hwnd, 0x104, 0x0d, 0x20000001)  # Alt+Enter
        send(hwnd, 0x104, 0x0d, 0x60000001)  # auto-repeat
        send(hwnd, 0x105, 0x0d, 0xe0000001)
        send(hwnd, 0x105, 0x12, 0xc0000001)
        assert bounds() == expected
        assert user.IsWindowVisible(hwnd) == visible
        if resize:
            check_display(reader, hwnd)


def find_viewer(pid):
    user = ctypes.windll.user32
    hwnd = 0
    process = wintypes.DWORD()
    while True:
        hwnd = user.FindWindowExW(0, hwnd, "HpClientWnd", None)
        assert hwnd
        user.GetWindowThreadProcessId(hwnd, ctypes.byref(process))
        if process.value == pid:
            return hwnd


def test_input(hwnd, conn, reader, observe):
    user = ctypes.windll.user32
    test_fullscreen(user, hwnd, reader)
    user.SendMessageW(hwnd, 0x0f, 0, 0)  # Refresh the hidden window's viewport after restoring.
    rect = wintypes.RECT()
    assert user.GetClientRect(hwnd, ctypes.byref(rect))
    x, y = rect.right // 2, rect.bottom // 2
    center = x | y << 16
    # The synthetic video is square, with black bars left and right.
    assert rect.right > rect.bottom
    px = (2 * x - rect.right + rect.bottom) * 1920 // (2 * rect.bottom)
    py = y * 1080 // rect.bottom
    pt = wintypes.POINT(x, y)
    assert user.ClientToScreen(hwnd, ctypes.byref(pt))
    send = user.SendMessageW
    send(hwnd, 0x200, 0, y << 16)  # ignore the left black bar
    send(hwnd, 0x201, 1, center)
    send(hwnd, 0x200, 1, 0xffff | (y << 16))
    send(hwnd, 0x202, 0, center)
    for _ in range(2):
        send(hwnd, 0x20a, 60 << 16, (pt.x & 0xffff) | pt.y << 16)
    send(hwnd, 0x100, 0x1b, 1)  # Esc
    send(hwnd, 0x101, 0x1b, 1)
    send(hwnd, 0x100, 0x11, 1)  # Ctrl, then loss of focus
    send(hwnd, 0x08, 0, 0)
    send(hwnd, 0x286, 0x4e2d, 1)  # WM_IME_CHAR
    send(hwnd, 0x104, 0x12, 1)  # Alt+Left still goes to the remote desktop
    send(hwnd, 0x104, 0x25, 0x20000001)
    send(hwnd, 0x105, 0x25, 0xe0000001)
    send(hwnd, 0x105, 0x12, 0xc0000001)
    if not observe:
        for mask, pos in [(1, px), (1, 0), (0, px), (8, px), (0, px)]:
            assert struct.unpack(">BBHH", reader.read(6)) == (5, mask, pos, py)
        for sym in [0xff1b, 0xffe3, 0x01004e2d]:
            for down in (1, 0):
                assert struct.unpack(">BB2xI", reader.read(8)) == (4, down, sym)
        for down, sym in [(1, 0xffe9), (1, 0xff51), (0, 0xff51), (0, 0xffe9)]:
            assert struct.unpack(">BB2xI", reader.read(8)) == (4, down, sym)
        # An odd-width masked cursor, then a hidden cursor.
        for w, h, data in [(3, 2, b"\xff" * 24 + b"\xa0\x40"), (0, 0, b"")]:
            conn.sendall(struct.pack(">BxHHHHHi", 0, 1, int(w > 0), 0, w, h, -239) + data)
            assert reader.read(10) == struct.pack(">BB4xHH", 3, 1, 1920, 1080)
    # Earlier requests were ignored. Accept only the final size of a resize burst.
    outer = wintypes.RECT()
    assert user.GetWindowRect(hwnd, ctypes.byref(outer))
    border_w = outer.right - outer.left - rect.right
    border_h = outer.bottom - outer.top - rect.bottom
    for width in (1080, 1001, 800):
        assert user.SetWindowPos(hwnd, 0, 0, 0, width + border_w, 600 + border_h, 0x16)
    w, h = 800, 600
    if resize:
        assert check_display(reader, hwnd) == (w, h)
    if not observe:
        # Keep a drag active across the acknowledgement, while video is still square.
        send(hwnd, 0x0f, 0, 0)
        send(hwnd, 0x201, 1, 400 | 300 << 16)
        assert struct.unpack(">BBHH", reader.read(6)) == (5, 1, 960, 540)
    conn.sendall(struct.pack(">BxH4xHHi", 0, 1, w, h, -223))
    assert reader.read(10) == struct.pack(">BB4xHH", 3, 1, w, h)
    if not observe:
        assert user.PostMessageW(hwnd, 0x1f, 0, 0)  # WM_CANCELMODE after WM_REMOTE_SIZE
        assert struct.unpack(">BBHH", reader.read(6)) == (5, 0, 400, 300)


observe = "--observe" in sys.argv
ctypes.windll.user32.SetProcessDpiAwarenessContext(ctypes.c_void_p(-4))  # per-monitor v2
supported = "--no-display-config" not in sys.argv
resize = supported and not observe
with socket.socket() as listener, socket.socket(type=socket.SOCK_DGRAM) as video:
    for sock in (listener, video):
        # Separate loopback addresses let both endpoints bind the same UDP port.
        sock.bind(("127.0.0.2", 0))
        sock.settimeout(5)
    listener.listen()
    startup = subprocess.STARTUPINFO()
    startup.dwFlags = subprocess.STARTF_USESHOWWINDOW
    args = [arg for arg in sys.argv[2:] if arg not in ("--no-display-config", "--busy", "--expect-fallback")]
    mode = args[args.index("--hwdec") + 1].lower() if "--hwdec" in args else "auto"
    main420 = mode in ("d3d11va", "d3d12va", "dxva2", "amf")
    expect_fallback = "--expect-fallback" in sys.argv
    assert not expect_fallback or main420
    proc = subprocess.Popen([sys.argv[1], *map(str, listener.getsockname()), "--verbose", *args],
                            startupinfo=startup, stderr=subprocess.PIPE)
    log = b""
    try:
        with listener.accept()[0] as conn, conn.makefile("rb") as reader:
            conn.settimeout(5)
            conn.sendall(b"RFB 003.889\n\x01\x01")
            assert reader.read(13) == b"RFB 003.889\n\x01"
            conn.sendall(bytes(4))
            assert reader.read(1) == b"\x01"
            hwnd = find_viewer(proc.pid)
            user = ctypes.windll.user32
            user.GetWindowDpiAwarenessContext.restype = wintypes.HANDLE
            context = wintypes.HANDLE(user.GetWindowDpiAwarenessContext(hwnd))
            assert user.AreDpiAwarenessContextsEqual(context, ctypes.c_void_p(-4))
            extra = struct.pack(">HI3xB12x", 0, 0x30, 0x0c) if supported else b""
            pixel_format = (16, 16, 0, 1, 31, 63, 31, 11, 5, 0) if observe else (32, 24, 0, 1, 255, 255, 255, 16, 8, 0)
            conn.sendall(struct.pack(">HHBBBBHHHBBB3xI", 1920, 1080, *pixel_format, len(extra)) + extra)
            assert reader.read(66)[0] == 0x21
            assert reader.read(4) == struct.pack(">BxH", 10, 2 if observe else 1)
            if resize:
                check_display(reader, hwnd)
            encodings = [1010, 0, -223] + ([] if observe else [-239])
            assert reader.read(4) == struct.pack(">BxH", 2, len(encodings))
            assert [struct.unpack(">i", reader.read(4))[0] for _ in encodings] == encodings
            assert reader.read(10) == struct.pack(">BB4xHH", 3, 0, 1920, 1080)

            if "--busy" in sys.argv:
                conn.sendall(avc(struct.pack(">HHIII", 3, 1, 0, 1, 1)))
                assert reader.read(1) == b""
                title = ctypes.create_unicode_buffer(256)
                deadline = time.monotonic() + 3
                while time.monotonic() < deadline:
                    ctypes.windll.user32.GetWindowTextW(hwnd, title, len(title))
                    if "High Performance session already active" in title.value:
                        break
                    time.sleep(.02)
                else:
                    raise AssertionError(title.value)
                ctypes.windll.user32.SendMessageW(hwnd, 0x10, 0, 0)
                assert proc.wait(timeout=5) == 0
                log = proc.stderr.read()
                assert b"type=1 subCode=1" in log and b"Disconnect" in log
                sys.exit(0)

            # Discard unsupported or disabled clipboard messages without losing alignment.
            conn.sendall(struct.pack(">BxHH3H", 1, 0, 1, 0, 0, 0))
            conn.sendall(struct.pack(">B3xI", 3, 65537) + bytes(65537))
            conn.sendall(struct.pack(">B7xII", 31, 0x6400000, 3) + b"bad")
            conn.sendall(struct.pack(">BxH4xHHi", 0, 1, 3, 2, 0) + bytes(6 * (pixel_format[0] // 8)))
            assert reader.read(10) == struct.pack(">BB4xHH", 3, 1, 1920, 1080)

            config = struct.pack(">HHIHIHIHI10x", 1, 1, 0, 5001, 1, video.getsockname()[1], 1, 0, 0)
            state = struct.pack(">BxHHH2x", 20, 6, 1, 4)
            conn.sendall(avc(config) + state)
            msg, size = struct.unpack(">BxH", reader.read(4))
            assert msg == 0x1C
            offer = reader.read(size)
            audio_len, video_len = struct.unpack_from(">HH", offer, 6)
            assert size == 0xDC - 4 + audio_len + video_len
            assert offer.startswith(b"bplist00", 0x80 - 4)
            video_offer = plistlib.loads(offer[-video_len:])
            raw = zlib.decompress(video_offer["avcMediaStreamNegotiatorMediaBlob"])
            assert raw[255:258] == bytes([0x40, 0xf7 if main420 else 0xff, 1])
            assert reader.read(10) == struct.pack(">BB4xHH", 3, 1, 1920, 1080)

            # A size change during negotiation must be picked up when streaming starts.
            assert user.SetWindowPos(hwnd, 0, 0, 0, 1121, 721, 0x16)
            answer = struct.pack(">HHIHHH4x", 2, 1, 1, 3, 2, 0) + b"abcde"
            conn.sendall(avc(answer))
            assert reader.read(10) == struct.pack(">BB4xHH", 3, 1, 1920, 1080)
            if resize:
                check_display(reader, hwnd)
            rr, source = video.recvfrom(64)
            assert len(rr) == 22 and rr[:4] == b"\x80\xc9\x00\x01"
            destination = (conn.getpeername()[0], video.getsockname()[1])
            assert source == destination, (source, destination)
            video_start = size - video_len
            master = offer[video_start-46:video_start]
            send_frames(video, destination, master)
            deadline = time.monotonic() + 5
            while time.monotonic() < deadline:
                line = proc.stderr.readline()
                log += line
                if not line or b"first frame presented" in line:
                    break
            if main420:
                if mode == "amf" and b"does not include hevc_amf" not in log:
                    assert b"AMF input 256x256" in log
                if expect_fallback:
                    assert b"falling back to software" in log
                    assert b"first frame 256x256 yuvj420p (software)" in log
                else:
                    assert f"first frame 256x256 nv12 ({mode})".encode() in log
            elif mode == "qsv" or b"(QSV)" in log:
                assert mode in ("auto", "qsv")
                assert b"first frame 256x256 ayuv (QSV)" in log
            else:
                assert b"first frame 256x256 yuv444p" in log
            if mode == "nvdec":
                assert b"(NVDEC)" in log
            if mode == "software":
                assert b"(software)" in log
            if b"(NVDEC)" in log:
                assert b"CUDA -> D3D11 GPU copy active (3 planes)" in log
            assert b"[d3d11] first frame presented" in log
            assert b"first RTP: ssrc=00003039 pt=100" in log
            test_input(hwnd, conn, reader, observe)
            send_frames(video, destination, master, resized=True)
            # Leave the decoder idle for longer than its queue timeout.
            time.sleep(.5)
            assert proc.poll() is None
            if not observe:
                # This point was in the left black bar until the 800x600 frame was presented.
                ctypes.windll.user32.SendMessageW(hwnd, 0x200, 0, 50 | 120 << 16)
                assert struct.unpack(">BBHH", reader.read(6)) == (5, 0, 50, 120)
            ctypes.windll.user32.SendMessageW(hwnd, 0x100, 0x25, 1)  # Left
            ctypes.windll.user32.SendMessageW(hwnd, 0x10, 0, 0)  # WM_CLOSE
            if not observe:
                for down in (1, 0):
                    assert struct.unpack(">BB2xI", reader.read(8)) == (4, down, 0xff51)
            assert proc.wait(timeout=5) == 0
    finally:
        if proc.poll() is None:
            proc.terminate()
        log += proc.communicate()[1]
        print(log.decode("utf-8", "replace").strip())
    assert b"state change 4" in log and b"audioAnswer=3 video1Answer=2" in log
    assert b"HEVC input error" not in log and b"HEVC output error" not in log
    if mode == "qsv" or (main420 and not expect_fallback):
        assert b"falling back" not in log
    if not observe:
        assert b"cursor 3x2 hotspot 1,0" in log and b"cursor 0x0" in log
