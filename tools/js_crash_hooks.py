# Copyright (C) 2026 René Rebe <rene@exactco.de>
# SPDX-License-Identifier: GPL-2.0-only
"""Instrument fatal VM exits without modifying the rivr submodule."""
from pathlib import Path
import sys


def replace_once(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Unsupported rivr revision: expected one occurrence of {old!r}")
    return source.replace(old, new)


def add_crash_hooks(js):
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
      report_js_error(s.c_str(), stack.c_str(), true);""")
    for reason in ('Uncaught exception', 'Uncaught [exception]'):
        statement = f'fprintf(stderr, "{reason}\\n");'
        js = replace_once(js, statement, statement + f'\n      report_js_error("{reason}", "", true);')
    js = replace_once(js, '    exit(1);\n  }\n  void expect(int k)',
                      '    report_js_error("Parser error", msg, true);\n    exit(1);\n  }\n  void expect(int k)')
    if Path(__file__).with_name("js_crash_context.py").is_file():
        from js_crash_context import add_context_hooks
        js = add_context_hooks(js, replace_once)
    return js


if __name__ == "__main__":
    Path(sys.argv[2]).write_text(add_crash_hooks(Path(sys.argv[1]).read_text()))
