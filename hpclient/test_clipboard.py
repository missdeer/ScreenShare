"""Run with python test_clipboard.py path/to/hpclient.exe on Windows with pywin32."""
import ctypes
import socket
import struct
import subprocess
import sys
import time
import zlib

import win32clipboard as clipboard
import win32gui
import win32process
import win32service
import win32event
import pywintypes

# A separate window station keeps test data off the interactive desktop's clipboard.
user = ctypes.windll.user32
station = win32service.CreateWindowStation(None, 0, 0x2000000, None)
station.SetProcessWindowStation()
name = ctypes.create_unicode_buffer(260)
if not user.GetUserObjectInformationW(ctypes.c_void_p(int(station)), 2, name, ctypes.sizeof(name), None):
    raise ctypes.WinError()
if not name.value.startswith("Service-"):
    raise RuntimeError("Need a noninteractive clipboard")
desktop = win32service.CreateDesktop("Default", 0, 0xf01ff, None)
desktop.SetThreadDesktop()
startup = win32process.STARTUPINFO()
startup.lpDesktop = name.value + "\\Default"
owner = win32gui.CreateWindow("Static", "clipboard test", 0, 0, 0, 0, 0, 0, 0, 0, None)


def copy_text(text):
    clipboard.OpenClipboard(owner)
    try:
        clipboard.EmptyClipboard()
        clipboard.SetClipboardText(text, 13)
    finally:
        clipboard.CloseClipboard()


def expect_text(expected):
    deadline = time.monotonic() + 3
    while time.monotonic() < deadline:
        win32gui.PumpWaitingMessages()  # EmptyClipboard notifies the previous owner synchronously.
        try:
            clipboard.OpenClipboard(owner)
        except pywintypes.error:
            time.sleep(.01)
            continue
        try:
            if clipboard.GetClipboardData(13) == expected:
                return
        finally:
            clipboard.CloseClipboard()
        time.sleep(.01)
    raise AssertionError("clipboard did not update")


def field(value):
    return struct.pack(">I", len(value)) + value


def packed(session, data):
    return struct.pack(">BxBxII", 31, 1, session, len(data)) + field(zlib.compress(data))


def test_clipboard(full, *options):
    copy_text("existing")
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.listen()
        listener.settimeout(5)
        cmd = subprocess.list2cmdline([sys.argv[1], *map(str, listener.getsockname()), *options])
        proc, thread, pid, _ = win32process.CreateProcess(None, cmd, None, None, False, 0, None, None, startup)
        try:
            with listener.accept()[0] as conn, conn.makefile("rb") as reader:
                hwnd = win32gui.FindWindow("HpClientWnd", None)
                if not hwnd or win32process.GetWindowThreadProcessId(hwnd)[1] != pid:
                    raise RuntimeError("Viewer did not start on the isolated desktop")
                conn.settimeout(5)
                conn.sendall(b"RFB 003.889\n\x01\x01")
                assert reader.read(13) == b"RFB 003.889\n\x01"
                conn.sendall(bytes(4))
                assert reader.read(1) == b"\x01"
                extra = bytes(18) + bytes([2, 16, 4, int(full)])
                conn.sendall(struct.pack(">HH16xI", 1024, 768, len(extra)) + extra)
                config_size = 96 if "--observe" in options else 100
                assert len(reader.read(config_size)) == config_size
                if "--clipboard" not in options or "--observe" in options:
                    copy_text("local only")
                    conn.sendall(struct.pack(">BxHHH", 20, 4, 1, 2) + b"\x03\0\0\0" + field(b"remote") + bytes(4))
                    assert reader.read(10)[:2] == b"\x03\x01"
                    time.sleep(.1)
                    expect_text("local only")
                    return
                assert reader.read(8) == b"\x15\0\0\1" + bytes(4)
                conn.sendall(struct.pack(">BxHHH", 20, 4, 1, 2))
                cmd, promises, session = struct.unpack(">BB2xI", reader.read(8))
                assert (cmd, promises) == (11, 0) and session
                text = "远程 📋\nline"
                scrap = (struct.pack(">I", 2) + field(b"public.png") + bytes(8) + field(b"ignored") +
                         field(b"public.utf16-plain-text") + struct.pack(">II", 0, 1) +
                         field(b"public.mime-type") + field(b"text/plain") + field(text.encode("utf-16")))
                conn.sendall(packed(session, scrap))
                expect_text(text.replace("\n", "\r\n"))
                seq = user.GetClipboardSequenceNumber()
                conn.sendall(packed(session % 0xffffffff + 1, scrap) + packed(0, scrap[:-1]))
                conn.sendall(bytes(4))  # Empty framebuffer update checks stream alignment and no echo.
                assert reader.read(10)[:2] == b"\x03\x01"
                time.sleep(.1)
                assert user.GetClipboardSequenceNumber() == seq
                conn.sendall(b"\x03\0\0\0" + field(b"plain\ntext"))
                expect_text("plain\r\ntext")
                local = "本地\r\n" + "x" * 70000
                copy_text(local)
                data = local.replace("\r\n", "\n").encode()
                if full:
                    expected = struct.pack(">I", 1) + field(b"public.utf8-plain-text") + bytes(8) + field(data)
                    assert reader.read(12) == struct.pack(">B7xI", 31, len(expected))
                    length, = struct.unpack(">I", reader.read(4))
                    assert zlib.decompress(reader.read(length)) == expected
                else:
                    assert reader.read(8 + len(data)) == b"\x06\0\0\0" + field(data)
        finally:
            win32process.TerminateProcess(proc, 0)
            win32event.WaitForSingleObject(proc, 5000)


if user.CountClipboardFormats():
    raise RuntimeError("Noninteractive clipboard is in use")
try:
    test_clipboard(True)
    test_clipboard(True, "--clipboard", "--observe")
    test_clipboard(True, "--clipboard")
    test_clipboard(False, "--clipboard")
finally:
    clipboard.OpenClipboard(owner)
    clipboard.EmptyClipboard()
    clipboard.CloseClipboard()
print("PASS clipboard loopback")
