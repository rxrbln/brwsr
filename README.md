# brwsr

A modern, consistent, minimal, fast-rendering HTML web browser written in C++20, designed alongside [`krnl`](https://github.com/rxrbln/krnl) and [`rivr`](https://github.com/rxrbln/rivr).

Copyright (C) 2026 René Rebe <rene@exactco.de>  
Licensed under the GNU General Public License, version 2.

## Design Principles

- **Modern Latest Web Standards First:** Target current, clean web standards first (HTML5, CSS3/4 Flexbox, Grid, Custom Properties, modern selectors, ES6+ JS/DOM, HTTP/1.1+TLS 1.3, UTF-8 everywhere). Legacy quirks-mode / old-school HTML backward-compatibility fallbacks come strictly later and never bloat or slow down the modern fast path.
- **Standards-Conformant & Zero Site-Specific Hacks:** Every capability must be implemented cleanly, readably, scalably, and performantly per the relevant W3C/WHATWG/ECMA/IETF specifications so it is future-proof across the open web. Never add quick workarounds, URL/domain checks, or site-specific DOM/JSON/CSS hacks.
- **Minimalism & Performance:** Keep the codebase small, dependency-free at its core, cache-friendly, and fast. Reuse and extend `krnl`'s freestanding UTF-8 (`abi/utf8.h`), byte-order (`abi/endian.h`), compression (`common/decompress.h` for DEFLATE/zlib/gzip/Zstandard), cryptography (`crypto/` for X25519 + AES-GCM + ChaCha20-Poly1305 + SHA-256 TLS 1.3), native image codecs (`common/image_png.h`, `common/image_jpeg.h`, `common/image_jxl.h`, `common/image_gif.h`, `common/image_webp.h` with lossy VP8 + lossless VP8L + VP8X/ALPH), and non-FreeType TrueType font rasterizer (`common/ttf_font.h`), together with `rivr`'s native SSA optimizing JIT (`librivr-host.a` + embeddable `examples/vm/jsjit.cc`).
- **GPU-Based & CPU-JIT Rendering:** Compile layout into a flat `DisplayList` driven by a GPU-accelerated OpenGL/Vulkan compositor/renderer (Linux OpenGL and `krnl/gpu/gl`) alongside a deterministic software 2D rasterizer that can leverage `rivr`'s native SSA/SIMD CPU JIT for hot pixel/compositing/blending paths and headless verification.
- **Big-Endian & Any-CPU ISA Portability:** Every component (networking, TLS, image/font codecs, layout, pixel formats, GPU uploads, and `rivr` JIT backends) must be endian-safe and work on big-endian as well as little-endian systems across any CPU ISA (`x86_64`, `x86`, `aarch64`, `arm`, `riscv64`, `ppc`, `ppc64`, `ppc64le`, `mips`, `mips64`, `sparc64`, etc.). Fixed-width types (`uint8_t`..`uint64_t`) and `krnl/include/abi/endian.h` handle all wire/on-disk byte conversions explicitly; pixel buffers are defined per byte in memory (`RGBA8`) with no host-endian word aliasing.
- **First-Class Mobile, Tablet & Touch Experience:** Treat smartphones and tablets as first-class targets alongside desktop: HTML5 `<meta name="viewport">` parsing (layout vs. visual viewport), responsive `devicePixelRatio` / HiDPI rendering and `srcset` selection, snappy kinetic/inertial touch scrolling with velocity tracking and overscroll rubber-banding, pinch-to-zoom and double-tap zooming with instant GPU/SW visual-viewport scaling and crisp tile re-rasterization, and W3C Pointer/Touch input handling (`pointer: coarse`, `hover: none` media queries).
- **Dual Target from Day One:** Builds natively on Linux hosts (`SDL2` + `OpenGL` + `FreeType` + `OpenSSL`, all toggleable) and cross-builds for `krnl` user space (`wm-srv`, `libGL`, `/net`).

## Architecture

- `src/core/`: UTF-8/ASCII helpers (`krnl/include/abi/utf8.h`), CSS Color 4 parser, WHATWG-compatible URL parser/resolver.
- `src/net/`: HTTP/1.1 client with response cache, timeouts, parallel `fetch_batch`, XHR/fragment support, redirects, chunked transfer, gzip/deflate/zstd (`krnl/user/common/decompress.h`), `file://`, `data:`, `about:`, and TLS 1.3 (`krnl/include/crypto/` AES-GCM + ChaCha20-Poly1305 or OpenSSL).
- `src/html/`: HTML5 tokenizer, entity decoder, tree builder, `<include-fragment>` resolution, and live mutable DOM tree.
- `src/css/`: CSS3/4 parser (Tailwind backslash escapes, CSS Nesting, `@layer`, `@supports`, `@container`, `@media` Level 4 range & `prefers-color-scheme`), selector engine (`:is`, `:where`, `:not`, `:defined`, `:dir`, `:nth-*`), specificity cascade, `calc()`/`min()`/`max()`/`clamp()`, logical properties, `::after` clearfix, custom properties (`var(--*)`), and HTML5 UA stylesheet.
- `src/layout/`: Block, Inline + word-wrapping + `text-indent`, Floats + `clear` + BFC containment, Flexbox, CSS Grid (`grid-auto-flow: column`, spans, `repeat(auto-fit/fill)`), Tables (`border-spacing`, `colspan`, explicit cell widths), `aspect-ratio`, `object-fit`, `transform: translate()`, relative/absolute/fixed positioning, inline `<svg>`, and hit testing.
- `src/gfx/`: Viewport-independent layered `DisplayList` (scrollable document + `position: fixed` + chrome), overscanned LRU vertical `TileCache` (512px bands, directional pre-rendering), CSS 2.1 Appendix E Painter, Font engine (backed by `krnl/user/common/ttf_font.h` + built-in scalable bitmap fallback), native SVG vector rasterizer (`src/gfx/svg.{h,cc}`), image codec facade (`krnl/user/common/image_{png,jpeg,jxl,gif,webp}.h` + BMP/PPM/SVG), fast division-free SIMD-friendly software 2D rasterizer, and batched OpenGL 1.1/1.3 vertex-array GPU compositor.
- `src/js/`: Embedded `rivr` ES6+ SSA JIT with live DOM & Web Platform bindings (`document`, `window`, `EventTarget`/`Node`/`Element`/`HTMLElement`, `customElements`, `localStorage`/`sessionStorage`, `navigator`, `location`, `history`, `screen`, `matchMedia`, `performance`/`PerformanceObserver`, `requestAnimationFrame`, `URL`/`URLSearchParams`, `querySelector*`, `style`, `classList`, `dataset`, `innerHTML`, `addEventListener`).
- `src/platform/`: Thin OS window/event abstraction (`platform_linux.cc` for SDL2/GL, `platform_krnl.cc` for `krnl` `wm-srv`/`libGL`).
- `src/browser/`: Interactive browser chrome (address bar, history, scroll, hover, link & JS event dispatch).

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
```
