// Canvases, patterns and bitmaps with pictures of other sites: what scripts may read (HTML 4.12.5.1.20)
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "file_server.h"
#include "js/js_engine.h"

#include <cstdio>
#include <sstream>
#include <string>

void record_test_result(bool condition, const char* file, int line, const char* expr);

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

using namespace brwsr;

void run_origin_clean_tests();

namespace {

constexpr const char* kPage = R"JS(
const O = '@OTHER@', out = [];
const load = (u, cors) => new Promise((ok, no) => { const i = new Image; if (cors !== undefined) i.crossOrigin = cors; i.onload = () => ok(i); i.onerror = () => no('failed'); i.src = u; });
const cv = (w = 4, h = 4) => { const c = document.createElement('canvas'); c.width = w; c.height = h; return c; };
const note = (n, f) => { try { f(); out.push(n + ': ok'); } catch (e) { out.push(n + ': ' + (e.name ? e.name + ': ' + e.message : e)); } };
const wait = async (n, f) => { try { await f(); out.push(n + ': ok'); } catch (e) { out.push(n + ': ' + (e.name ? e.name : e)); } };
const read = (c) => { c.getContext('2d').getImageData(0, 0, 1, 1); };
const d = (i, ...r) => { const k = cv(); k.getContext('2d').drawImage(i, 0, 0, ...r); return k; };
const late = (i) => new Promise((r) => { i.onload = () => r(); i.onerror = () => r(); setTimeout(r, 2000); });
(async () => {
  const x = await load(O + '/a.png'), s = await load('/a.png'), c = await load(O + '/cors.png', '');
  note('same', () => read(d(s))); note('cross', () => read(d(x))); note('cors', () => read(d(c)));
  note('toDataURL', () => d(x).toDataURL()); note('toBlob', () => d(x).toBlob(() => {})); note('toBlob()', () => d(x).toBlob());
  await wait('cors refused', () => load(O + '/a.png', ''));
  await wait('first without cors', async () => read(d(await load(O + '/cors2.png'))));
  await wait('then with it', async () => read(d(await load(O + '/cors2.png', 'anonymous'))));
  await wait('and without', async () => read(d(await load(O + '/cors2.png'))));
  await wait('there and back', async () => read(d(await load('/out'))));
  await wait('redirect here', async () => read(d(await load('/here'))));
  await wait('redirect with cors', async () => read(d(await load('/outcors', 'anonymous'))));
  note('nothing drawn', () => { const k = cv(); k.getContext('2d').drawImage(x, 0, 0, 0, 1, 0, 0, 1, 1); read(k); });
  note('outside', () => { const k = cv(); k.getContext('2d').drawImage(x, 100, 100); read(k); });
  note('canvas', () => read(d(d(x))));
  note('pattern', () => { const k = cv(), g = k.getContext('2d'); g.createPattern(x, 'repeat'); read(k); });
  note('fillStyle', () => { const k = cv(), g = k.getContext('2d'); g.fillStyle = g.createPattern(x, 'repeat'); read(k); });
  note('strokeStyle', () => { const k = cv(), g = k.getContext('2d'); g.strokeStyle = g.createPattern(x, 'repeat'); read(k); });
  note('width', () => { const k = d(x); k.width = 5; read(k); }); note('same width', () => { const k = d(x); k.width = 4; read(k); });
  note('reset', () => { const k = d(x); k.getContext('2d').reset(); read(k); });
  note('clearRect', () => { const k = d(x); k.getContext('2d').clearRect(0, 0, 9, 9); read(k); });
  note('no area', () => d(x).getContext('2d').getImageData(0, 0, 0, 1));
  const b = await createImageBitmap(d(x)), good = await createImageBitmap(d(s)), part = await createImageBitmap(d(x), 0, 0, 1, 1);
  note('bitmap', () => read(d(b))); note('part of one', () => read(d(part))); note('good bitmap', () => read(d(good)));
  note('clone', () => structuredClone(good)); 
  const m = new MessageChannel; await wait('post', async () => m.port1.postMessage(b)); await wait('structuredClone', async () => structuredClone(b));
  const o = new OffscreenCanvas(4, 4), g = o.getContext('2d'); g.drawImage(x, 0, 0);
  note('offscreen', () => g.getImageData(0, 0, 1, 1)); await wait('convertToBlob', () => o.convertToBlob()); note('transferToImageBitmap', () => read(d(o.transferToImageBitmap())));
  const i = await load(O + '/cors.png'); i.crossOrigin = ''; await late(i); note('crossorigin later', () => read(d(i))); i.crossOrigin = null; await late(i); note('and off', () => read(d(i)));
  i.src = O + '/a.png'; await late(i); i.crossOrigin = 'anonymous'; await late(i); out.push('refused later: ' + i.complete + i.naturalWidth);
  R = out.join('\n');
  const gl = cv().getContext('webgl2'), G = [];
  if (gl) {
    const up = (n, f) => { try { f(); G.push(n + ': ok'); } catch (e) { G.push(n + ': ' + e.name); } }, at = [gl.RGBA, gl.UNSIGNED_BYTE];
    gl.bindTexture(gl.TEXTURE_2D, gl.createTexture()); gl.bindTexture(gl.TEXTURE_3D, gl.createTexture());
    const all = [['same', s], ['cors', c], ['cross', x], ['canvas', d(x)], ['bitmap', b]];
    for (const [n, p] of all) up(n, () => gl.texImage2D(gl.TEXTURE_2D, 0, gl.RGBA, ...at, p));
    up('sub', () => gl.texSubImage2D(gl.TEXTURE_2D, 0, 0, 0, ...at, x)); up('3d', () => gl.texImage3D(gl.TEXTURE_3D, 0, gl.RGBA, 2, 2, 1, 0, ...at, x)); up('sub 3d', () => gl.texSubImage3D(gl.TEXTURE_3D, 0, 0, 0, 0, 2, 2, 1, ...at, x));
  }
  W = G.join(' '); done = 1;
})().catch((e) => { R = out.join('\n') + '\nSTOP ' + e; done = 1; });
)JS";

} // namespace

