"""Run with python3 tests/crash_report.py [path-to-JS-enabled-brwsr]."""
# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
import os
from pathlib import Path
import re
import resource
import signal
import subprocess
import sys
import tempfile

resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
with tempfile.TemporaryDirectory() as tmp:
    probe = Path(tmp) / 'probe'
    log = Path(tmp) / 'report'
    env = dict(os.environ, BRWSR_CRASH_LOG=str(log))
    subprocess.run([os.environ.get('CXX', 'c++'), '-std=c++20', '-O2', '-g',
                    '-fno-omit-frame-pointer', '-Isrc', 'tests/crash_probe.cc',
                    'src/platform/crash_report.cc', '-o', probe], check=True)
    result = subprocess.run([probe], env=env)
    assert result.returncode == -signal.SIGSEGV, result
    report = log.read_text()
    assert report.count(' js probe\nfirst\nsecond\nthird\n') == 100
    assert ' fatal-js last\nfatal frame' in report
    assert log.stat().st_mode & 0o077 == 0
    native = report.splitlines()[-1]
    assert ' signal=11 ' in native and ' fault=0x0 ' in native, native
    if os.uname().machine in ('x86_64', 'i686', 'aarch64'):
        fields = dict(re.findall(r'(\w+)=(0x[0-9a-f]+)', native))
        assert ' caller=' in native, native
        address = int(fields['pc'], 16) - int(fields['bias'], 16)
        decoded = subprocess.check_output(['addr2line', '-e', probe, hex(address)], text=True)
        assert 'crash_probe.cc:' in decoded, decoded
    log.unlink()
    result = subprocess.run([probe], env=dict(env, BRWSR_CRASH_LOG=''))
    assert result.returncode == -signal.SIGSEGV and not log.exists()
    if len(sys.argv) > 1:
        script = 'function a(){throw Error("probe")} function b(){a()} function c(){b()} c()'
        result = subprocess.run([sys.argv[1], '--headless', '--eval', script, 'about:blank'],
                                env=env, capture_output=True, text=True, timeout=30)
        report = log.read_text()
        assert 'Error: probe' in report and 'at c (' in report, report
        assert 'at c (' not in result.stderr, result.stderr
