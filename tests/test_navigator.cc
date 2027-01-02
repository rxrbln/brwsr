// The interfaces on navigator that are more than names and numbers
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "file_server.h"
#include "core/defaults.h"
#include "html/parser.h"
#include "js/js_engine.h"
#include "media/codec_speed.h"

#include <chrono>
#include <cstdio>
#include <memory>
#include <optional>
#include <string>
#include <thread>

void record_test_result(bool ok, const char* file, int line, const char* expr);
void run_navigator_tests();

namespace {

using namespace brwsr;

#define CHECK(cond) record_test_result((cond), __FILE__, __LINE__, #cond)

// say(name, function): what it returns or throws goes into `said`
constexpr const char* kSay = "var said = []; const say = async (f) => { const i = said.length; said.push('?'); try { said[i] = String(await f()); } catch (e) { said[i] = e && e.name || String(e); } };"
                             "const shape = (C) => C.name + Object.getOwnPropertyNames(C.prototype).filter((k) => k[0] !== '_').sort().map((k) => { const d = Object.getOwnPropertyDescriptor(C.prototype, k);"
                             "return ' ' + k + (d.get ? d.set ? ':gs' : ':g' : ':' + d.value.length) + (d.enumerable ? 'e' : '') + (d.configurable ? 'c' : ''); }).join(''); 0";

struct Page {
    std::unique_ptr<Document> doc = parse_html("<body></body>");
    JsEngine js;

