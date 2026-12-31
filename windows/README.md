# Windows x64 cross-build

Copyright (C) 2026 René Rebe <rene@exactco.de>

Use Debian 13 with g++-mingw-w64-x86-64-posix, binutils-mingw-w64-x86-64,
GNU Make, patch, Python 3, curl, tar, zstd, zip and unzip. Run these commands from the
brwsr root.

```sh
git submodule update --init
mkdir -p build/win
(
    set -e
    cd build/win
    curl -fLSs https://www.libsdl.org/release/SDL2-devel-2.32.4-mingw.tar.gz -o sdl.tar.gz
    curl -fLSs https://repo.msys2.org/mingw/mingw64/mingw-w64-x86_64-openssl-3.6.5-1-any.pkg.tar.zst -o ssl.tar.zst
    echo 'c2ec09788ab99b23b8e8e472775e5f728da549ae27898280cedbb15da87f47c1  sdl.tar.gz' | sha256sum -c
    echo '389d1af21e99223d9e2cd32d4c073131b276da85be7636bd8d23571f6938864f  ssl.tar.zst' | sha256sum -c
    version=2.1.27548.20260419
    curl -fLSs "https://api.nuget.org/v3-flatcontainer/avalonia.angle.windows.natives/$version/avalonia.angle.windows.natives.$version.nupkg" -o angle.nupkg
    echo '76d67901097e9173d155efc4c2b7d2c8e3122f2c2e0415028eb0c88478a386f9  angle.nupkg' | sha256sum -c
    unzip -jo angle.nupkg runtimes/win-x64/native/av_libglesv2.dll LICENSE -d angle
    tar xf sdl.tar.gz
    tar xf ssl.tar.zst mingw64
)
make -j2 -f windows/Makefile package windows-tests
```

Extract `build/win/brwsr-windows-x64.zip` and keep all four DLLs beside
`brwsr.exe`. Run `brwsr.exe --sw` to use the software compositor.
The Windows build uses OpenSSL with the Windows root store and the SDL2
desktop OpenGL compositor. The interactive browser stores bookmarks, history,
cookies and the HTTP cache under `%LOCALAPPDATA%\brwsr`. Downloads default to
`%USERPROFILE%\Downloads`.

### Testing WebGL 2

Double-click `test-webgl2.cmd` in the extracted directory. The offline page
compiles GLSL ES 3.00 shaders, draws a green triangle on blue and verifies
the center and corner pixels. Look for **PASS**, the triangle and the renderer
and version strings. Set `BRWSR_WEBGL_TRACE=1` to log the renderer on other pages.

The pinned Avalonia ANGLE package combines EGL and GLES in `av_libglesv2.dll`
and exposes EGL functions with an `EGL_` prefix. brwsr requests Direct3D 11
for offscreen canvases and reads pixels back for compositing. If ANGLE is
missing or ES 3 is unavailable, `getContext('webgl2')` returns `null`.
The `--sw` flag changes the compositor independently of WebGL.

For an online smoke test, open these pages in the address bar.

- At https://webglreport.com/?v=2 check the colored pipeline diagram below
  the renderer details. At 1470 CSS pixels or wider it moves to the right.
- At https://webglsamples.org/aquarium/aquarium.html wait for the models
  and textures to load, then check that the fish move. The default scene
  exercises WebGL 1. Wine's built-in shader compiler can fail with E5017
  on this demo. For Wine testing use Microsoft's native d3dcompiler_47
  with `WINEDLLOVERRIDES=d3dcompiler_47=n` in a separate test environment.

### JavaScript and diagnostics

The default Windows build enables the embedded rivr JIT. The adapter in
`windows/rivr/embed.py` generates a browser VM under `build/win/generated`
without the POSIX Node.js shell and event loop. It depends on the source
layout of the pinned rivr revision. It generates MinGW adapters for aligned
allocation, stack limits and regular expressions. The Windows build applies
`windows/rivr/jit.patch` to a build-local copy of the linker so recompiled
functions can update their callers while code and unwind data stay read-only.
The default build also enables rivr's WebAssembly JIT. The Windows entry point
initializes C++ thread cleanup before the browser or JIT starts worker threads.

Windows appends diagnostics to `%TEMP%\brwsr-crash.log`. Each entry includes
the UTC time, PE build timestamp, process ID and thread ID. Native exceptions
and fatal runtime exits include a best-effort x64 stack with module offsets.
JavaScript reports include the available script frames. The first 100
nonfatal errors per process are recorded. A fatal report bypasses that limit.
Stack damage and generated code without unwind metadata can truncate a trace.

Keep `build/win/dist/brwsr.exe.debug` with the matching ZIP. For a frame such
as `brwsr.exe+0x1450`, add the offset to the preferred image base shown by
`x86_64-w64-mingw32-objdump -p brwsr.exe.debug`. For example, with a base of
`0x140000000`, run `x86_64-w64-mingw32-addr2line -Cfi -e brwsr.exe.debug 0x140001450`.
For caller return addresses, subtract one byte to locate the call site.

Run `wine build/win/dist/test_brwsr.exe` to exercise the test suite.
The suite exercises HTTP loopback, disk caching, CORS and history persistence.
The WebGL 2 tests require a working Direct3D 11 environment under Wine.
The Unix RTMP socketpair fixture and fork-based Mesa comparisons require POSIX.
For a native JIT trace under Wine, run

```sh
BRWSR_JIT_STATS=1 wine build/win/dist/brwsr.exe --headless --eval \
  'function hot(n){let s=0;for(let i=0;i<n;i++)s+=i;return s;} hot(100000)' about:home
```

For development on Linux, run `windows/run-wine https://example.com`.
The launcher sets Linux's OOM score adjustment to 1000 before executing
Wine. This makes the browser a preferred target under memory pressure.
It does not limit memory use. Set `WINE` or `BRWSR_EXE` to select a different
Wine loader or browser executable.

## Interpreter build

Run `make -f windows/Makefile WINDOWS_JIT=0 package windows-tests` with the same dependencies.
The interpreter build disables JavaScript, regex and media DSP native compilation and omits the Wasm JIT.
The archive is `build/win-nojit/brwsr-windows-x64-nojit.zip`. Run
`wine build/win-nojit/dist/test_brwsr.exe` to check this configuration.
