# TODO: open performance work and open faults

Copyright (C) 2026 René Rebe <rene@exactco.de>, GPL-2.0-only

State: 1 January 2027, brwsr `d8c0854fe`, rivr `2c02a985`, krnl `2beb1bfdb`.

- **[checked]**: seen or measured again on 1 January 2027 with a build of this day.
- **[fix written]**: there is a commit that is not in `main` yet.
- No mark: reported by a measurement or by reading the code, not repeated since.
- Who closes a point removes it here, in the same commit.

Line numbers move, search for the names.

## 1. Performance

Costs are instructions of the whole process (M = million, G = billion) or seconds of a load without a window.

### Layout and styles
- [ ] **Rare groups of styles.** A `ComputedStyle` has 1,440 bytes. Grid, clip-path, counters and rare pseudo-elements take one pointer each (`RarePart`). Transforms (about 160 bytes) could follow; the last step saved 2 to 5 MB on a page of 8,000 rows, so this has little weight.
- [ ] **Incremental layout.** Blocks in the flow, items of flex and grid boxes and cells of tables keep their boxes if nothing in them changed (`LayoutCtx::kept_block()`, `layout_item()`). Still laid out anew each time: captions and loose cells without an element, blocks beside floats, with scrollers, transforms, sticky boxes, columns or an `<svg>`, `<iframe>` or `<video>` in them, and pages with container queries or `content-visibility: auto`. Numbering, the index of the boxes and `finalize_box()` still pass over the whole page. `BRWSR_COMPARE_LAYOUT=1` compares each such layout with a full one.
- [ ] **Heights depend on the place in the page** `[checked]`. `BlockFlow` adds up heights in `float` from the top of the page, so the same row is 18.7656 px high at 65,000 px and 18.7695 px at another place. A kept row has the height of its old place: on a page of 3000 rows up to 0.023 px beside a full layout, whatever the number of moves. Adding up from the top of each box would end it in both.
- [ ] The cache of font metrics (512 entries) is emptied as a whole when it is full.
- [ ] Limits that no saved page reached: 64 parsed sheets, 8 compiled rule sets, 24 connections (8 per origin), 128 timers per tick, frames of 16,384 px height, search for early files in the first 512 KB.

### Loading
- [ ] **rakuten, 35 s:** 18 s were requests one after the other on the main thread. Scripts put in by scripts load in parallel now (`start_script_fetches()`), not measured again there. So do pictures of frames and what the markup of frames names; the frames still run one after the other. 27 % of the computing is layout and style asked for by scripts.
- [ ] kick.com, 21.6 s without a window, 17 s of it computing (compiling scripts and WebAssembly, styles). Not measured with a window.
- [ ] `ArrayBuffer.prototype.transfer()` of rivr copies the bytes, byte streams call it for each part.
- [ ] A script, style sheet or module that holds up the parser is given up after 7 to 8 s (`HttpClient::fetch_batch_shared`), and the navigation too. Other browsers wait for it. By reading.
- [ ] `new WebSocket()` holds up the main thread while it connects: 370 to 760 ms, four times on kick.com.
- [ ] A frame with a runtime of its own costs 8.5 ms and 6.5 MB (31 December), mostly the JavaScript prelude.

### rivr
- [ ] WebAssembly: instances share the code of their module within one thread; a Worker compiles its own.
- [ ] zalando: 61 to 65 G with the JIT, 50.7 G without. Functions are compiled more than once; the thresholds are not the cause.
- [ ] Compiling takes 44 % of all processor time on kick.com, on four helper threads: optimiser 45 %, registers 21 %, code output 10 %.
- [ ] Some programs of the random test reach the time limit, 5 of 600; one cause is known (section 3).
- [ ] [checked] What with `try` is still interpreted: functions with direct `eval` (64 ns for a step, 8 without `try`), generators over 4,096 and functions over 40,960 instructions. Async functions and generators with `new.target` are (77 against 38 ns), and the first step of generators with rest or `arguments`.

