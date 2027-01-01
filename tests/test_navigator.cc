// The interfaces on navigator that are more than names and numbers
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only

#include "browser/browser.h"
#include "core/defaults.h"
#include "html/parser.h"
#include "js/js_engine.h"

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
                 "false|false|quota,usage 0 " + std::to_string(55u << 20)));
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

} // namespace

void run_navigator_tests() {
    test_secure_context();
    test_storage_manager();
    test_credentials();
    test_user_activation();
}