    explicit Page(const char* url) {
        js.set_virtual_time(true);
        js.attach(doc.get(), url, 1280, 900);
        js.eval(kSay, nullptr, nullptr);
    }
    bool says(const std::string& code, std::string_view want) {
        std::string got, err;
        js.eval("said.length = 0; " + code + "; 0", nullptr, &err);
        for (int i = 0; i < 12; ++i) js.tick_timers(20.0);
        if (err.empty()) js.eval("said.join('|')", &got, &err);
        if (got != want || !err.empty())
            std::fprintf(stderr, "  got:  %s%s\n  want: %.*s\n", got.c_str(), err.c_str(), static_cast<int>(want.size()), want.data());
        return got == want && err.empty();
    }
};

void test_secure_context() {
    const struct { const char *url, *want; } cases[] = {
        {"https://example.com/", "true|object,object,object|function,function,function,function"},
        {"http://127.0.0.1:8080/", "true|object,object,object|function,function,function,function"},
        {"http://localhost/", "true|object,object,object|function,function,function,function"},
        {"http://example.com/", "false|undefined,object,undefined|undefined,function,undefined,undefined"},
    };
    for (const auto& c : cases) {
        Page p(c.url);
        CHECK(p.says("say(() => isSecureContext); say(() => ['storage', 'userActivation', 'credentials'].map((k) => typeof navigator[k]));"
                     "say(() => ['StorageManager', 'UserActivation', 'CredentialsContainer', 'Credential'].map((k) => typeof window[k]))", c.want));
    }
    Page p("http://example.com/");
    CHECK(p.says("{ const w = new Worker(URL.createObjectURL(new Blob(['postMessage([isSecureContext, typeof navigator.storage, typeof StorageManager].join())']))); w.onmessage = (e) => said.push(e.data); }",
                 "false,undefined,undefined"));
}

void test_storage_manager() {
    Page p("https://example.com/");
    CHECK(p.says("say(() => shape(StorageManager)); say(() => navigator.storage === navigator.storage && String(navigator.storage)); say(() => new StorageManager); say(() => structuredClone(navigator.storage));"
                 "say(() => StorageManager.prototype.estimate.call({}).catch((e) => 'later ' + e.name))",
                 "StorageManager constructor:0c estimate:0ec persist:0ec persisted:0ec|[object StorageManager]|TypeError|DataCloneError|later TypeError"));
    CHECK(p.says("say(() => navigator.storage.persisted()); say(() => navigator.storage.persist()); say(() => navigator.storage.estimate().then((e) => Object.keys(e) + ' ' + e.usage + ' ' + e.quota))",
                 "false|false|quota,usage 0 " + std::to_string((1024u + 5u) << 20)));
    CHECK(p.says("localStorage.ab = 'x'.repeat(1000); say(() => navigator.storage.estimate().then((e) => e.usage)); localStorage.clear(); say(() => navigator.storage.estimate().then((e) => e.usage))", "1002|0"));
    // IndexedDB and caches count by what they hold
    CHECK(p.says("{ const r = indexedDB.open('d', 1); r.onupgradeneeded = () => r.result.createObjectStore('s').put('y'.repeat(5000), 1);"
                 "r.onsuccess = () => say(() => navigator.storage.estimate().then((e) => e.usage > 5000 && e.usage < 6000)); }", "true"));
    CHECK(p.says("caches.open('c').then((c) => c.put('/a', new Response('z'.repeat(7000)))).then(() => say(() => navigator.storage.estimate().then((e) => e.usage > 12000 && e.usage < 13200)))", "true"));
    CHECK(p.says("{ const w = new Worker(URL.createObjectURL(new Blob(['navigator.storage.estimate().then((e) => postMessage([isSecureContext, e.quota > 0, typeof navigator.storage.persisted, typeof navigator.storage.persist, typeof navigator.credentials, typeof navigator.userActivation].join()))'])));"
                 "w.onmessage = (e) => said.push(e.data); }", "true,true,function,undefined,undefined,undefined"));
    Page none("data:text/html,x"); // an opaque origin
    CHECK(none.says("for (const k of ['estimate', 'persisted', 'persist']) say(() => navigator.storage[k]())", "TypeError|TypeError|TypeError"));
}

void test_credentials() {
    Page p("https://example.com/");
    CHECK(p.says("say(() => shape(CredentialsContainer)); say(() => shape(Credential)); say(() => new CredentialsContainer); say(() => new Credential); say(() => String(navigator.credentials)); say(() => structuredClone(navigator.credentials));"
                 "say(() => Credential.isConditionalMediationAvailable()); say(() => typeof PublicKeyCredential)",
                 "CredentialsContainer constructor:0c create:0ec get:0ec preventSilentAccess:0ec store:1ec|Credential constructor:0c id:gec type:gec|TypeError|TypeError|[object CredentialsContainer]|DataCloneError|false|undefined"));
    // No type of credential is known: 2.5.1 step 7 and 2.5.4 step 10 of Credential Management
    CHECK(p.says("const c = navigator.credentials, key = { challenge: new Uint8Array(16) }; for (const o of [undefined, null, {}, { password: true }, { publicKey: key }, { mediation: 'silent' }]) say(() => c.get(o));"
                 "for (const o of [undefined, {}, { publicKey: key }]) say(() => c.create(o))",
                 "NotSupportedError|NotSupportedError|NotSupportedError|NotSupportedError|NotSupportedError|NotSupportedError|NotSupportedError|NotSupportedError|NotSupportedError"));
    CHECK(p.says("for (const k of ['get', 'create']) { for (const o of [5, { mediation: 'x' }, { signal: 5 }, { signal: null }, { signal: AbortSignal.abort() }, { signal: AbortSignal.abort('mine') }]) say(() => navigator.credentials[k](o)); }",
                 "TypeError|TypeError|TypeError|TypeError|AbortError|mine|TypeError|TypeError|TypeError|TypeError|AbortError|mine"));
    CHECK(p.says("say(() => navigator.credentials.store()); say(() => navigator.credentials.store({})); say(() => navigator.credentials.preventSilentAccess()); say(() => navigator.credentials.get.call({}).catch((e) => 'later ' + e.name))",
                 "TypeError|TypeError|undefined|later TypeError"));
}

struct Input {
    Browser b{400, 300, true};

