#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run pinned Stage 1 fixtures with one isolated process per input."""
import argparse
from collections import Counter, defaultdict
import json
from pathlib import Path
import re
import subprocess
import sys
from tempfile import TemporaryDirectory

import css

WPT = '70b4854e7f37705a169be05bd59b816d4fc5aeaa'
HTML5LIB = 'c5495c539ca8a79c3c5107f5f14010bcff9a35d5'
TREE = 'html/syntax/parsing/resources'
URL = 'url/resources/urltestdata.json'


def checkout(path, repo, revision, folders):
    def git(*args, cwd=path):
        return subprocess.check_output(['git', '-C', cwd, *args], text=True).strip()

    if not path.exists():
        with TemporaryDirectory(dir=path.parent) as temp:
            git('init', '-q', cwd=temp)
            git('remote', 'add', 'origin', 'https://github.com/' + repo + '.git', cwd=temp)
            git('sparse-checkout', 'set', *folders, cwd=temp)
            git('fetch', '--depth=1', '--filter=blob:none', 'origin', revision, cwd=temp)
            git('checkout', '-q', '--detach', revision, cwd=temp)
            Path(temp).rename(path)
    if git('rev-parse', 'HEAD') != revision or git('status', '--porcelain'):
        sys.exit(f'Expected clean {revision} in {path}. Move it aside to fetch again.')
    for folder in folders:
        if not (path / folder).is_dir():
            sys.exit(f'Missing suite directory {path / folder}')


def unhex(s):
    return bytes.fromhex(s).decode('utf8', 'backslashreplace')


def tokens(output):
    result = []
    for line in output.decode('ascii').splitlines():
        kind, data, *rest = line.split('\t')
        data = unhex(data)
        if kind == 'Character' and result and result[-1][0] == kind:
            result[-1][1] += data
            continue
        token = [kind, data]
        if kind == 'DOCTYPE':
            pub, sys_id, correct = rest
            token = [kind, data or None, None if pub == '-' else unhex(pub),
                     None if sys_id == '-' else unhex(sys_id), correct == '1']
        elif kind == 'StartTag':
            token.append({unhex(k): unhex(v) for k, v in zip(rest[1::2], rest[2::2])})
            if rest[0] == '1':
                token.append(True)
        result.append(token)
    return result


def probe(binary, mode, source, arg, expected):
    try:
        data = source.encode()
    except UnicodeEncodeError:
        return 'UNSUPPORTED', 'unpaired surrogate'
    try:
        p = subprocess.run([binary, mode] + ([] if arg is None else [arg]),
                           input=data, capture_output=True, timeout=3)
    except subprocess.TimeoutExpired:
        return 'TIMEOUT', '3 seconds'
    if p.returncode:
        return ('CRASH' if p.returncode < 0 else 'ERROR', f'exit {p.returncode}')
    if mode == 'url':
        actual = None
        if p.stdout:
            _, href, origin = p.stdout.decode().split('\t')
            actual = {'href': unhex(href), 'origin': unhex(origin)}
            if expected and 'origin' not in expected:
                del actual['origin']
    elif mode == 'tokenizer':
        actual = tokens(p.stdout)
    else:
        actual = p.stdout.decode('utf8', 'backslashreplace')
    if actual == expected:
        return 'PASS', ''
    return 'FAIL', {'expected': expected, 'actual': actual}


def urls(binary, path):
    for i, case in enumerate(json.loads(path.read_bytes())):
        if isinstance(case, str):
            continue
        expected = None if case.get('failure') else {
            k: case[k] for k in ('href', 'origin') if k in case}
        yield 'url', f'{path.name}[{i}]', *probe(binary, 'url', case['input'], case['base'], expected)


def unescape(value):
    if isinstance(value, str):
        return re.sub(r'\\u([0-9a-fA-F]{4})', lambda m: chr(int(m[1], 16)), value)
    if isinstance(value, list):
        return [unescape(item) for item in value]
    if isinstance(value, dict):
        return {unescape(k): unescape(v) for k, v in value.items()}
    return value


def tokenizer(binary, folder):
    for path in sorted(folder.glob('*.test')):
        for i, case in enumerate(json.loads(path.read_bytes()).get('tests', [])):
            if case.get('doubleEscaped'):
                case = unescape(case)
            for state in case.get('initialStates', ['Data state']):
                name = f'{path.name}[{i}] {state}'
                if state != 'Data state':
                    yield 'tokenizer', name, 'UNSUPPORTED', state
                else:
                    yield 'tokenizer', name, *probe(binary, 'tokenizer', case['input'], None, case['output'])


