# ScreenShare

`hpclient` is a Windows x64 client for the **High Performance** mode of Apple
Screen Sharing. It lets you view and control a Mac from a Windows desktop.
It uses RFB over TCP for session setup and input, receives HEVC video over
SRTP/UDP, and renders it with Direct3D 11. The client supports NVIDIA NVDEC,
Intel Quick Sync Video through oneVPL, D3D11VA, D3D12VA, DXVA2, AMD AMF,
and FFmpeg software decoding.

The client supports one video stream and optional plain-text clipboard sharing.
Audio playback is currently unavailable.

## Build on Windows

The [Build hpclient workflow](.github/workflows/build-hpclient.yml) builds and
tests a Windows x64 Release on pushes, pull requests, and manual runs.
Download `hpclient-windows-x64` from a successful run and extract the archive
before launching `hpclient.exe`. Keep the DLLs beside the executable.

### Build locally

Use an x64 Visual Studio Developer PowerShell with the C++17 toolchain,
Windows SDK, CMake 3.20 or newer, Ninja, and vcpkg. Set `VCPKG_ROOT` to your
vcpkg directory and run these commands from the repository root.

```powershell
& "$env:VCPKG_ROOT\vcpkg.exe" install 'ffmpeg[core,avcodec,nvcodec,amf]:x64-windows' ffnvcodec:x64-windows openssl:x64-windows zlib:x64-windows
cmake -S hpclient -B hpclient/cmake-msvc-build -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
cmake --build hpclient/cmake-msvc-build
.\hpclient\cmake-msvc-build\hpclient.exe --help
```

CMake looks for the standalone [Intel VPL headers](https://github.com/intel/libvpl/releases/tag/v2.17.0)
under `%VPL_ROOT%\include` or `%LOCALAPPDATA%\Intel\libvpl-2.17.0\api`.
For an offline build, set `-DVPL_INCLUDE_DIR=<path-to-api>` to the directory
containing `vpl/mfxdispatcher.h`. If the headers are missing, CMake downloads
the checksum-pinned Intel 2.17.0 archive and uses only its headers.

## Connect to a Mac

Enable Screen Sharing on a Mac that supports High Performance sessions and
allow access for your macOS account. The client needs TCP port `5900` by
default and the UDP video port negotiated during session setup.

Replace `mac.local` and `alice` with the Mac's hostname or IP address and
your account name. This example starts in view-only mode.

```powershell
$credential = Get-Credential -UserName 'alice' -Message 'Mac login'
.\hpclient\cmake-msvc-build\hpclient.exe mac.local -u $credential.UserName -p $credential.GetNetworkCredential().Password --observe
```

The prompt keeps the password out of shell history. The client still receives
it as a command-line argument, which can be visible to local process tools.

- Remove `--observe` to control the Mac. If the Mac supports dynamic resolution,
  the client requests a virtual display matching the window's content area in
  physical pixels. It updates the request 200 ms after resizing stops, including
  when entering or leaving fullscreen. Dimensions are rounded down to even
  values within 800×600 to 3840×2160. In view-only mode or when the Mac
  lacks support, the client scales the video locally.
- Add `--clipboard` in control mode to share newly copied plain text in both
  directions on supported Macs. Sharing is off by default and disabled in
  `--observe` mode. Text copied in other Windows apps can reach the Mac even
  while the viewer is in the background. Clipboard messages travel over the
  unencrypted control connection. Use this only on a trusted network.
- For a custom TCP port, put it immediately after the host, as in `mac.local 5901`.
- Add [`--hwdec MODE`](#choose-a-video-decoder) to select a video decoder.
- Press **Alt+Enter** to toggle fullscreen and **Alt+F4** to close the viewer.
  In control mode, **Esc** goes to the Mac.
- Add `--verbose` for diagnostics. If you see `[avc] server error: type=1 subCode=1`,
  disconnect the existing High Performance session before reconnecting.
  [Apple allows one active High Performance session per Mac](https://support.apple.com/guide/mac-help/mchl1883115d/mac).
- If the `[media]` log shows a UDP port but video never appears, check whether
  the firewall allows traffic on that port.

### Choose a video decoder

If your GPU supports HEVC Main but cannot decode 4:4:4, try `--hwdec d3d11va`.
This example uses the credentials from the connection example above.

```powershell
.\hpclient\cmake-msvc-build\hpclient.exe mac.local -u $credential.UserName -p $credential.GetNetworkCredential().Password --observe --hwdec d3d11va
```

| Option | Decoder | SDR video request |
| --- | --- | --- |
| `--hwdec auto` (default) | Try NVIDIA NVDEC first, then Intel QSV if CUDA is unavailable | 4:4:4 |
| `--hwdec nvdec` | NVIDIA NVDEC via CUDA | 4:4:4 |
| `--hwdec qsv` | Intel Quick Sync Video via oneVPL | 4:4:4 |
| `--hwdec software` | FFmpeg on the CPU | 4:4:4 |
| `--hwdec d3d11va` | Direct3D 11 Video Acceleration | 4:2:0 |
| `--hwdec d3d12va` | Direct3D 12 Video Acceleration | 4:2:0 |
| `--hwdec dxva2` | DirectX Video Acceleration 2 | 4:2:0 |
| `--hwdec amf` | AMD Advanced Media Framework | 4:2:0 |

The four 4:2:0 modes request HEVC Main automatically on SDR connections.
They transfer decoded frames through system memory for D3D11 presentation.
Small colored text can look softer than with 4:4:4. All modes keep the
original HDR offer.

- QSV needs an Intel GPU with a compatible oneVPL 2.x driver and
  `libvpl.dll` in Windows System32. It renders 8-bit 4:4:4 frames directly
  from AYUV textures on the GPU.
- AMF needs a compatible AMD driver and an FFmpeg build with `hevc_amf`.

If hardware decoding fails, the client switches to software and keeps the
negotiated stream. Check the decoder name in parentheses in the first-frame
log, for example `[dec] first frame 1920x1080 nv12 (d3d11va)`.

## Test

Run the offline self-check without connecting to a Mac.

```powershell
ctest --test-dir hpclient/cmake-msvc-build --output-on-failure
```

It checks cryptographic test vectors, SRTP/SRTCP packet handling, session
offers, clipboard encoding, and HEVC packet reassembly. It does not exercise
the live display.

On a Windows desktop with Python and `cryptography`, test playback and a
resolution change with HEVC. The test checks the offer and sends a 4:2:0
or 4:4:4 stream to match. An explicit mode checks that the selected decoder
was used. Omit `--hwdec` to test auto.

```powershell
python hpclient/test_avc.py hpclient/cmake-msvc-build/hpclient.exe --hwdec qsv
python hpclient/test_avc.py hpclient/cmake-msvc-build/hpclient.exe --hwdec d3d11va
```

On a machine without the AMD runtime, use the test script's
`--expect-fallback` flag to verify that software decoding takes over.

```powershell
python hpclient/test_avc.py hpclient/cmake-msvc-build/hpclient.exe --hwdec amf --expect-fallback
```

With Python and `pywin32` installed, run the clipboard loopback test on Windows.
It uses a noninteractive window station with a separate clipboard.

```powershell
python hpclient/test_clipboard.py hpclient/cmake-msvc-build/hpclient.exe
```

## License

[MIT + NO CLAUDE License (MITNC-1.0)](LICENSE) grants MIT-style permissions
subject to the exclusions for Anthropic and related parties in Section 2.