### Drawing
- [ ] **Drawing on the GPU.** Done: `krnl/lib/gfx` with blur and colour matrix as shaders and in C++; `backdrop-filter` and the filters of moving layers stay textures up to the screen. `drop-shadow()` of moving layers, too; SVG filters are graphs of the same library, run in C++. Blend modes, gamma and linear curves come from the library, too (one GLSL source). Open: these graphs on the GPU, curves of three and more values (`table`, `discrete`), turbulence, light, morphology, convolution and displacement in the library, spans by rivr where they are faster, then the paths of SVG and the tiles of the page, which the CPU draws and uploads. [checked] 1280x744 in software: a blurred SVG of which one circle moves takes 44 ms a frame, 28 ms in Chromium; 1,000 shapes 21 ms. Not measured on a real card: `sh tests/host/gfx-test/build.sh && objs/host/gfx-test/gfx_bench` in krnl does it.
- [ ] [checked] `backdrop-filter` takes 2.5 to 3.5 ms a frame with Mesa's llvmpipe, 2.1 to 2.6 before the shaders of `krnl/lib/gfx` (1000x600, animated). Open until it is measured on a card.
- [ ] [checked] An animated `drop-shadow()` of 1000x600 takes 25 ms a frame with llvmpipe by shaders, 19 ms in C++ (0.6 and 8.2 ms of the thread that draws). Joining shade, blur and composite into fewer passes is open, a card is not measured.
- [ ] [checked] Boxes whose opacity, transform, filters, place or size change have a layer of their own while OpenGL draws the window, but not in a group with opacity, blending or another filter that does not change itself (only what changed there is drawn into the tiles), and not as planes of a 3D space around them. If its content changes, OpenGL draws the picture of a fading group, with filters or masks still the software. An absolutely positioned box whose `left`, `top`, `right` or `bottom` changes is moved without a layout (`moves_by_insets()`), but not in grids, in scrollers that are scrolled, in columns, and with sticky or fixed boxes in it. In llvmpipe boxes that only move or grow take up to a quarter longer, although all CPU work outside of it is less: to be measured on a card.
- [ ] [checked] A fading box that slid to a place between two pixels may show its text up to one pixel off until it has rested for 0.25 s.
- [ ] [checked] OpenGL paints the content of a layer with opacity or filters for whole pixels: under a transform with a fraction (fixed or changing content) its edges can be one pixel beside those of the tiles.
- [ ] Clips with a shape (`clip-path`), and round ones beyond four in each other, copy the pixels at their edges in OpenGL (`GlGpuAccel::push_clip()`): to be measured on a card.
- [ ] [checked] A script that sets `style.transform` on an `<svg>` makes it draw all of its content again (20 ms a frame for 1,000 shapes); by `@keyframes` or on an element around it under 2 ms. `hash_svg_tree()` takes in the whole attribute.
- [ ] Arabic text takes three times as long as Latin text to load: 0.23 s against 0.08 s for 40,000 words (new code, [fix written] for the joined letters themselves).
- [ ] A backdrop blur that reaches more than 512 px can leave old pixels at the edges of tiles after a change.
- [ ] Four nested filter groups of 2000x2000 px need about 1 GB.

### Size of the code
- [ ] `js_engine.cc` has 28,247 lines and needs more than 1.5 minutes and 4 GB to compile. About 12,000 lines are JavaScript in string literals, which can move to files of their own first.
- [ ] Browser and frame keep the same things twice (sheets, styles, layout, images, scroll position), with separate code. Plan: one object for each document.
- [ ] `browser.cc` (13,687 lines), `layout.cc`, `style.cc` and `test_main.cc` (11,422) should be divided, too.

## 2. Wrong or missing in pages

