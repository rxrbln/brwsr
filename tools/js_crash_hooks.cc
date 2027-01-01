// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Instrument fatal VM exits without modifying the rivr submodule.
#include "js_crash_hooks.h"

#include <cstdlib>
#include <iostream>
#include <iterator>

void VmSource::replace_once(const std::string& from, const std::string& to) {
    const auto pos = text.find(from);
    if (pos == std::string::npos || text.find(from, pos + from.size()) != std::string::npos) {
        std::cerr << "Unsupported rivr revision, expected one occurrence of " << from << '\n';
        std::exit(1);
    }
    text.replace(pos, from.size(), to);
}

bool VmSource::replace_optional(const std::string& from, const std::string& to) {
    const auto pos = text.find(from);
    if (pos == std::string::npos) return false;
    if (text.find(from, pos + from.size()) != std::string::npos) {
        std::cerr << "Unsupported rivr revision, ambiguous occurrence of " << from << '\n';
        std::exit(1);
    }
    text.replace(pos, from.size(), to);
    return true;
}

void VmSource::replace_all(const std::string& from, const std::string& to) {
    for (auto pos = text.find(from); pos != std::string::npos; pos = text.find(from, pos + to.size()))
        text.replace(pos, from.size(), to);
}

int main() {
    std::ios::sync_with_stdio(false);
    VmSource js{std::string(std::istreambuf_iterator<char>(std::cin), {})};
    // Fatal throws have no outer error frame. Report before shutdown and exit(1).
    js.replace_once(R"(      fprintf(stderr, "Uncaught %s\n", s.c_str());)", R"(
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
      report_js_error(s.c_str(), stack.c_str(), true);)");
    for (std::string reason : {"Uncaught exception", "Uncaught [exception]"}) {
        const auto statement = "fprintf(stderr, \"" + reason + "\\n\");";
        js.replace_once(statement, statement + "\n      report_js_error(\"" + reason + "\", \"\", true);");
    }
    // Older rivr revisions exited on parser errors; newer ones throw SyntaxError instead.
    const std::string parser = "    exit(1);\n  }\n  void expect(int k)";
    js.replace_optional(parser, "    report_js_error(\"Parser error\", msg, true);\n" + parser);
#ifdef BRWSR_CRASH_CONTEXT
    add_context_hooks(js);
#endif
    std::cout << js.text << std::flush;
    return std::cin.bad() || !std::cout;
}
