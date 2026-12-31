# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
"""Select brwsr's embedded VM without rivr's POSIX Node.js CLI and reactor."""
from pathlib import Path
import sys

vm = Path('rivr/examples/vm')
js = (vm / 'jsjit.cc').read_text()
tier = (vm / 'js_node_tier1.h').read_text()


def section(source, first, stop):
    start = source.index(first)
    return source[start:source.index(stop, start)]


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Unsupported rivr revision: expected one occurrence of {old!r}")
    return source.replace(old, new)


for header in ('arpa/inet.h', 'netdb.h', 'netinet/in.h', 'poll.h', 'pwd.h',
               'sys/socket.h', 'sys/utsname.h', 'sys/wait.h'):
    js = js.replace(f'#include <{header}>\n', '')
for first, stop in (
    ('// --- Node.js path module', 'static JSVal natGlobalGet('),
    ('// --- Node.js process global', '// --- Node.js EventEmitter'),
    ('// --- Node.js os (', '// --- eval, new Function'),
    ('  if (enableNodeHostAPIs) {\n    // Live Proxy-backed process.env', '  initTier1Builtins();'),
    ('JSVal JSRuntime::getTcpNative()', 'void JSRuntime::ensureWebStreams()'),
    ('JSVal JSRuntime::getBuiltinModule(', '// --- Host Callbacks Exposed'),
):
    js = js.replace(section(js, first, stop), '')

# A chain of short promise callbacks can continuously queue more work
# without hitting a bytecode loop check. Yield between jobs, keeping the
# remaining queue intact for the next browser checkpoint.
drain_start = js.index('void JSRuntime::drainMicrotasks() {')
loop = '  while (!nextTicks.empty() || !microtasks.empty()) {'
before = js.index(loop, drain_start)
js = js[:before] + """  const double sliceEnd = vmNowMs() + 50.0;
  unsigned jobs = 0;
  while (!nextTicks.empty() || !microtasks.empty()) {
    if (jobs++ && (vmNowMs() >= sliceEnd ||
                   (execDeadlineMs > 0 && vmNowMs() >= execDeadlineMs)))
      break;""" + js[before + len(loop):]

# Keep Unicode handling, stack traces, and the live ESM export intrinsic.
helpers = section(tier, '// --- UTF-16 Code-Unit Helpers', '// --- OpenSSL 3 Dynamic Bridge')
init = section(tier, 'void JSRuntime::initTier1Builtins()', '  if (enableNodeHostAPIs) {')
init = replace_once(init, '  if (enableNodeHostAPIs)\n    std::signal(SIGPIPE, SIG_IGN);', '')
init += '  gcEnabled = prevGc;\n}\n'
js = js.replace('#include "examples/vm/js_node_tier1.h"',
                helpers + init + '#include "browser_runtime.h"')
# The embedded browser has no POSIX reactor or Tier1State instance.
posix_cleanup = section(js, 'static bool hostHasOpenSSL()', 'JSRuntime::StrUtf16Info&')
js = replace_once(js, posix_cleanup, 'void JSRuntime::safeCleanupTier1() {}\n\n')
if 'localtime_r(&tt, &lt)' in js:
    js = js.replace('localtime_r(&tt, &lt)', 'localtime_s(&lt, &tt) == 0')
js = js[:js.index('// --- Built-in Verification Suite')]
# Fatal throws have no outer error frame. Report before shutdown and exit(1).
js = replace_once(js, '      fprintf(stderr, "Uncaught %s\\n", s.c_str());', r"""
      fprintf(stderr, "Uncaught %s\n", s.c_str());
      std::string stack = formatStack("Uncaught", s);
      if (isTag(v, TAG_OBJ)) {
        // Never invoke getters or proxy traps during fatal reporting.
        JSObject* obj = asPtr<JSObject>(v);
        if (!(obj->flags & (OBJ_DICT | OBJ_PROXY | OBJ_HAS_ACC))) {
          u32 slot = shapes[obj->shapeId].propSlot.find(propStack);
          if (slot != SmallU32Map::EMPTY && isTag(obj->slots[slot], TAG_STR))
            stack = toString(obj->slots[slot]);
        }
      }
      report_windows_js_error(s.c_str(), stack.c_str(), true);""")
for reason in ('Uncaught exception', 'Uncaught [exception]'):
    statement = f'fprintf(stderr, "{reason}\\n");'
    js = replace_once(js, statement, statement + f'\n      report_windows_js_error("{reason}", "", true);')
js = replace_once(js, '    exit(1);\n  }\n  void expect(int k)',
                  '    report_windows_js_error("Parser error", msg, true);\n    exit(1);\n  }\n  void expect(int k)')

# Trace the first completed native invocation when BRWSR_JIT_STATS=1 is set so
# code generation and execution are independently observable.
js = replace_once(js, 'stats = std::getenv("BRWSR_JIT_STATS") != nullptr;',
                  'stats = std::getenv("BRWSR_JIT_STATS") != nullptr;\n  bool reportedNative = false;')
for call in ('proto->jitEntry(this, cl, thisVal, args, argc)', 'it->second(this, cl, thisVal, locCopy.data())'):
    statement = f'JSVal r = {call};'
    js = replace_once(js, statement, statement + r"""
      if (stats && !reportedNative) {
        reportedNative = true;
        fprintf(stderr, "[brwsr] completed native rivr JS call (%s): %s\n", hostTarget(), proto->name.c_str());
      }""")

out = Path(sys.argv[1])
out.write_text(js)