### Scripts and DOM
- [ ] [checked] `window.open()` returns `null`: no new windows, no sign-in in popups. Only frames and windows that exist are reached.
- [ ] [checked] `target=_blank` on a link of the page opens in the same tab; only Ctrl, Shift and the middle button open another one.
- [ ] `navigation` exists in the page only: frames have no entries of a joint session history, and the steps of their history send no `navigate` event.
- [ ] `window.stop()` ends navigations, not the parser and the requests that run.
- [ ] A new address before the load event is another entry of the history, HTML 7.4.2.2 wants it to replace the one that is shown.
- [ ] A submit button that is clicked with Ctrl or Shift opens no tab.
- [ ] `print()` sends its events and says that there is no printer: pages are not laid out for paper, and nothing writes a PDF.
- [ ] Requests that a page starts when the window closes (`sendBeacon()` in `pagehide`) may not be sent any more.
- [ ] [checked] `Selection.modify()` is missing; setting a selection inside of editable text does not give it the focus.
- [ ] [checked] The XML parser drops processing instructions and makes text of CDATA sections; `createCDATASection()` and `createProcessingInstruction()` are missing.
- [ ] [checked] SVG: animations (`<animate>`, `SVGAnimateElement` and others) are missing, and `calc()` in lengths that scripts read.
- [ ] [checked] `viewBox` and `viewbox` on one element are one attribute, and selectors compare names in XML documents without their case.
- [ ] [checked] `href` of a link drops `user:password@`; `form.elements` is a new list each time and does not change with the form.
- [ ] Picture in picture is only said to work: `requestPictureInPicture()` resolves and sends its events, but no second window shows the video.
- [ ] Trusted Types: policies and values are there, but `require-trusted-types-for` of a CSP is not enforced.
- [ ] `cookieStore`: partitioned cookies are kept as ordinary ones and say `partitioned: false`.
- [ ] [checked] `Intl` lacks the calendars `chinese`, `dangi`, `islamic` and `islamic-rgsa`.
- [ ] [checked] `Object.getOwnPropertyNames(window)` lacks the classes that are made with their first use (`ReadableStream`, `SVGLength` and others).
- [ ] A frame that changes its own `window.name` is still found by the `name` of its element.
- [ ] miro.com: React error 421, an update reaches a part of the page before it is hydrated; Chromium has none. Cause not known, perhaps timing.
- [ ] gsmarena.com: wrap.js of confiant ends with "Cannot read properties of undefined (reading 'bind')" at a method of `navigator`; which one is not known.
- [ ] [checked] `PerformanceResourceTiming` has no `renderBlockingStatus`, `firstInterimResponseStart` and `finalResponseHeadersStart` (linkedin.com asks for the first two).
- [ ] [checked] `MutationObserver.observe()` without options or with a target that is no node gives no error; `VTTCue` is missing.
- [ ] [checked] `Object.getOwnPropertyNames(window)` lists `__rv_defGetter` and `__rv_exportStar`, which nothing uses any more (rivr, reported).
- [ ] What a module script of the page imports statically is loaded while the page stands still, and 45 s after the start not at all (`kInitialLoadScriptBudgetMs`).
- [ ] Workers lack `Notification` and `webkitRequestFileSystem`; `location = 'javascript:…'` is ignored.
- [ ] [checked] `crypto.subtle` has no public-key algorithms: ECDSA and ECDH (P-256, P-384, P-521), RSA-OAEP, RSA-PSS, RSASSA-PKCS1-v1_5, Ed25519, X25519, with the formats `spki` and `pkcs8`.
- [ ] [checked] The block list stops `securepubads.g.doubleclick.net`, which brings the consent dialog of gsmarena.com; cnet.com and techcrunch.com show a notice about ad blockers.
- [ ] [checked] **A canvas does not know whether its pictures may be read** (HTML 4.12.5.1.20, "origin-clean"): `getImageData()`, `toDataURL()`, `toBlob()` and WebGL give the pixels of pictures from other sites that were loaded without CORS. Needed: a mark on each picture by its response, pictures with and without CORS apart in the cache (`ImageCache` has the address as its key), and the mark on canvases, patterns and bitmaps.
- [ ] `fetch()` of a `blob:` address ignores the header `Range` (Fetch 4.4: status 206 and a part).
- [ ] `blob:` addresses work in frames only, not for pages, new tabs and downloads. In a frame, text, JSON and SVG become an HTML document, and after a revoked address the frame keeps a document that scripts can reach.
- [ ] Without a window a timer of the page that runs during the load still sees the old document of a frame that was navigated.
- [ ] `Intl.Segmenter` splits Chinese, Japanese and Thai words by rules only, without a dictionary; the tailorings for Finnish, Swedish and Greek are missing (rivr).
- [ ] `Intl.Locale` has no `getCalendars()`, `getCollations()`, `getWeekInfo()` and the like and no `firstDayOfWeek`; the calendars chinese, dangi and the observed Islamic ones are missing (rivr).
- [ ] `Intl.DateTimeFormat().resolvedOptions().timeZone` gives the name as it was passed (US/Eastern). ECMA-402 takes the primary identifier, as Chromium 140 does (America/New_York); the Temporal proposal changes this to the name as passed. To follow today's text the links of the tz database are needed, CLDR has other names (Asia/Calcutta) (rivr) [checked].
- [ ] An iframe that is removed and put back within one script keeps its document; it has to load again.
- [ ] Places of errors differ from Chromium for attributes set by scripts, in `eval` and with `//# sourceURL`.
- [ ] Resource timing has no entries for Workers, media streams, cancelled requests and unused preloads.
- [ ] [checked] Frames of the same origin have built-in objects, interfaces and functions of their own. Against Chromium (`tests/test_windows.cc`, `kOpen` and the like) these are left: the document
      of `DOMParser` and the sizes of a `ResizeObserverEntry` are of the page, as are some functions of `console` and accessors of `Navigator`; `document` is a data property of the window, not an accessor.
      A node that no script has seen gets the prototype of the document where it is first seen, not of the one that made it.
