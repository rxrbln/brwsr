# brwsr

A modern, consistent, minimal, fast-rendering HTML web browser written in C++20, designed alongside [`krnl`](https://github.com/rxrbln/krnl) and [`rivr`](https://github.com/rxrbln/rivr).

Copyright (C) 2026 René Rebe <rene@exactco.de>  
Licensed under the GNU General Public License, version 2.

## Design Principles

- **Modern Latest Web Standards First:** Target current, clean web standards first (HTML5, CSS3/4 Flexbox, Grid, Custom Properties, modern selectors, ES6+ JS/DOM, HTTP/1.1+TLS 1.3, UTF-8 everywhere). Legacy quirks-mode / old-school HTML backward-compatibility fallbacks come strictly later and never bloat or slow down the modern fast path.
- **Standards-Conformant & Zero Site-Specific Hacks:** Every capability must be implemented cleanly, readably, scalably, and performantly per the relevant W3C/WHATWG/ECMA/IETF specifications so it is future-proof across the open web. Never add quick workarounds, URL/domain checks, or site-specific DOM/JSON/CSS hacks.
- **Minimalism, Dynamic Allocation & Performance:** Keep the codebase small, dependency-free at its core, cache-friendly, and fast. Avoid arbitrary static size caps (e.g., fixed script/AST/body/buffer limits); dynamically allocate and scale up cleanly with available system memory (failing only on genuine OOM or specification-mandated bounds). Reuse and extend `krnl`'s freestanding UTF-8 (`abi/utf8.h`), byte-order (`abi/endian.h`), compression (`common/decompress.h` for DEFLATE/zlib/gzip/Zstandard), cryptography (`crypto/` for X25519 + AES-GCM + ChaCha20-Poly1305 + SHA-256 TLS 1.3), native image codecs (`common/image_png.h`, `common/image_jpeg.h`, `common/image_jxl.h`, `common/image_gif.h`, `common/image_webp.h` with lossy VP8 + lossless VP8L + VP8X/ALPH), and non-FreeType TrueType font rasterizer (`common/ttf_font.h`), together with `rivr`'s native SSA optimizing JIT (`librivr-host.a` + embeddable `examples/vm/jsjit.cc`).
- **GPU-Based & CPU-JIT Rendering:** Compile layout into a flat `DisplayList` driven by a GPU-accelerated OpenGL/Vulkan compositor/renderer (Linux OpenGL and `krnl/gpu/gl`) alongside a deterministic software 2D rasterizer that can leverage `rivr`'s native SSA/SIMD CPU JIT for hot pixel/compositing/blending paths and headless verification.
- **Big-Endian & Any-CPU ISA Portability:** Every component (networking, TLS, image/font codecs, layout, pixel formats, GPU uploads, and `rivr` JIT backends) must be endian-safe and work on big-endian as well as little-endian systems across any CPU ISA (`x86_64`, `x86`, `aarch64`, `arm`, `riscv64`, `ppc`, `ppc64`, `ppc64le`, `mips`, `mips64`, `sparc64`, etc.). Fixed-width types (`uint8_t`..`uint64_t`) and `krnl/include/abi/endian.h` handle all wire/on-disk byte conversions explicitly; pixel buffers are defined per byte in memory (`RGBA8`) with no host-endian word aliasing.
- **First-Class Mobile, Tablet & Touch Experience:** Treat smartphones and tablets as first-class targets alongside desktop: HTML5 `<meta name="viewport">` parsing (layout vs. visual viewport), responsive `devicePixelRatio` / HiDPI rendering and `srcset` selection, snappy kinetic/inertial touch scrolling with velocity tracking and overscroll rubber-banding, pinch-to-zoom and double-tap zooming with instant GPU/SW visual-viewport scaling and crisp tile re-rasterization, and W3C Pointer/Touch input handling (`pointer: coarse`, `hover: none` media queries).
- **Dual Target from Day One:** Builds natively on Linux hosts (`SDL2` + `OpenGL` + `FreeType` + `OpenSSL`, all toggleable) and cross-builds for `krnl` user space (`wm-srv`, `libGL`, `/net`).

## Architecture

- `src/core/`: UTF-8/ASCII helpers (`krnl/include/abi/utf8.h`), CSS Color 4 parser, WHATWG-compatible URL parser/resolver.
- `src/net/`: HTTP/1.1 & RFC 9113 HTTP/2 (ALPN `h2` + RFC 7541 HPACK static/dynamic/Huffman) client with response cache, cookies, parallel `fetch_batch`, chunked transfer, gzip/deflate/zstd (`krnl/user/common/decompress.h`), RFC 6455 WebSocket (`ws://`/`wss://`), WHATWG Server-Sent Events (`EventSource`), W3C Web Cryptography (`crypto.subtle` SHA-1/256/384/512, HMAC, AES-GCM, AES-CTR, PBKDF2 built on `krnl/include/crypto/`), `file://`, `data:`, `about:`, and TLS 1.3.
- `src/html/`: HTML5 tokenizer, entity decoder, tree builder, `<include-fragment>` resolution, nested `<iframe>` browsing contexts, and live mutable DOM tree.
- `src/css/`: CSS3/4 parser (Tailwind backslash escapes, CSS Nesting, `@layer`, `@supports`, `@container`, `@keyframes`, `@font-face`, `@media` Level 4 range & `prefers-color-scheme`), selector engine (`:is`, `:where`, `:not`, `:defined`, `:dir`, `:nth-*`), specificity cascade, `calc()`/`min()`/`max()`/`clamp()`, CSS gradients (`linear-gradient`/`radial-gradient`), 2D `transform`/`filter`, `@keyframes` animations, logical properties, custom properties (`var(--*)`), and HTML5 UA stylesheet.
- `src/layout/`: Block, Inline + word-wrapping + `text-indent`, Floats + `clear` + BFC containment, Flexbox, CSS Grid (`grid-auto-flow: column`, spans, `repeat(auto-fit/fill)`), Tables, `aspect-ratio`, `object-fit`, relative/absolute/fixed positioning, inline `<svg>`, interactive form controls, `<audio>`/`<video>`/`<canvas>`/`<iframe>` replaced elements, and hit testing.
- `src/gfx/`: Viewport-independent layered `DisplayList`, overscanned LRU vertical `TileCache` (512px bands, directional pre-rendering), CSS 2.1 Appendix E Painter, Font engine (`krnl/user/common/ttf_font.h` + native WOFF 1.0 unpacker + built-in scalable bitmap fallback), native SVG 1.1/2 vector rasterizer (`src/gfx/svg.{h,cc}` with `<text>`, `<clipPath>`, `getBBox()`), pixel-backed `<canvas>` 2D (`CanvasRenderingContext2D`) & WebGL 1.0 (`WebGLRenderingContext`), image codec facade (`krnl/lib/media/` PNG/JPEG/JXL/GIF/WebP/BMP/PNM/QOI), fast software 2D rasterizer, and batched OpenGL GPU compositor.
- `src/media/`: Shared `<audio>` & `<video>` playback, capture, live streaming, and conferencing engine built on system-wide `krnl/lib/media/` (WAV/MP4/fMP4/WebM/Ogg/IVF/FLAC/MJPEG/Annex-B demuxers; PCM/G.711/IMA-ADPCM/FLAC/**AAC-LC**/**Opus** audio decoders; Raw/MJPEG/VP8/**H.264 AVC**/**VP9**/**AV1** video decoders; V4L2 camera, audio & screen capture; real-time H.264/AAC/Opus/MJPEG encoders + FLV/WebM/fMP4 muxers; RTMP 1.0/RTMPS live upload publisher over `TlsStream`; WebRTC STUN/ICE, SDP JSEP, RTP/RTCP, RFC 3711 SRTP/SRTCP, DTLS-SRTP), pluggable **`rivr` SSA/SIMD JIT media DSP kernels** (`src/media/jit_dsp.{h,cc}`), interactive `<audio controls>`/`<video controls>` UI with drag-scrubbing & keyboard shortcuts, Web Audio `AudioContext`/`OfflineAudioContext`, binary streaming (`fetch().arrayBuffer()`, `ReadableStream`, `DecompressionStream`, `XHR` `arraybuffer`), dual-track `MediaSource`/`SourceBuffer` (MSE), W3C `MediaDevices`/`MediaStream`/`MediaRecorder`/`RTCPeerConnection`, and CLI `--stream-rtmp <rtmp(s)://...>` live broadcasting.
- `src/js/`: Embedded `rivr` ES6+ SSA JIT + native WebAssembly 1.0 binary parser/interpreter (`src/js/wasm.{h,cc}`), dedicated `Worker` runtimes, live scripted `<iframe>` browsing contexts (`contentWindow` Proxy, per-iframe W3C HR-Time `performance`, `document.write()`), live DOM & Web Platform bindings (`MutationObserver`, `ResizeObserver`, `IntersectionObserver`, `getBoundingClientRect`, CSSOM `getComputedStyle`, 3-phase Pointer/Mouse/Keyboard/Touch/Focus/Input/Submit events, `fetch`/`XHR`/`WebSocket`/`EventSource`, Compression Streams `DecompressionStream`, `crypto.subtle`, persistent `localStorage` & `IndexedDB`, `HTMLMediaElement`, `AudioContext`, `MediaSource`, `MediaDevices`, `MediaRecorder`, `RTCPeerConnection`, `CanvasRenderingContext2D` + `Path2D`, `WebGLRenderingContext`, `WebAssembly`).
- `src/platform/`: Thin OS window/event/audio abstraction (`platform_linux.cc` for SDL2/GL/Audio, `platform_krnl.cc` for `krnl` `wm-srv`/`libGL`).
- `src/browser/`: Interactive browser chrome (address bar, history, scroll, touch gestures, pinch/double-tap zoom, hover, link, form, media control & JS event dispatch).

## Building & Testing

```sh
git submodule update --init --recursive

make              # Build rivr/build/librivr-host.a + build/brwsr
make test         # Build and run automated unit, layout, PNG, JS/DOM, and render tests
make krnl         # Cross-build native krnl user-space binary (build/krnl/x86_64/brwsr.elf)
```

### Pure Dependency-Free Linux Build

```sh
make USE_SDL2=0 USE_GL=0 USE_FREETYPE=0 USE_OPENSSL=0 USE_RIVR_JS=0
```

### Usage

```sh
build/brwsr                                    # Open built-in about:home interactive window
build/brwsr https://example.com                # Browse a URL
build/brwsr --mobile https://www.apple.com/    # Smartphone profile (390x844, DPR 2, coarse touch, mobile UA)
build/brwsr --tablet https://www.apple.com/    # Tablet profile (820x1180, DPR 2, coarse touch, tablet UA)
build/brwsr --sw about:home                    # Force software 2D rasterizer
build/brwsr --headless --dump-png out.png https://slashdot.org/
build/brwsr --width 1280 --height 900 --scroll-y 420 --dump-png out.png https://github.com/rxrbln
build/brwsr --headless --mobile --zoom 2.0 --scroll-x 40 --scroll-y 80 --dump-png out.png https://www.apple.com/
build/brwsr --width 1280 --height 900 --dump-layout https://github.com/rxrbln
build/brwsr --headless --dump-ppm out.ppm      # Headless render to PPM image
build/brwsr --size 1024x768 --dump-bmp out.bmp about:home
build/brwsr --headless --click 190,725 --tick-frames 120 --dump-png out.png https://browserbench.org/MotionMark1.3/
build/brwsr --stream-rtmp rtmps://a.rtmps.youtube.com/live2/STREAM_KEY https://example.com
```