    Input() {
        b.load_html("<body style='margin:0'><p style='margin:0;height:100px'>x</p>"
                    "<iframe id=same style='border:0;display:block;width:400px;height:60px' srcdoc='<body>a'></iframe>"
                    "<iframe id=other sandbox=allow-scripts style='border:0;display:block;width:400px;height:60px' srcdoc='<body>b'></iframe>"
                    "<script>onmousedown = onkeydown = (e) => { last = e.type + state(); }; var last = '', state = () => ' ' + navigator.userActivation.hasBeenActive + navigator.userActivation.isActive;</script>",
                    Url::parse("https://example.com/"));
        for (int i = 0; i < 4; ++i) b.tick_frame(true, 0.016f);
        b.update();
    }
    std::string in_frame(const char* id) {
        Node* frame = b.document()->get_element_by_id(id);
        std::optional<std::string> text;
        b.js_engine().eval_in_iframe(frame, "' ' + navigator.userActivation.hasBeenActive + navigator.userActivation.isActive", "", nullptr, false, &text);
        return text ? *text : "none";
    }
    bool are(const std::string& want) {
        std::string page;
        b.js_engine().eval("last + state()", &page);
        const std::string got = page + in_frame("same") + in_frame("other");
        if (got != want) std::fprintf(stderr, "  got:  %s\n  want: %s\n", got.c_str(), want.c_str());
        return got == want;
    }
    void send(EventType type, int y, KeyCode key = KeyCode::Unknown, const char* name = "") {
        InputEvent ev{};
        ev.type = type;
        ev.x = 20;
        ev.y = y;
        ev.key = key;
        ev.key_name = name;
        b.handle_event(ev);
    }
};

// HTML 6.4.2: the document, those around it, and those of its origin inside; before the event is sent
// Storage Access API. Answers of Chromium, but for the frame of the same site, which needs no leave by the standard
void test_storage_access() {
    const std::string ask = "<script>const ask = async (d) => [await d.hasStorageAccess().catch(e => e.name), await d.requestStorageAccess().then(() => 'ok', (e) => e.name)].join();</script>";
    const FileServer other({{"/f", {"text/html", "<!doctype html>" + ask + "<script>ask(document).then((v) => parent.postMessage(v, '*'));</script>"}}});
    const std::string elsewhere = "http://localhost" + other.origin.substr(other.origin.rfind(':'));
    const FileServer own({{"/", {"text/html", "<!doctype html>" + ask + "<body><script>const out = [], frame = (src, box) => new Promise((done) => { const f = document.createElement('iframe'); if (box) f.sandbox = box; onmessage = (e) => done(e.data); f.src = src; document.body.append(f); });"
                                "(async () => { out.push(await ask(document), await ask(new Document), await frame('/f'), await frame('/f', 'allow-scripts'), await frame('" + elsewhere + "/f')); out.done = true; })();</script>"}},
                          {"/f", {"text/html", "<!doctype html>" + ask + "<script>ask(document).then((v) => parent.postMessage(v, '*'));</script>"}}});
    Browser b(400, 300, true);
    if (!b.js_engine().available() || !b.navigate(own.origin + "/")) return CHECK(!b.js_engine().available());
    std::string got;
    for (int i = 0; i < 1000 && got != "true"; ++i) {
        b.tick_frame(true, 0.016f);
        ::usleep(1000);
        b.js_engine().eval("String(!!out.done)", &got);
    }
    b.js_engine().eval("out.join('|')", &got);
    const std::string want = "true,ok|InvalidStateError,InvalidStateError|true,ok|false,NotAllowedError|true,NotAllowedError";
    CHECK(got == want);
    if (got != want) std::fprintf(stderr, "  storage access: %s\n", got.c_str());
}

void test_user_activation() {
    const int top = static_cast<int>(Browser(400, 300, true).chrome_height());
    {
        Input p;
        CHECK(p.are(" falsefalse falsefalse falsefalse"));
        p.b.js_engine().eval("document.body.click(); dispatchEvent(new MouseEvent('mousedown')); last = ''"); // not by the user
        p.send(EventType::MouseMove, top + 50);
        p.send(EventType::KeyDown, 0, KeyCode::Escape, "Escape");
        p.b.js_engine().eval("last = ''");
        CHECK(p.are(" falsefalse falsefalse falsefalse"));
        p.send(EventType::MouseDown, top + 50);
        CHECK(p.are("mousedown truetrue truetrue truetrue falsefalse"));
        p.b.js_engine().consume_user_activation();
        CHECK(p.are("mousedown truetrue truefalse truefalse falsefalse"));
        p.send(EventType::KeyDown, 0, KeyCode::Space, " ");
        CHECK(p.are("keydown truetrue truetrue truetrue falsefalse"));
        std::this_thread::sleep_for(std::chrono::milliseconds(5050)); // kTransientActivationMs
        CHECK(p.are("keydown truetrue truefalse truefalse falsefalse"));
    }
    {
        Input p;
        p.send(EventType::MouseDown, top + 190);
        CHECK(p.are(" truetrue falsefalse truetrue"));
        CHECK(p.b.load_html("<script>var last = '', state = () => ' ' + navigator.userActivation.hasBeenActive;</script>", Url::parse("https://example.com/2")));
        std::string now;
        CHECK(p.b.js_engine().eval("state()", &now) && now == " false"); // a new document
    }
    Page p("https://example.com/");
    CHECK(p.says("say(() => shape(UserActivation)); say(() => new UserActivation); say(() => navigator.userActivation === navigator.userActivation && String(navigator.userActivation));"
                 "say(() => Object.getOwnPropertyDescriptor(UserActivation.prototype, 'isActive').get.call({})); say(() => structuredClone(navigator.userActivation))",
                 "UserActivation constructor:0c hasBeenActive:gec isActive:gec|TypeError|[object UserActivation]|TypeError|DataCloneError"));
}

void test_media_session() {
    Page p("https://example.com/");
    CHECK(p.says("say(() => shape(MediaSession)); say(() => shape(MediaMetadata)); say(() => shape(ChapterInformation)); say(() => new MediaSession); say(() => new ChapterInformation); say(() => structuredClone(new MediaMetadata));"
                 "say(() => navigator.mediaSession === navigator.mediaSession && [navigator.mediaSession, navigator.mediaSession.metadata, navigator.mediaSession.playbackState])",
                 "MediaSession constructor:0c metadata:gsec playbackState:gsec setActionHandler:2ec setCameraActive:1ec setMicrophoneActive:1ec setPositionState:0ec setScreenshareActive:1ec|"
                 "MediaMetadata album:gsec artist:gsec artwork:gsec chapterInfo:gec constructor:0c title:gsec|ChapterInformation artwork:gec constructor:0c startTime:gec title:gec|TypeError|TypeError|DataCloneError|[object MediaSession],,none"));
    CHECK(p.says("const s = navigator.mediaSession; say(() => { s.playbackState = 'x'; const a = s.playbackState; s.playbackState = 'playing'; return [a, s.playbackState]; }); for (const v of [5, {}]) say(() => { s.metadata = v; }); say(() => { s.metadata = undefined; return s.metadata; });"
                 "for (const a of [['play', () => {}], ['voiceactivity', null], ['play', undefined], ['bogus', null], ['play', 5], ['play']]) say(() => s.setActionHandler(...a))",
                 "none,playing|TypeError|TypeError|null|undefined|undefined|undefined|TypeError|TypeError|TypeError"));
    CHECK(p.says("say(() => { const m = new MediaMetadata({ title: 't', artist: 5, artwork: [{ src: 'a.png', sizes: '1x1' }] }); navigator.mediaSession.metadata = m; const l = [navigator.mediaSession.metadata === m, m.title, m.artist, m.album, JSON.stringify(m.artwork), Object.isFrozen(m.artwork), Object.isFrozen(m.artwork[0]), m.chapterInfo.length];"
                 "m.album = null; m.artwork = []; return [...l, m.album, m.artwork.length]; }); say(() => { const c = new MediaMetadata({ chapterInfo: [{ title: 'a', startTime: 3, artwork: [{ src: 'b' }] }] }).chapterInfo; return [c.length, c[0].title, c[0].startTime, c[0].artwork[0].src, Object.isFrozen(c)]; });"
                 "for (const v of [{ artwork: [{ src: 'http://[' }] }, { artwork: [{}] }, { artwork: 5 }, 5]) say(() => new MediaMetadata(v)); say(() => new MediaMetadata(null).title === '')",
                 "true,t,5,,[{\"sizes\":\"1x1\",\"src\":\"https://example.com/a.png\",\"type\":\"\"}],true,true,0,null,0|1,a,3,https://example.com/b,true|TypeError|TypeError|TypeError|TypeError|true"));
    CHECK(p.says("for (const v of [undefined, {}, { duration: 5 }, { duration: Infinity }, { duration: 5, playbackRate: -1 }, { duration: 5, position: undefined }, { position: 1 }, { duration: -1 }, { duration: NaN }, { duration: 5, position: 6 }, { duration: 5, position: -1 }, { duration: 5, playbackRate: 0 }])"
                 "say(() => navigator.mediaSession.setPositionState(v)); say(() => navigator.mediaSession.setMicrophoneActive(true)); say(() => navigator.mediaSession.setCameraActive())",
                 "undefined|undefined|undefined|undefined|undefined|undefined|TypeError|TypeError|TypeError|TypeError|TypeError|TypeError|undefined|TypeError"));
}

void test_media_capabilities() {
    Page p("https://example.com/");
    p.js.eval("var v = { contentType: 'video/mp4; codecs=\"avc1.42E01E\"', width: 64, height: 36, bitrate: 1e4, framerate: 5 }, dec = async (x) => { const r = await navigator.mediaCapabilities.decodingInfo(x); return [+r.supported, +r.smooth, +r.powerEfficient, r.keySystemAccess === null].join(' '); },"
              "file = (o) => say(() => dec({ type: 'file', video: { ...v, ...o } })); 0");
    CHECK(p.says("say(() => shape(MediaCapabilities)); file({}); say(() => dec({ type: 'file', audio: { contentType: 'audio/mpeg' } })); say(() => dec({ type: 'media-source', audio: { contentType: 'audio/mp4; codecs=\"mp4a.40.2\"', channels: 2 }, video: v }));"
                 "file({ width: 7680, height: 4320, framerate: 240 }); file({ contentType: 'video/mp4; codecs=\"bogus\"' }); file({ contentType: 'video/webm; codecs=\"vp8\"' }); file({ contentType: 'video/mp4' }); file({ contentType: 'video/mp4; codecs=\"avc1.42E01E,mp4a.40.2\"' });"
                 "file({ colorGamut: 'rec2020', transferFunction: 'pq' }); say(() => dec({ type: 'webrtc', video: { ...v, contentType: 'video/VP8' } })); say(() => dec({ type: 'file', video: v, keySystemConfiguration: { keySystem: 'x.y' } }))",
                 "MediaCapabilities constructor:0c decodingInfo:1ec encodingInfo:1ec|1 1 0 true|1 1 1 true|1 1 0 true|1 0 0 true|0 0 0 true|0 0 0 true|0 0 0 true|0 0 0 true|0 0 0 true|0 0 0 true|0 0 0 true"));
    CHECK(p.says("for (const x of [undefined, {}, { video: v }, { type: 'file' }, { type: 'x', video: v }, { type: 'file', video: { contentType: v.contentType } }]) say(() => dec(x)); say(() => navigator.mediaCapabilities.decodingInfo());"
                 "for (const o of [{ framerate: 0 }, { framerate: Infinity }, { framerate: '30000/1001' }, { contentType: 'nonsense' }, { contentType: 'audio/mpeg' }, { contentType: v.contentType + '; x=y' }]) file(o); say(() => navigator.mediaCapabilities.encodingInfo({ type: 'file', video: v }))",
                 "TypeError|TypeError|TypeError|TypeError|TypeError|TypeError|TypeError|TypeError|TypeError|TypeError|TypeError|TypeError|TypeError|TypeError"));
    CHECK(p.says("say(() => navigator.mediaCapabilities.decodingInfo({ type: 'file', video: { ...v, width: '640', x: 1 } }).then((r) => JSON.stringify(r.configuration.video)));"
                 "{ const w = new Worker(URL.createObjectURL(new Blob(['navigator.mediaCapabilities.decodingInfo({ type: \"file\", audio: { contentType: \"audio/mpeg\" } }).then((r) => navigator.mediaCapabilities.decodingInfo({ type: \"file\", video: { contentType: \"video/webm; codecs=vp9\", width: 64, height: 36, framerate: 5, bitrate: 1e4 } }).then((m) => postMessage([r.supported, m.smooth, typeof navigator.mediaSession, typeof navigator.vibrate, typeof navigator.getGamepads, typeof navigator.wakeLock].join())))']))); w.onmessage = (e) => said.push(e.data); }",
                 "{\"bitrate\":10000,\"contentType\":\"video/mp4; codecs=\\\"avc1.42E01E\\\"\",\"framerate\":5,\"height\":36,\"width\":640}|true,true,undefined,undefined,undefined,undefined"));
}

// "smooth" is a measurement: each codec that we play has its cost, and both the size and the bits count
void test_codec_speed() {
    for (const media::CodecId codec : {media::CodecId::H264, media::CodecId::Vp9, media::CodecId::Mjpeg}) {
        const VideoWork work{.codec = codec, .valid = true};
        const CodecCost c = measure_cost(work), again = measure_cost(work);
        CHECK(known_cost(work) && c.pixel >= 0 && c.bit >= 0 && c.pixel + c.bit > 0 && c.pixel == again.pixel && c.bit == again.bit);
    }
    const CodecCost e = measure_cost(video_work("video/mp4", true)), none = measure_cost({.codec = media::CodecId::Vp8, .valid = true}); // not played
    CHECK(e.pixel + e.bit > 0 && none.pixel == 0 && none.bit == 0 && !runs_smoothly(none, 1, 1));
    CHECK(video_work("video/webm; codecs=\"vp09.00.10.08\"", false).codec == media::CodecId::Vp9 && !video_work("audio/mpeg", false).valid);
    const CodecCost c{10, 5};
    CHECK(runs_smoothly(c, 5e7, 1e8) && !runs_smoothly(c, 1.1e8, 0) && !runs_smoothly(c, 0, 2.1e8) && !runs_smoothly({}, 1, 1));
    Page p("https://example.com/");
    CHECK(p.says("const enc = (type, v) => navigator.mediaCapabilities.encodingInfo({ type, video: { contentType: 'video/webm; codecs=h264', width: 64, height: 36, bitrate: 1e4, framerate: 5, ...v } }).then((r) => [r.supported, r.smooth, r.powerEfficient, 'keySystemAccess' in r]);"
                 "say(() => enc('record')); say(() => enc('record', { width: 16384, height: 16384, framerate: 240 })); say(() => enc('record', { contentType: 'video/webm; codecs=vp9' })); say(() => enc('webrtc'))",
                 "true,true,false,false|true,false,false,false|false,false,false,false|false,false,false,false"));
}

void test_missing_devices() {
    Page p("https://example.com/");
    CHECK(p.says("say(() => JSON.stringify(navigator.getGamepads())); for (const a of [[200], [[100, 50]], ['x'], [{}], [Symbol()], []]) say(() => navigator.vibrate(...a)); say(() => shape(WakeLock)); say(() => new WakeLock);"
                 "say(() => navigator.wakeLock.request()); say(() => navigator.wakeLock.request('screen')); say(() => navigator.wakeLock.request('x')); say(() => navigator.permissions.query({ name: 'screen-wake-lock' }).then((s) => s.state))",
                 "[]|false|false|false|false|TypeError|TypeError|WakeLock constructor:0c request:0ec|TypeError|NotAllowedError|NotAllowedError|TypeError|denied"));
    p.js.note_user_activation(*p.doc);
    CHECK(p.says("for (const a of [[200], [[]], [0]]) say(() => navigator.vibrate(...a))", "true|true|true"));
    Page open("http://example.com/");
    CHECK(open.says("say(() => ['wakeLock', 'mediaSession', 'mediaCapabilities', 'vibrate'].map((k) => typeof navigator[k]))", "undefined,object,object,function"));
}

void test_refused_requests() {
    Page p("https://example.com/");
    CHECK(p.says("say(() => ['registerProtocolHandler', 'unregisterProtocolHandler', 'requestMediaKeySystemAccess', 'requestMIDIAccess'].map((k) => navigator[k].length + k.slice(0, 4) + Object.keys(Navigator.prototype).includes(k)));"
                 "say(() => ['setAppBadge', 'clearAppBadge'].filter((k) => k in navigator).length)", "2regitrue,2unretrue,2requtrue,0requtrue|0"));
    for (const char* name : {"registerProtocolHandler", "unregisterProtocolHandler"})
        CHECK(p.says(std::string("for (const a of [['web+soup', 'soup?url=%s'], ['WEB+Soup', '/s?%s'], ['mailto', '/m?%s'], ['http', '/%s'], ['mailto:', '/%s'], ['web+', '/%s'], ['web+a1', '/%s'], ['web+a', '/x'], ['web+a', 'http://%s/'],"
                                 "['web+a', 'https://other.example/%s'], ['web+a', 'https://example.com:1/%s'], ['web+a', 'javascript:%s'], ['http', '/x'], [], ['web+a']]) say(() => navigator.") + name + "(...a))",
                     "undefined|undefined|undefined|SecurityError|SecurityError|SecurityError|SecurityError|SyntaxError|SyntaxError|SecurityError|SecurityError|SecurityError|SecurityError|TypeError|TypeError"));
    CHECK(p.says("for (const a of [['com.widevine.alpha', [{}]], ['', [{}]], ['x.y', []], [], ['x.y'], ['x.y', 5], ['x.y', [5]]]) say(() => navigator.requestMediaKeySystemAccess(...a)); say(() => navigator.requestMIDIAccess()); say(() => navigator.requestMIDIAccess(5));"
                 "say(() => navigator.requestMIDIAccess() instanceof Promise)",
                 "NotSupportedError|TypeError|TypeError|TypeError|TypeError|TypeError|TypeError|NotSupportedError|TypeError|true"));
    Page open("http://example.com/");
    CHECK(open.says("say(() => ['registerProtocolHandler', 'unregisterProtocolHandler', 'requestMediaKeySystemAccess', 'requestMIDIAccess'].filter((k) => k in navigator).length)", "0"));
}

// Each window has a navigator and interfaces of its own, also the frames of the origin
void test_navigator_of_frames() {
    Browser b(400, 300, true);
    b.load_html("<iframe id=f srcdoc='<script>var made = navigator.credentials, refused = navigator.credentials.get(); refused.catch((e) => { kind = [e instanceof DOMException, e.name]; }); var kind;"
                "var wrong = []; try { navigator.vibrate(); } catch (e) { wrong.push(e instanceof TypeError); } try { navigator.userActivation.constructor.prototype.isActive; } catch (e) { wrong.push(e instanceof TypeError); }"
                "var mine = [refused instanceof Promise, navigator.getGamepads() instanceof Array, navigator instanceof Navigator, made instanceof CredentialsContainer];</script>'></iframe><iframe id=blank></iframe>",
                Url::parse("https://example.com/dir/page"));
    for (int i = 0; i < 6; ++i) b.tick_frame(true, 0.016f);
    const auto says = [&](const std::string& code, const std::string& want) {
        std::string got, err;
        b.js_engine().eval("said.length = 0; " + code + "; 0", nullptr, &err);
        for (int i = 0; i < 6; ++i) b.tick_frame(true, 0.016f);
        if (err.empty()) b.js_engine().eval("said.join('|')", &got, &err);
        if (got != want || !err.empty()) std::fprintf(stderr, "  got:  %s%s\n  want: %s\n", got.c_str(), err.c_str(), want.c_str());
        return got == want && err.empty();
    };
    b.js_engine().eval(std::string(kSay) + "; var f = document.getElementById('f'), w = f.contentWindow, v = document.getElementById('blank').contentWindow; 0");
    CHECK(says("say(() => w.mine); say(() => w.kind); say(() => w.wrong)", "true,true,true,true|true,NotSupportedError|true,true"));
    CHECK(says("for (const x of [w, v]) say(() => [x.navigator === navigator, x.navigator === x.navigator, x.Navigator === Navigator, x.navigator instanceof x.Navigator, x.navigator instanceof Navigator, Object.keys(x.Navigator.prototype).length === Object.keys(Navigator.prototype).length, x.navigator]);"
               "say(() => v.navigator === w.navigator || v.Navigator === w.Navigator)",
               "false,true,false,true,false,true,[object Navigator]|false,true,false,true,false,true,[object Navigator]|false"));
    CHECK(says("say(() => Object.entries({ storage: 'StorageManager', userActivation: 'UserActivation', credentials: 'CredentialsContainer', mediaSession: 'MediaSession', mediaCapabilities: 'MediaCapabilities', wakeLock: 'WakeLock' })"
               ".filter(([k, c]) => w.navigator[k] === navigator[k] || w.navigator[k] !== w.navigator[k] || w[c] === window[c] || !(w.navigator[k] instanceof w[c])).length);"
               "say(() => ['Credential', 'MediaMetadata', 'ChapterInformation'].filter((c) => typeof w[c] !== 'function' || w[c] === window[c]).length); say(() => structuredClone(w.navigator.storage)); say(() => new w.StorageManager)",
               "0|0|DataCloneError|TypeError"));
    // The state is the one of the window; objects of another window are taken
    CHECK(says("navigator.mediaSession.playbackState = 'playing'; w.navigator.mediaSession.metadata = new MediaMetadata({ title: 'p' });"
               "say(() => [w.navigator.mediaSession.playbackState, navigator.mediaSession.metadata, w.navigator.mediaSession.metadata.title]); say(() => w.navigator.storage.estimate.call(navigator.storage).then((e) => e.quota > 0))", "none,,p|true"));
    // What the page changes is not changed in the frame, and the other way round
    CHECK(says("Navigator.prototype.own = 1; Object.defineProperty(v.Navigator.prototype, 'language', { value: 'xx' }); v.navigator.vibrate = null; say(() => ['own' in navigator, 'own' in w.navigator, navigator.language === w.navigator.language, v.navigator.language, typeof navigator.vibrate])",
               "true,false,true,xx,function"));
    // Without its frame the document is not fully active
    CHECK(says("const c = w.navigator.credentials, l = w.navigator.wakeLock, n = w.navigator; f.remove(); say(() => c.get()); say(() => c.preventSilentAccess()); say(() => l.request()); say(() => [n.userActivation.isActive, n.vibrate(5)]); say(() => navigator.credentials.get())",
               "InvalidStateError|InvalidStateError|InvalidStateError|false,false|NotSupportedError"));
}

} // namespace

void run_navigator_tests() {
    test_secure_context();
    test_storage_manager();
    test_credentials();
    test_user_activation();
    test_storage_access();
    test_media_session();
    test_media_capabilities();
    test_codec_speed();
    test_missing_devices();
    test_refused_requests();
    test_navigator_of_frames();
}