- [ ] The scripts of the browser are compiled for the page only, in frames the interpreter runs their functions. In ns, page and frame: `new URL().href` 469 and 857, `Headers.get()` 203 and 510;
      functions in C++ cost the same (`querySelector()` 60 and 62, `appendChild()` 86 and 83, `addEventListener()` 152 and 148, `getAttribute()` 76 and 82).
- [ ] A sandboxed frame without `allow-same-origin` has a whole runtime of 17 MB. Objects for each window in one runtime (`JSRuntime::newRealm`) would do, if nothing leads from one to the other.
- [ ] `importScripts()` runs on the engine thread and holds up the page.
- [ ] A Worker runs on the thread of its page, in turn with it (`JsEngine::Impl::tick`). Several Workers never run at the same time: JetStream's bomb-workers
      did not end within 100 s. A Worker that computes holds up timers, events and drawing of its page, so its tasks end after `kWorkerTaskMs` (1 minute; 10 for a page).
      In the way of a thread of its own: the message hub (`realm_hub.h`), the list of runtimes, storage and the request queue have no locks; a Worker reads
      `blob:` addresses right in the heap of the page (`blob_of_runtime`); leaving a page would have to end its threads and wait for them.
- [ ] WebAuthn: no `PublicKeyCredential`, because there is no way to an authenticator (CTAP over USB HID, or one of our own). `navigator.credentials` answers every request with NotSupportedError.
- [ ] `navigator.userActivation` follows HTML (five seconds after an event of the user); new tabs, downloads and the navigation of the page by a frame still ask `Browser::_user_activation`, which is only true while the click runs. One rule for all is missing, also for `requestFullscreen()`.
- [ ] `navigator.storage.getDirectory()` (files of the origin) is missing.
- [ ] `navigator.mediaSession` keeps what the page says, but nothing shows it, and no key for media calls its handlers.
- [ ] `navigator.wakeLock` refuses. The window could hold one: `SDL_DisableScreenSaver()` while the page is visible, with WakeLockSentinel.
- [ ] Permissions Policy is missing, the header as well as `allow` on `<iframe>`. It would decide about `getGamepads()`, `mediaSession`, geolocation, full screen and others.
- [ ] No key system: Encrypted Media wants Clear Key in every browser, `requestMediaKeySystemAccess()` refuses it, too.
- [ ] [checked] APIs that are not there: SharedWorker, WebTransport, AudioWorklet, ImageDecoder, VideoDecoder, XSLTProcessor, Navigation, ViewTransition, CloseWatcher, PerformanceEventTiming, LargestContentfulPaint, LayoutShift, Highlight, EyeDropper, PaymentRequest, Sanitizer, WebSocketStream, IdleDetector, PublicKeyCredential, SpeechSynthesis, WebGPU.

