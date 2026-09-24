# Native WebSocket Wrapper for C#

This is a C# wrapper around a basic native WebSocket library. The primary use is for connecting to TLS 1.1+ services in cases where you are limited to older versions of .NET which do not support newer TLS versions (such as mods for older Unity games).

## Building

x86 static, from the repo root, with vcpkg's own cmake (the manifest pulls the dependencies):

    cmake -S . -B build -G "Visual Studio 17 2022" -A Win32 -DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake -DVCPKG_TARGET_TRIPLET=x86-windows-static -DVCPKG_OVERLAY_PORTS=<repo>/vcpkg-overlays -DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded
    cmake --build build --config Release

The static triplet's libraries use the static CRT, so the dll must too (the last flag), or the link fails
with LNK2038 RuntimeLibrary mismatches.

Every export taking a string has a `*_w` twin taking UTF-16 (C#'s `LPWStr`): text is sent as UTF-8 and
paths (the CA bundle, a download's target) reach the file system without passing through the ANSI code
page. The narrow exports are unchanged.

Two pieces are load-bearing: `vcpkg-overlays/ixwebsocket` patches ixwebsocket to stop freeing mbedtls's
process-wide PSA core on every socket close, and `vcpkg.json` builds mbedtls with its `pthreads` feature
so that core is locked. Without either, any two TLS sockets on two threads can crash the host.
`prior_notes/tools/sidecar/stress.py` is the test.

Every build stamps the dll's version resource with `<project version>+<git describe>` and writes the
same string to `.sidecar_ver` next to it (`cmake/stamp.cmake`, run on each build). Ship the two files
together: the client compares the extracted dll's stamp with the embedded `.sidecar_ver` and rewrites
the dll only when they differ. Bump the version in `CMakeLists.txt` when the exports change.
