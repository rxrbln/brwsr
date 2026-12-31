# Stage 1 conformance tests

Run from the repository root on Linux with Python 3.9+, Git, util-linux
(`prlimit`) and the normal brwsr build prerequisites. The first run fetches
pinned sparse checkouts into `build/compliance/`. Subsequent runs reuse the
clean fixtures offline. Normal builds and `make test` do not fetch them.

```sh
make test-compliance
make test-url
make test-html
make test-css
```

Use the same build flags across runs. To reproduce the headless baseline in
a fresh checkout, initialize the submodules and run the following commands.

```sh
git submodule update --init
make USE_SDL2=0 USE_GL=0 test
make USE_SDL2=0 USE_GL=0 test-compliance
cp build/compliance/compliance.json build/compliance/baseline.json
# After making a change
make USE_SDL2=0 USE_GL=0 test-compliance \
    COMPLIANCE_ARGS="--compare build/compliance/baseline.json"
```

The recorded run used GCC 14.2 on x86-64 Linux. To fit the host memory
limit, only the JavaScript engine translation unit used `-O1 -g0` instead
of `-O2 -g`. For that exact build, run this before the first make command.

```sh
make USE_SDL2=0 USE_GL=0 build/host/src/js/js_engine.o \
    RIVR_JS_CXXFLAGS='-O1 -g0 --param ggc-min-expand=10 --param ggc-min-heapsize=32768 -std=c++17 -fno-exceptions -fno-rtti -fno-threadsafe-statics -Isrc -Ikrnl/include -Ikrnl/user -Ikrnl/lib -Irivr -Irivr/comp -MMD -MP -DBRWSR_HAS_RIVR_JS -DRIVR_JS_WASM -Irivr/examples/vm -DRIVR_BACKEND_X86'
```

Each target writes a JSON report named after the suite under
`$(BUILD)/compliance/`. Save reports outside the build directory before
`make clean`. Case indices are zero-based. URL indices include JSON comment
entries. Comparisons require identical fixture revisions and case IDs.
A previously passing case that stops passing fails the comparison.

Ordinary mismatches are recorded as FAIL. Add `COMPLIANCE_ARGS=--strict` to
return an error for those as well. Crashes, timeouts, allocation failures
under the renderer limit and harness errors always return an error. An
UNSUPPORTED result stays in the denominator. It identifies a case the
runner cannot evaluate reliably. Percentages describe only these inputs.

## Coverage

- **URL** uses WPT `url/resources/urltestdata.json`. Tests rejection or
  serialized href and origin where provided, using `Url::parse` and
  `Url::resolve`. Individual JavaScript URL getters are outside this run.
- **Tokenizer** compares html5lib token streams in the Data state. A
  separately compiled parser exposes tokens before tree construction.
  Adjacent character tokens are coalesced. Other initial states and unpaired
  surrogate inputs are unsupported. XML coercion tests are a separate format
  and excluded. DOCTYPE comparisons include missing versus empty identifiers
  and the force-quirks flag. Legacy quirks layout remains out of scope.
- **Tree** compares WPT parsing `.dat` documents and HTML fragments once
  with scripting disabled. Script-on and foreign context cases are
  unsupported. The comparison preserves missing nodes and namespace
  differences. Neither HTML suite checks parse error diagnostics.
- **CSS** discovers HTML reftests under Flexbox, Grid and Position. Both
  pages must be self-contained HTML with one direct match or mismatch
  relation. Scripts, special fonts, external resources, XHTML references,
  fuzzy comparisons and other unsupported cases are reported separately.
  Both pages render through brwsr's software renderer at 800×600 and DPR 1.
  Exact RGB comparisons can miss bugs shared by both pages. Identical solid
  frames are inconclusive. Each renderer has 10 seconds and 768 MiB of
  virtual address space. Use `--jobs 1` on smaller hosts. Optional
  `--save-images` writes actual, reference and absolute difference PPMs
  under `images/` for mismatches and can consume several GiB.

## Baseline

- brwsr `e651cf599782a18abcea1428ab58741d6a8b5c9c` with the Stage 1 harness
- [WPT](https://github.com/web-platform-tests/wpt/tree/70b4854e7f37705a169be05bd59b816d4fc5aeaa)
- [html5lib-tests](https://github.com/html5lib/html5lib-tests/tree/c5495c539ca8a79c3c5107f5f14010bcff9a35d5)

The existing regression suite passed 939 checks. No Stage 1 case crashed,
timed out, hit the memory cap or reported a harness error.

| Suite | Pass | Fail | Unsupported | Pass / discovered |
| --- | ---: | ---: | ---: | ---: |
| URL | 318 | 669 | 0 | 32.2% |
| Tokenizer | 3,424 | 3,276 | 346 | 48.6% |
| Tree construction | 59 | 1,833 | 81 | 3.0% |
| Flexbox | 252 | 254 | 398 | 27.9% |
| Grid | 223 | 893 | 776 | 11.8% |
| Position | 13 | 48 | 211 | 4.8% |
| Total | 4,289 | 6,973 | 1,812 | 32.8% |

Grid breakdown (already included above)

| Suite | Pass | Fail | Unsupported | Pass / discovered |
| --- | ---: | ---: | ---: | ---: |
| Grid lanes | 102 | 615 | 322 | 9.8% |
| Other Grid cases | 121 | 278 | 454 | 14.2% |

## Named references and implicit head follow-up

On the same base and settings, 6,938 of 13,074 cases passed (53.1%),
4,325 failed and 1,811 were unsupported. All 952 regression checks passed.
The comparison found 2,649 new passes and no lost passes.

- Tokenizer gained 2,171 passes, reaching 5,595. All 4,210 cases in
  `namedEntities.test` passed. Regenerate the compiled table with
  `python3 src/html/generate_entities.py` using Python 3.13.
- Tree construction gained 476 passes, reaching 535. No remaining failure
  omitted an expected top-level head.
- Flexbox and Grid each gained one pass. One formerly inconclusive Grid
  case, `subgrid-item-block-size-001.html`, now produced a mismatch.

## DOCTYPE follow-up

With the same fixtures and build settings, 8,155 of 13,074 cases passed
(62.4%), 3,108 failed and 1,811 were unsupported. All 960 regression checks
passed. The tokenizer gained 855 passes and tree construction gained 362.
URL and CSS results stayed unchanged. No previously passing case failed.

The parser retains the document type in document order and exposes it via
`document.doctype`. It does not download external identifiers or change
layout modes. The HTML tokenizer test checks the force-quirks flag separately
from browser rendering.

## Numeric references, comments and attributes

On the same base and settings, 8,497 of 13,074 cases passed (65.0%),
2,766 failed and 1,811 were unsupported. All 979 regression checks passed.
The tokenizer gained 222 passes and tree construction gained 120. No
previous passes were lost. URL and CSS results were unchanged.

The parser now consumes numeric references without a length cap, handles
malformed comment endings and keeps the first occurrence of duplicate
attributes. Double-escaped script text is preserved when scanning closing
tags. All 28 remaining tokenizer failures involve processing instructions.