### CSS and layout
- [ ] Text from right to left: Left and Right keys go by the order of the text, no reordering for Indic scripts, no special final forms for Syriac. Tabs in lines of both directions are placed approximately, and the rectangles of a text that `text-overflow: ellipsis` cuts differ from Chromium.
- [ ] `getClientRects()` of an inline element gives one rectangle for each line as long as its parts touch, Chromium one for each run of text, also for plain text from left to right.
- [ ] `zoom`: it cannot be animated, scrolling by the user inside of a zoomed frame is not scaled, and fields with small letters are narrower than in Chromium, which rounds the widths of letters.
- [ ] Collapsed borders of a table: neighbours overlap by the narrower border, Chromium gives each cell half of the wider one. Backgrounds of `<col>` are not painted.
- [ ] `background-attachment: fixed` is painted like `scroll`. A moving layer can already be fixed and have a clip that scrolls, the painter has to make such layers.
- [ ] Scroll bars take no width, so `scrollbar-gutter` has no effect: `100vw` and the width of the page are both 1280 px in a window where Chromium's page is 1265 px wide. Frames do not scroll sideways.
- [ ] Anchor positioning: no `flip-start`, no `position-visibility`, no implicit anchor of popovers, no `anchor-size()` in minimum and maximum sizes.
- [ ] Counters have no styles `armenian`, `hebrew` and `cjk-decimal`; `counter-reset` and `counter-increment` of `list-item` by a page are ignored.
- [ ] `rch`, `rex`, `rcap` and `ric` are those of an ordinary font, as are `ch` and `ex` in SVG.
- [ ] `attr()` in a custom property is read at the element that uses the variable; Chromium reads it where the variable is set.
- [ ] `content-visibility: auto`: no event `contentvisibilityautostatechange`; frames always count as visible.
- [ ] `scroll-snap-type: inline` has the computed value `x`.
- [ ] `calc-size()`, `sibling-index()` and `sibling-count()` are not there.
- [ ] `@starting-style` has no effect, nor has `overlay`: what is shown from `display: none` on does not fade in, and a closed dialog fades out below the top layer. `allow-discrete` works for `display` and the properties that animations know, not for `position` or `text-align`.
- [ ] Computed colors are `rgb()`: `color(srgb 0.6 0 0)`, `lab()` and `oklch()` lose their color space, and what is outside of sRGB is cut off.
- [ ] CSS properties that are not there, so `style` does not list them either: `offset*` (motion path), `shape-outside` with its margin and threshold, `text-emphasis*`, `text-orientation`, `text-combine-upright`, `line-break`, `user-select`, `touch-action`, `overflow-anchor`, `ruby-*`, `initial-letter`, `hyphenate-limit-chars`, `font-variant-caps` and the other parts of `font-variant` except ligatures and digits, `font-size-adjust`, `font-palette`, `math-*`, `image-orientation`, `object-view-box`, `corner-*-shape`, `interpolate-size`, `reading-*`, `view-transition-*`, `text-size-adjust`, `text-autospace`, `text-spacing-trim`, `text-underline-position`, `print-color-adjust`, `forced-color-adjust`, `page`, `size`, `cx cy r rx ry x y d` in CSS, and of the old ones `-webkit-box-reflect`, `-webkit-mask-box-image*`, `-webkit-text-security`, `-webkit-user-drag`.
- [ ] Scroll timelines: no `ScrollTimeline` and `ViewTimeline` in scripts (`animate({timeline})`), a sticky subject has the range of its place in the flow, transforms of the subject are left out only as far as they moved boxes.
- [ ] [checked] Not supported: `zoom`, `offset-*`, `text-underline-position`, `touch-action`, `initial-letter`, `view-transition-name`, `shape-outside`.
- [ ] [checked] Nested rules are dropped when they are 10 levels deep or more.
- [ ] No line breaks by dictionary for Thai, Lao, Khmer and Burmese; `text-transform` ignores `lang`.

