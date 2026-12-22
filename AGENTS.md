# Repository Guidelines

## Project Structure

`hpclient/` contains the Windows C++17 client. Start in `main.cpp` for command-line options, session handling, and built-in tests. Session offers live in `offer.cpp`, cryptographic routines in `crypto.cpp`, HEVC packet assembly in `media.cpp`, and Direct3D 11 rendering in `renderer.cpp`.

Consult `re_out/HP_PROTOCOL.md` for protocol notes. Treat `frameworks/`, `Screen Sharing.app/`, and the packaged archive as reference material. Keep build outputs and local analysis databases out of patches.

## Build and Run

Use an x64 Visual Studio developer PowerShell with CMake 3.20+, Ninja, and vcpkg. Set `VCPKG_ROOT` to the vcpkg directory and install `ffmpeg`, `ffnvcodec`, and `openssl` for `x64-windows`. Run these commands from the repository root.

```powershell
cmake -S hpclient -B hpclient/cmake-msvc-build -G Ninja "-DCMAKE_TOOLCHAIN_FILE=$env:VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake"
cmake --build hpclient/cmake-msvc-build
.\hpclient\cmake-msvc-build\hpclient.exe --help
```

The first command configures the build. Repeat the second after source changes. The last prints connection options without opening a session.

## Coding Style

Use four spaces and same-line opening braces in C++. Use PascalCase for types such as `HevcDepacketizer` and snake_case for free functions and Python helpers. Match nearby member names. No formatter or linter configuration is present.

Regenerate `templates.h` with `gen_templates.py` and `dh_vector.h` with `gen_dhvec.py` when their inputs change. Review the generated diff.

## Testing

- Run `ctest --test-dir hpclient/cmake-msvc-build --output-on-failure` for the offline `selfcheck` test. Add focused regression cases to `run_selfcheck()` in `main.cpp`.
- For streaming changes, install Python’s `cryptography` package and run `python hpclient/test_avc.py hpclient/cmake-msvc-build/hpclient.exe` on a Windows desktop. This separate loopback test checks negotiation, decoding, and frame presentation. Name similar scripts `test_<feature>.py`.

No coverage threshold is configured.

## Commits and Pull Requests

This checkout has no Git history to establish a commit convention. Use short imperative subjects such as `Handle fragmented HEVC frames`. Describe the change, link relevant issues, and list tests run. For rendering changes, include the GPU model and a redacted screenshot when useful. Remove credentials and private session data from logs.
