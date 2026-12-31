// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// brwsr owns the event loop, module loader, fetch and Web APIs. The embedded
// VM has no Node.js reactor, native modules, or additional GC roots.
void JSRuntime::markTier1Roots() {}
void JSRuntime::cleanupTier1() {}
void JSRuntime::runEventLoopTier1() { drainMicrotasks(); }
void JSRuntime::ensureWebFetchTier1() {}
void JSRuntime::ensureWebRound5Globals() {}
void JSRuntime::ensureWebRound6Globals() {}
JSVal JSRuntime::getWebCryptoSubtle() { return JS_UNDEF; }
JSVal JSRuntime::getBuiltinModule(std::string_view) { return JS_UNDEF; }
std::string JSRuntime::resolveModulePathTier1(std::string_view, const std::string&, bool) {
  return {};
}
JSVal JSRuntime::loadModuleTier1(std::string_view, JSObject**, bool) {
  throwTypeError("Node.js modules are unavailable in brwsr");
}
static JSVal makeImportMetaObj(JSRuntime* rt, const std::string&, const std::string&) {
  return fromPtr(TAG_OBJ, rt->newObject(0, nullptr));
}
static JSVal makeTimerHandleObj(JSRuntime*, u32 id) { return fromNum(id); }