def trees(binary, folder):
    for path in sorted(folder.glob('*.dat')):
        # Preserve embedded CR, LF, NUL and spaces in both input and expected tree.
        contents = path.read_bytes().decode()
        for i, case in enumerate(re.split(r'^#data\n', contents, flags=re.M)[1:]):
            source, rest = re.split(r'^#errors\n', case, maxsplit=1, flags=re.M)
            source = source.removesuffix('\n')
            flags, expected = ('\n' + rest).split('\n#document\n', 1)
            expected = expected.split('\n\n#description\n', 1)[0]
            context = re.search(r'^#document-fragment\n([^\n]+)', flags, re.M)
            arg = context[1] if context else None
            name = f'{path.name}[{i}]'
            if '#script-on' in flags or (arg and ' ' in arg):
                yield 'tree', name, 'UNSUPPORTED', 'script-on or foreign context'
            else:
                want = expected.rstrip('\n') + '\n' if expected.strip('\n') else ''
                yield 'tree', name, *probe(binary, 'tree', source, arg, want)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('suite', choices=('compliance', 'url', 'html', 'css'))
    parser.add_argument('--build', type=Path, default=Path('build'))
    parser.add_argument('--jobs', type=int, default=2)
    parser.add_argument('--save-images', action='store_true')
    parser.add_argument('--compare', type=Path, help='compare with a previous JSON report')
    parser.add_argument('--strict', action='store_true')
    args = parser.parse_args()
    baseline = json.loads(args.compare.read_bytes()) if args.compare else None
    if baseline and (baseline['wpt'], baseline['html5lib']) != (WPT, HTML5LIB):
        sys.exit('Cannot compare different fixture revisions')
    build = args.build.resolve()
    cache = build / 'compliance'
    cache.mkdir(exist_ok=True)
    wpt = cache / 'wpt'
    lib = cache / 'html5lib'
    binary = build / 'compliance-probe'
    checkout(wpt, 'web-platform-tests/wpt', WPT,
             ['html/syntax/parsing', 'url/resources', 'css/reference', *['css/' + d for d in css.DIRECTORIES]])
    groups = []
    if args.suite in ('compliance', 'url'):
        groups.append(urls(binary, wpt / URL))
    if args.suite in ('compliance', 'html'):
        checkout(lib, 'html5lib/html5lib-tests', HTML5LIB, ['tokenizer'])
        groups.extend([tokenizer(binary, lib / 'tokenizer'), trees(binary, wpt / TREE)])
    if args.suite in ('compliance', 'css'):
        groups.append(css.run(build / 'brwsr', wpt, args.jobs,
                              cache / 'images' if args.save_images else None))
    results = []
    counts = defaultdict(Counter)
    for group in groups:
        before = len(results)
        for suite, name, status, detail in group:
            counts[suite][status] += 1
            results.append(dict(suite=suite, name=name, status=status, detail=detail))
        if len(results) == before:
            sys.exit('Empty test suite')
        for name in dict.fromkeys(row['suite'] for row in results[before:]):
            c = counts[name]
            total = sum(c.values())
            print(f"{name:14} {c['PASS']:5}/{total} passed ({c['PASS']/total:.1%})",
                  ' '.join(f'{k}={v}' for k, v in sorted(c.items()) if k != 'PASS'), flush=True)
    report = cache / (args.suite + '.json')
    revision = subprocess.check_output(['git', 'rev-parse', 'HEAD'], text=True).strip()
    data = dict(brwsr=revision, wpt=WPT, html5lib=HTML5LIB, counts=counts, cases=results)
    report.write_text(json.dumps(data, indent=2) + '\n')
    print(report)
    if baseline:
        old = {(r['suite'], r['name']): r['status'] for r in baseline['cases']}
        new = {(r['suite'], r['name']): r['status'] for r in results}
        if old.keys() != new.keys():
            sys.exit('Cannot compare different case sets')
        gains = [key for key in new if old[key] != 'PASS' and new[key] == 'PASS']
        losses = [key for key in new if old[key] == 'PASS' and new[key] != 'PASS']
        print(f'{len(gains)} new passes, {len(losses)} regressions')
        for suite, name in losses:
            print('Regression', suite, name, new[suite, name])
        if losses:
            return 1
    bad = {'ERROR', 'CRASH', 'TIMEOUT', 'LIMIT'}
    if args.strict:
        bad.add('FAIL')
    return int(any(bad.intersection(c) for c in counts.values()))


if __name__ == '__main__':
    sys.exit(main())