### Drawing, SVG and forms
- [ ] `mask-image: url(picture)` on the elements inside of an `<svg>` is ignored; gradients and `<mask>` work.
- [ ] `backdrop-filter`: no `url()`, `drop-shadow()` draws nothing; at the outer edge of a blur Chromium fades into the page, ours repeats the last pixels.
- [ ] Canvas 2D: no `fontVariantCaps`, no `lang`; text with "A " or " T" is 1 to 2 px narrower than in Chromium, as we kern with the space.
- [ ] `<foreignObject>` is drawn above the whole SVG, and not inside `<use>` or SVG files of `<img>`.
- [ ] [checked] `filter: url(#id)` does nothing on HTML elements, in canvas filters the value is refused. In `backdrop-filter`, too. Not known whether a site of the list uses it.
- [ ] `<feImage>` sends no `load` and no `error`.
- [ ] Cells with collapsed borders have whole pixels, in Chromium the halves of the borders; a collapsed table without rows is as large as its borders, there it is 0.
- [ ] The blue part of a slider with `::before` goes up to the knob, in Chromium it ends before it.
- [ ] No input methods (IME) for Chinese, Japanese and others.

### Single sites
- [ ] Solved on own pages, not seen on the site yet: pattern of telegram.org, messages of vimeo.com, glass of threads.
- [ ] disneyplus.com was empty in one of two runs (1,408 elements, no text), cause open.
- [ ] The first three screens of 160 sites were compared with Chromium on 1 January. Open from it, causes not known: lwn.net (division of the two columns: 485 px, 432 in Chromium), t-online.de (the first slide is as wide as the page, 646 px in Chromium), nvidia.com (gaps around the cards too large), zoom.us (the chat button is cut off at the right), audible.com (three cards missing).
- [ ] No reference picture of stackoverflow, amazon, tumblr, cloudflare, netlify, stripe, roblox and target; none of ours of soundcloud and patreon.
- [ ] telegram.org: "LOG IN BY PASSKEY" is missing, cause open.
- [ ] gsmarena.com: no consent dialog, it comes with Google's advertising script, which we block.
- [ ] windy.com and patreon.com: their WebGL canvases are not looked at again since WebGL is drawn by the software OpenGL of the system if there is no graphics card.
- [ ] Names of controls on a form and of elements on `document` work with `.`, `in` and hasOwnProperty(), but Object.keys(), getOwnPropertyNames() and for-in do not list them (`hostNamedProperty` in rivr has no list); the HTMLCollection for several elements of one name does not change afterwards. Documents of DOMParser have no named elements.
- [ ] uber.com: the arrow of the location is red, black in Chromium. The page sets the colour itself (`rgb(225, 25, 0)` by a class); likely because we answer "denied" for the permission `geolocation`, not proven.
- [ ] stepstone.de: new script errors in the last run, could not be repeated. bild.de: its own script against ad blockers.
- [ ] 40 of the 202 sites show us a bot check or a block page. We do not work around these.
- [ ] eurowings.com: the flight data (`/flightsearch/v1/search/airports`) is answered with 403 and `cf-mitigated: challenge`, in Chromium with 200; the start page passes the check. easyjet.com: 403 of Akamai for `/funnel/api/query`, not compared with Chromium. Both only driven by script. `[checked]`
- otto.de, kick.com: one script reports `this.win.performance.dispatchEvent is not a function`; page, frames, removed frames, srcdoc and workers all have it, so the window it means is still unknown. Both pages draw. [checked]

## 3. rivr (JavaScript engine)

