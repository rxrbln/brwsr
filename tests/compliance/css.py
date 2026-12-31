# SPDX-License-Identifier: GPL-2.0-only
"""Single-reference, self-contained WPT HTML reftests."""
import re
import subprocess
from concurrent.futures import ThreadPoolExecutor
from html.parser import HTMLParser
from pathlib import Path
from tempfile import TemporaryDirectory

DIRECTORIES = ('css-flexbox', 'css-grid', 'css-position')
HEADER = b'P6\n800 600\n255\n'


class Page(HTMLParser):
    def __init__(self, path):
        super().__init__()
        self.refs = []
        self.reason = None
        source = path.read_bytes().decode('utf8')
        if re.search(r'@import|url\s*\(|\bAhem\b|@font-face', source, re.I):
            self.reason = 'resource or font'
        if re.search(r'reftest-wait|@page\b|@keyframes|\banimation\s*:', source, re.I):
            self.reason = 'timing or print'
        self.feed(source)
        self.close()

    def handle_starttag(self, tag, attrs):
        a = dict(attrs)
        if tag == 'link':
            rel = (a.get('rel') or '').lower().split()
            for kind in ('match', 'mismatch'):
                if kind in rel:
                    self.refs.append((kind, a.get('href')))
            if 'stylesheet' in rel:
                self.reason = 'external stylesheet'
        if tag == 'meta' and (a.get('name') or '').lower() in ('fuzzy', 'dpi'):
            self.reason = 'special comparison'
        if tag == 'meta' and (a.get('name') or '').lower() == 'flags':
            if set((a.get('content') or '').lower().split()) & {'interact', 'paged', 'animated', 'ahem'}:
                self.reason = 'special flags'
        if tag in ('script', 'iframe', 'object', 'embed', 'base', 'img', 'video', 'audio') or any(
                k.startswith('on') or k in ('src', 'srcset') for k in a):
            self.reason = 'script or embedded resource'


def render(browser, path, dest):
    # Bound each renderer independently, including when using worker threads.
    result = subprocess.run(['prlimit', '--as=805306368', '--core=0', '--',
                             browser, '--headless', '--sw', '--size', '800x600',
                             '--dpr', '1', '--dump-ppm', dest, path.as_uri()],
                            capture_output=True, timeout=10, cwd=dest.parent)
    if result.returncode:
        if b'bad_alloc' in result.stderr:
            return 'LIMIT', 'allocation failure under 768 MiB address space limit'
        return ('CRASH' if result.returncode < 0 else 'ERROR',
                f'exit {result.returncode} {result.stderr[:200]!r}')
    data = dest.read_bytes() if dest.exists() else b''
    if not data.startswith(HEADER) or len(data) != len(HEADER) + 800 * 600 * 3:
        return 'ERROR', 'missing or malformed PPM'
    return None, data[len(HEADER):]


def compare(browser, root, path, page, samples):
    if len(page.refs) != 1:
        return 'UNSUPPORTED', 'multiple references'
    kind, href = page.refs[0]
    if not href or '?' in href or '#' in href or ':' in href:
        return 'UNSUPPORTED', 'non-local or parameterized reference'
    ref = (root / href[1:] if href.startswith('/') else path.parent / href).resolve()
    if not ref.is_relative_to(root) or not ref.is_file() or ref.suffix != '.html':
        return 'UNSUPPORTED', 'reference outside HTML subset'
    reference = Page(ref)
    if reference.refs:
        return 'UNSUPPORTED', 'chained reference'
    reason = page.reason or reference.reason
    if reason:
        return 'UNSUPPORTED', reason
    with TemporaryDirectory() as temp:
        images = []
        for p in (path, ref):
            status, data = render(browser, p, Path(temp) / f'{len(images)}.ppm')
            if status:
                return status, data
            images.append(data)
        actual, expected = images
        if actual == expected and actual.count(actual[:3]) == 800 * 600:
            return 'UNSUPPORTED', 'identical solid frames'
        if (actual == expected) == (kind == 'match'):
            return 'PASS', ''
        if samples:
            out = samples / path.relative_to(root)
            out.mkdir(parents=True, exist_ok=True)
            for name, pixels in zip(('actual', 'reference'), images):
                (out / (name + '.ppm')).write_bytes(HEADER + pixels)
            diff = bytes(abs(a - b) for a, b in zip(actual, expected))
            (out / 'diff.ppm').write_bytes(HEADER + diff)
        return 'FAIL', f'{kind} {ref.relative_to(root)}'


def run(browser, root, jobs, samples):
    # Resolve the fixture root as well as references when the cache is symlinked.
    root = root.resolve()

    def check(path):
        page = Page(path)
        if not page.refs:
            return None
        try:
            status, detail = compare(browser, root, path, page, samples)
        except subprocess.TimeoutExpired:
            status, detail = 'TIMEOUT', '10 seconds'
        return path.relative_to(root).parts[1], str(path.relative_to(root)), status, detail

    with ThreadPoolExecutor(jobs) as pool:
        for group in DIRECTORIES:
            paths = sorted((root / 'css' / group).rglob('*.html'))
            yield from filter(None, pool.map(check, paths))
