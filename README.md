# Native WebSocket Wrapper for C#

This is a C# wrapper around a basic native WebSocket library. The primary use is for connecting to TLS 1.1+ services in cases where you are limited to older versions of .NET which do not support newer TLS versions (such as mods for older Unity games).

This fork is the netcode sidecar of the [Ori DE Randomizer](https://github.com/sparkle-preference/OriDERandomizer),
which embeds the built dll and extracts it next to the game.

## Building

Releases come from the GitHub Actions build (`.github/workflows/build.yml`) of a `v*` tag.
By hand: x86 static, from the repo root, with vcpkg's own cmake (the manifest pulls the dependencies):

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
the dll only when they differ. Bump the version in `CMakeLists.txt` when the exports change, and update
`exports.txt`, which CI checks the built dll against.

## Code signing policy

Free code signing provided by [SignPath.io](https://signpath.io), certificate by [SignPath Foundation](https://signpath.org).

Only `NativeWebSocket.dll` built by this repository's GitHub Actions workflow is signed, one approved release at a time.

- Committers and reviewers: [sparkle-preference](https://github.com/sparkle-preference)
- Approvers: [sparkle-preference](https://github.com/sparkle-preference)

Privacy: this program will not transfer any information to other networked systems unless specifically
requested by the user or the person installing or operating it. It is a network library: it connects only
where the randomizer tells it to: the randomizer server the player plays on, the randomizer's update
download, and for ghost multiplayer the other players in their game or the relay between them.