- [ ] [checked] A C++ table of the engine that finds no memory (`std::bad_alloc`) ends the program. Cells, strings and arrays report a RangeError, and the collector has a reserve.
- [ ] [checked] After the memory ran out and was given up, a script gets less of it: chunks of cells are not returned to the system, so large arrays find no room to grow. With a limit of 700 MB 524,288 objects instead of 995,044.
- [ ] [checked] A function that stands before a top-level `let`, `const` or `class` of a classic script does not know the declaration: reading it too early gives `undefined`, writing to the `const` is not refused.
- [ ] [checked] `sort()` ignores elements of the prototype in holes.
- [ ] [checked] Resizable ArrayBuffers: a typed array without a fixed length does not grow beyond its first length after resize(), and compiled code still stores at an index that is outside since the buffer became smaller.
- [ ] [checked] Attributes of a single array element have no effect: after `Object.defineProperty(a, 1, {enumerable: false})` or `{writable: false}` it is listed and can be changed as before, and a getter at the end of an array does not count for its length.
- [ ] [checked] `queueMicrotask()` refuses a proxy of a function.
- [ ] Regular expressions in functions that never run are not checked early.
- [ ] `src/net/content_decoder.cc` has a loop of its own for the blocks of DEFLATE, since it works in parts; rivr/lib/deflate/inflate.h could offer that.
- [ ] Modules: records by the standard are there (`js_modules.h`), the browser still uses its own way (`hostImport`).
- [ ] WebAssembly `memory.grow()`: views on the old buffer keep their length.
- [ ] `String.length()` of the Java machine counts bytes. Not part of the browser.
- [ ] `KRNL_JS=1`: the scripts of the krnl build do not compile with today's rivr (`std::filesystem` in `vm_timezone.h` and others); the default build has no scripts.

## 4. Video and sound (decoders in krnl)

[checked] 20 frames of 640x360 each, compared with ffmpeg: H.264 and VP9 are exact.

- [ ] [checked] H.264 with several slices for each frame: 19 of 20 frames are wrong.
- [ ] [checked] H.264 interlaced: every frame is wrong.
- [ ] [checked] VP8: only the first frame is decoded.
- [ ] [checked] AV1: only key frames, enough for AVIF pictures; brwsr says no to AV1 video.
- [ ] WebM with transparency (`BlockAdditions`, `alpha_mode`): the second picture of each frame is ignored, so that what should be clear is black. Seen on shopify.com.
- [ ] A damaged AV1 stream can hold about 2 GB of reference pictures (estimate).
- [ ] Opus: the data for lost packets (FEC) is not used.
- [ ] MediaSource (`kLazyMedia` in js_engine.cc, `append_bytes()` in player.cc): `timestampOffset`, `appendWindowStart/End`, `mode` and the
      new type of `changeType()` have no effect, and each append reads the whole stream again. Each SourceBuffer needs a buffer of
      coded frames of its own (MSE, 3.5.7 and following). A SourceBuffer without data does not count for `buffered` of the element.
- [ ] [checked] AAC: the first second of a file differs from ffmpeg (39 to 40 dB in two files, later 136 dB). The cause is not known yet.
- [ ] AAC: only AAC-LC is decoded; HE-AAC (SBR, PS) is missing. The tools of AAC-LC (short windows, TNS, PNS, intensity, M/S) are not
      compared one by one with a reference.
- [ ] Vorbis has no decoder, the demuxers of Ogg and WebM know it. In Ogg only the first of its three header packets is handed on, and
      packets of Vorbis and FLAC have the time of their page instead of their own.
- [ ] MP3 is decoded in brwsr (`Mp3StreamDecoder`, player.cc); it belongs into krnl/lib/media, used through `AudioDecoder` and the demuxers.
      FLAC, MP3, PCM and ADPCM are not compared with a reference.
- [ ] `MediaRecorder` (js_engine.cc, `BrowserMediaSession::record_chunk()` in live_stream.cc) does not follow MediaStream Recording, found by
      reading: `start(timeslice)` ignores the time; each chunk has encoders, a header and time stamps of its own, so that the chunks together
      are no recording; a chunk has at most 40 ms of sound (MP4: 2048 samples) and two pictures, however long it lasted; the bit rates,
      `pause()` and most exceptions are missing. Needed: one recording from start to stop with one set of encoders, one muxer and one clock,
      a hook that names the recorder and the step, `DiscardPadding` and an edit list for the exact start and end.