// The answers are those of Chromium, but for WebGL, which that one did not have
void run_origin_clean_tests() {
    static constexpr unsigned char kPng[] = {137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82, 0, 0, 0, 2, 0, 0, 0, 2, 8, 6, 0, 0, 0, 114, 182, 13, 36, 0, 0, 0, 17, 73, 68, 65, 84, 120, 218, 99, 56, 193, 37, 242, 31, 132, 25, 96, 12, 0, 66, 232, 7, 149, 226, 211, 103, 252, 0, 0, 0, 0, 73, 69, 78, 68, 174, 66, 96, 130};
    const std::string png(reinterpret_cast<const char*>(kPng), sizeof(kPng)), open = "image/png\r\nAccess-Control-Allow-Origin: *";
    FileServer other({{"/a.png", {"image/png", png}}, {"/cors.png", {open, png}}, {"/cors2.png", {open, png}}, {"/page", {"text/html", "<!doctype html><img src=/a.png><img src=/cors2.png>"}}});
    FileServer own({{"/a.png", {"image/png", png}}, {"/b.png", {"image/png", png}}});
    other.add("/back", {"", "", "", "302 Found", own.origin + "/b.png"});
    own.add("/out", {"", "", "", "302 Found", other.origin + "/back"});
    own.add("/here", {"", "", "", "302 Found", "/b.png"});
    own.add("/outcors", {"", "", "", "302 Found", other.origin + "/cors.png"});
    std::string js = kPage;
    js.replace(js.find("@OTHER@"), 7, other.origin);
    own.add("/page", {"text/html", "<!doctype html><body><script>var R = '', W = '', done = 0;\n" + js + "</script>"});

    Browser b(400, 300, true);
    b.navigate(other.origin + "/page"); // there the pictures are its own
    b.navigate(own.origin + "/page");
    const auto eval = [&](const char* code) {
        std::string res, err;
        return b.js_engine().eval(code, &res, &err) ? res : "error: " + err;
    };
    for (int i = 0; i < 2000 && eval("done") != "1"; ++i) {
        b.tick_frame(false, 0.016f);
        b.update();
        ::usleep(5000);
    }
    std::istringstream got(eval("R")), want(
        "same: ok\n"
        "cross: SecurityError: Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The canvas has been tainted by cross-origin data.\n"
        "cors: ok\n"
        "toDataURL: SecurityError: Failed to execute 'toDataURL' on 'HTMLCanvasElement': Tainted canvases may not be exported.\n"
        "toBlob: SecurityError: Failed to execute 'toBlob' on 'HTMLCanvasElement': Tainted canvases may not be exported.\n"
        "toBlob(): TypeError: Failed to execute 'toBlob' on 'HTMLCanvasElement': 1 argument required, but only 0 present.\n"
        "cors refused: failed\n"
        "first without cors: SecurityError\n"
        "then with it: ok\n"
        "and without: SecurityError\n"
        "there and back: SecurityError\n"
        "redirect here: ok\n"
        "redirect with cors: ok\n"
        "nothing drawn: ok\n"
        "outside: SecurityError: Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The canvas has been tainted by cross-origin data.\n"
        "canvas: SecurityError: Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The canvas has been tainted by cross-origin data.\n"
        "pattern: ok\n"
        "fillStyle: SecurityError: Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The canvas has been tainted by cross-origin data.\n"
        "strokeStyle: SecurityError: Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The canvas has been tainted by cross-origin data.\n"
        "width: ok\n"
        "same width: ok\n"
        "reset: SecurityError: Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The canvas has been tainted by cross-origin data.\n"
        "clearRect: SecurityError: Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The canvas has been tainted by cross-origin data.\n"
        "no area: SecurityError: Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The canvas has been tainted by cross-origin data.\n"
        "bitmap: SecurityError: Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The canvas has been tainted by cross-origin data.\n"
        "part of one: SecurityError: Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The canvas has been tainted by cross-origin data.\n"
        "good bitmap: ok\n"
        "clone: ok\n"
        "post: DataCloneError\n"
        "structuredClone: DataCloneError\n"
        "offscreen: SecurityError: Failed to execute 'getImageData' on 'OffscreenCanvasRenderingContext2D': The canvas has been tainted by cross-origin data.\n"
        "convertToBlob: SecurityError\n"
        "transferToImageBitmap: SecurityError: Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The canvas has been tainted by cross-origin data.\n"
        "crossorigin later: ok\n"
        "and off: SecurityError: Failed to execute 'getImageData' on 'CanvasRenderingContext2D': The canvas has been tainted by cross-origin data.\n"
        "refused later: true0");
    std::string g, w;
    while (std::getline(want, w)) {
        const bool same = std::getline(got, g) && g == w;
        if (!same) std::fprintf(stderr, "  got:  %s\n  want: %s\n", g.c_str(), w.c_str());
        CHECK(same);
    }
    const std::string gl = eval("W");
    CHECK(gl == "same: ok cors: ok cross: SecurityError canvas: SecurityError bitmap: SecurityError sub: SecurityError 3d: SecurityError sub 3d: SecurityError");
    if (gl.find("sub 3d: SecurityError") == std::string::npos) std::fprintf(stderr, "  WebGL: %s\n", gl.c_str());
}
