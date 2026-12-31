# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
"""Select brwsr's embedded VM without rivr's POSIX Node.js CLI and reactor."""
from pathlib import Path
import subprocess
import sys

vm = Path('rivr/examples/vm')
# Preserve typed array properties and captured with environments in the pinned VM.
js = subprocess.check_output(['patch', '--silent', '--fuzz=0', '--reject-file=-', '-o', '-', str(vm / 'jsjit.cc'),
                              '-i', 'windows/rivr/browser-js.patch'], text=True)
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

# forEach captures the iteration bound, but each callback can delete or
# splice the remaining elements. Check the current array before reading.
each = section(js, 'static JSVal natArrForEach(', 'static JSVal natArrIndexOf(')
updated = replace_once(each, '  bool hasHoles = (arr->flags & ARR_SPARSE) != 0;\n', '')
updated = replace_once(updated, 'if (hasHoles && rt->isArrHole(arr, i))',
                       'if (i >= arr->len || ((arr->flags & ARR_SPARSE) && rt->isArrHole(arr, i)))')
js = replace_once(js, each, updated)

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

# Regular expressions have a native compiler independent of the JS tiering flag.
regex_jit = section(js, '    if (jitProg.supported && maxGrps >= ngrps) {', '    if (isPureLit) {')
js = replace_once(js, regex_jit, '#ifndef BRWSR_NO_NATIVE_JIT\n' + regex_jit + '#endif\n')
compile_start = section(js, '[[gnu::cold]] bool JSRuntime::jitCompileBatch(', '\n')
js = replace_once(js, compile_start, compile_start + '\n#ifdef BRWSR_NO_NATIVE_JIT\n  return false;\n#endif')
# The existing --stats flag prints compilation details. Trace the first
# completed native invocation as well so code generation and execution are
# independently observable with BRWSR_JIT_STATS=1.
js = replace_once(js, 'stats = false;', 'stats = std::getenv("BRWSR_JIT_STATS") != nullptr;')
js = replace_once(js, 'size_t jitCompiles = 0;', 'size_t jitCompiles = 0; bool reportedNative = false;')
for call in ('proto->jitEntry(this, cl, thisVal, args, argc)', 'it->second(this, cl, thisVal, locCopy.data())'):
    statement = f'JSVal r = {call};'
    js = replace_once(js, statement, statement + r"""
      if (stats && !reportedNative) {
        reportedNative = true;
        fprintf(stderr, "[brwsr] completed native rivr JS call (%s): %s\n", hostTarget(), proto->name.c_str());
      }""")

out = Path(sys.argv[1])
slab = (vm / 'vm_slab.h').read_text()
slab = replace_once(slab, 'std::free(h);', '_aligned_free(h);')
slab = replace_once(slab, 'posix_memalign(&raw, ALIGN, ALIGN) != 0 || !raw',
                    '!(raw = _aligned_malloc(ALIGN, ALIGN))')
(out.parent / 'vm_slab.h').write_text('#include <malloc.h>\n' + slab)
regex = replace_once((vm / 'vm_regex_jit.h').read_text(), '= &std::memchr;', '= &vmReHostMemchr;')
(out.parent / 'vm_regex_jit.h').write_text(regex)
# Keep the VM's stack guard on Windows 8 and later.
jit = (vm / 'vm_jit.h').read_text()
jit = replace_once(jit, 'inline uintptr_t vmGetStackLimit(size_t reserveBytes = 512u * 1024u) {', """
extern "C" __declspec(dllimport) void __stdcall GetCurrentThreadStackLimits(uintptr_t*, uintptr_t*);
inline uintptr_t vmGetStackLimit(size_t reserveBytes = 512u * 1024u) {
  uintptr_t low = 0, high = 0;
  GetCurrentThreadStackLimits(&low, &high);
  return low + std::min(reserveBytes, (high - low) / 4);
""")
(out.parent / 'vm_jit.h').write_text(jit)
out.write_text(js)