- [ ] `getUserMedia()` gives a made-up tone of 440 Hz instead of a microphone, and a made-up picture if no V4L2 camera opens; a page can not
      tell them from real ones (found by reading: `create_audio_capture()` gets no device). Needed: capture through the platform layer,
      `NotFoundError` without a device, and the permission of the user. The made-up sources are for tests only.
- [ ] `enumerateDevices()` lists these made-up devices (found by reading).
- [ ] More than two channels: what is above two is not mixed down.
- [ ] Web Audio is rendered on the thread of the page, 100 ms ahead: a longer script interrupts it. Its effects belong into krnl/lib/media.

## 5. krnl

- [ ] [checked] `test.sh x86_64`: "swapon: open /dev/blk1 failed (errno=16)". Something still holds the device after `swaptest`; the checks behind it do not run.
- [ ] [checked] The libc has no `pthread_getattr_np()`, which rivr asks for the end of the stack. Needed before scripts run in the krnl build.
- [ ] Host tests that fail: `gcn_pipe_test` (random compute), `gl_glsl_test vmware-svga caps` (null pointer, `svga_test.cc`), `vc4_cg` and `vc4_draw` (leaks in `vecGrow`). `eu_isa` does not compile (`si_addr` is a macro of glibc). The last groups of the host tests did not run within 40 minutes.

## 6. Network, TLS, WebSocket and WebGL

- [ ] WebSocket: text that is not UTF-8 has to close the connection (1007), `connect-src` is not asked, IPv6 addresses stand without brackets, an empty query is dropped.
- [ ] `upgrade-insecure-requests` does not go on to frames from the network; credentials in addresses are dropped.
- [ ] Storage: no limit over all sites together, old areas are never removed.

## 7. Tests and tools

- [ ] **Leaks:** all runs with the address sanitizer have `detect_leaks=0`, as the collector of rivr scans the stack. Nothing was checked for leaks in the whole browser. Needs a list of known places or an own check at the end of the program.
- [ ] rivr itself is built without sanitizers in these runs.
- [ ] Never tested on a real graphics card (OpenGL only with Mesa in software), a real touch screen, or for hours.
- [ ] The review of the security of the JavaScript engine and of the drawing code was not finished.
- [ ] `tests/run_top100.py` counts a bot check as OK, so "202 of 202 OK" only means that nothing crashed or ended by the time limit.
- [ ] `tests/run_top100.py` takes its picture at once; dialogs that come late (ted.com, dailymotion.com) need `--tick-frames 300`. Its window has 1280x800, the reference pictures 1280x744.
- [ ] The 202 sites were not run with Chrome 159 yet. Last run (build `e024cbf64`): 0 crashes, 219 script errors on 41 sites, distance to the pictures of Chromium 0.165 on 146 sites.
- [ ] 25 of the reference pictures show empty or blocked pages and are no basis for a comparison.

## 8. Older notes, not checked again

From 31 December and the night after it. Some of them are probably solved.

- [ ] aws.amazon.com: a scrollbar in the dark bar at the top, an empty area beside the headline.
- [ ] A Worker's POST fails now and then under load (3 of 48 runs of `test_net.cc`), cause unknown.
- [ ] "sound in pieces" (`test_sound.cc`) failed once in a full run under load, with "other sound from frame 1 on"; cause unknown.
- [ ] The address of `pushState()` in a frame is lost at the next script.
- [ ] Touch: a second finger on an element that blocks stops nothing if the first is not on one; an element that only listens to `touchend` does not stop the zoom by a double tap.
- [ ] When the page is painted anew, the commands of all its frames are copied into its list, also of those out of sight; one command that refers to the list of the frame would save that.
- [ ] No focus ring in frames. OpenGL: clips with round corners or other shapes have rough edges in and around content that is rotated or skewed, rotated fixed content differs from the software drawing.
- [ ] rivr speed: `a[i] < b[i]` in a loop 15 % slower since `0ed740df`, richards 11 % slower than `6bc50d53`.
- [ ] `IDBTransaction.commit()` only checks the state.
