// Which elements outside of the page live on: a tree stays while a script or the browser can still reach a part of it
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
//
// Included by js_engine.cc only, inside its unnamed namespace. A tree goes from its topmost node through shadow roots,
// template contents and the documents of frames. Its wrappers are weak until one object that stands for a part of it is
// marked; then all are marked, with the listeners, which can lead to further trees.

// Where the tree goes on above the top of a document, shadow root or template content
Node* above(const DomBridge& b, const Node* n) {
    if (n->parent) return n->parent;
    if (n->shadow_host) return n->shadow_host;
    if (n->template_host) return n->template_host;
    if (n->type != NodeType::Document) return nullptr;
    const auto it = b.iframe_root_to_el.find(n->id);
    return it != b.iframe_root_to_el.end() && it->second && it->second->iframe_doc && it->second->iframe_doc->root.get() == n ? it->second : nullptr;
}

bool gc_marked(const JSObject* o) { return (o->flags & GC_PIN) || ObjSlabPool::isMarkedBit(o); }

// Documents of the frames that are shown, and of the frames in those
std::unordered_set<const void*> shown_documents(const DomBridge& b) {
    std::unordered_set<const void*> shown;
    if (!b.doc) return shown;
    shown.insert(b.doc);
    for (bool more = true; more;) {
        more = false;
        for (const auto& [root_id, frame] : b.iframe_root_to_el) {
            if (!frame || frame->id == 0 || !frame->connected || !frame->iframe_doc || !frame->iframe_doc->root || frame->iframe_doc->root->id != root_id) continue;
            if (shown.count(frame->owner_doc)) more |= shown.insert(frame->iframe_doc.get()).second;
        }
    }
    return shown;
}

// True if the node is in the page or in a frame that is shown
struct Shown {
    const Document* page;
    std::unordered_set<const void*> docs;
    bool operator()(const Node* n) const { return n->connected && (n->owner_doc == page || docs.count(n->owner_doc)); }
};

struct RemovedTrees {
    static constexpr uint32_t kEnd = UINT32_MAX;
    struct Tree {
        uint32_t parts = kEnd, listeners = kEnd; // first of each list
        bool reached = false;
    };
    struct Part {
        JSObject* object; // a wrapper, or one such as el.style
        uint32_t next;
    };
    struct Listeners {
        uint32_t nid, next;
    };
    std::vector<Tree> trees;
    std::vector<Part> parts;
    std::vector<Listeners> listeners;
    std::unordered_map<const JSObject*, uint32_t> ranges; // a Range keeps its tree, but the tree does not keep the Range
    std::vector<uint32_t> fresh; // reached, not marked yet
    std::vector<Node*> way;
    const uint64_t round = next_round();

    // Node::gc_tree has the round in its upper half: what earlier collections noted there does not count
    static uint64_t next_round() {
        static std::atomic<uint32_t> last{0};
        return static_cast<uint64_t>(++last) << 32;
    }

    uint32_t find(const DomBridge& b, const Shown& shown, Node* n) {
        way.clear();
        uint32_t tree = 0;
        for (Node* cur = n;;) {
            if ((cur->gc_tree & ~uint64_t{UINT32_MAX}) == round) {
                tree = static_cast<uint32_t>(cur->gc_tree);
                break;
            }
            way.push_back(cur);
            const bool in_page = shown(cur);
            if (Node* up = in_page ? nullptr : above(b, cur)) {
                cur = up;
                continue;
            }
            tree = static_cast<uint32_t>(trees.size());
            trees.emplace_back();
            if (in_page) reach(tree); // the content of a template that is in the page
            break;
        }
        for (Node* cur : way) cur->gc_tree = round | tree;
        return tree;
    }

    void reach(uint32_t tree) {
        if (trees[tree].reached) return;
        trees[tree].reached = true;
        fresh.push_back(tree);
    }
};

void mark_listeners(JSRuntime* rt, const DomBridge& b, uint32_t nid) {
    const auto it = b.listeners_by_node.find(nid);
    if (it == b.listeners_by_node.end()) return;
    for (const auto& [seq, l] : it->second) {
        rt->markVal(l->fn);
        rt->markVal(l->als);
    }
}

// The wrapper of a node that is not in the page any more
void make_loose(DomBridge& b, uint32_t nid) {
    const auto wrapper = b.node_wrappers.find(nid);
    const auto it = wrapper != b.node_wrappers.end() ? b.bound_objects.find(wrapper->second) : b.bound_objects.end();
    if (it == b.bound_objects.end()) return;
    const uint32_t at = it->second.at;
    if (at >= b.page_objects.size() || b.page_objects[at] != wrapper->second) return;
    b.page_objects[at] = b.page_objects.back();
    b.bound_objects.find(b.page_objects[at])->second.at = at;
    b.page_objects.pop_back();
    b.loose_objects.push_back(wrapper->second);
}

// Marks what belongs to the page and sorts the rest by tree, once in each collection. Only objects of trees that are
// not reached have the flag that makes the collector report them
void mark_nodes(JSRuntime* rt, DomBridge& b) {
    if (b.doc)
        for (const uint32_t nid : std::exchange(b.doc->left_page, {})) make_loose(b, nid);
    b.removed_trees = std::make_shared<RemovedTrees>();
    RemovedTrees& t = *b.removed_trees;
    const Shown shown{b.doc, shown_documents(b)};
    const auto node = [&](uint32_t nid) { return b.doc ? b.doc->find_by_node_id(nid) : nullptr; };
    for (JSObject* o : b.page_objects) rt->markObj(o);
    size_t kept = 0;
    for (size_t i = 0; i < b.loose_objects.size(); ++i) {
        JSObject* const o = b.loose_objects[i];
        DomBridge::Binding& bound = b.bound_objects.find(o)->second;
        o->flags &= ~OBJ_HOST;
        Node* n = node(bound.nid);
        if (n && shown(n) && bound.kind == DomBridge::Bound::Node) {
            rt->markObj(o);
            const auto wrapper = b.node_wrappers.find(bound.nid);
            if (n->owner_doc == b.doc && wrapper != b.node_wrappers.end() && wrapper->second == o) {
                n->in_page_objects = true;
                bound.at = static_cast<uint32_t>(b.page_objects.size());
                b.page_objects.push_back(o);
                continue;
            }
        }
        b.loose_objects[kept++] = o;
        if (!n || shown(n)) continue;
        const uint32_t tree = bound.at = t.find(b, shown, n);
        t.parts.push_back({o, std::exchange(t.trees[tree].parts, static_cast<uint32_t>(t.parts.size()))});
        if (gc_marked(o)) t.reach(tree);
        else o->flags |= OBJ_HOST;
    }
    b.loose_objects.resize(kept);
    for (const auto& [o, range] : b.live_ranges) {
        o->flags &= ~OBJ_HOST;
        Node* n = range->start.node();
        if (!n || shown(n)) continue;
        const uint32_t tree = t.find(b, shown, n);
        if (gc_marked(o)) {
            t.reach(tree);
            continue;
        }
        t.ranges.emplace(o, tree);
        o->flags |= OBJ_HOST;
    }
    for (const auto& kv : b.listeners_by_node) {
        Node* n = kv.first == kWinNodeId || kv.first == kDocNodeId ? nullptr : node(kv.first);
        if (!n || shown(n)) {
            mark_listeners(rt, b, kv.first);
            continue;
        }
        const uint32_t tree = t.find(b, shown, n);
        t.listeners.push_back({kv.first, std::exchange(t.trees[tree].listeners, static_cast<uint32_t>(t.listeners.size()))});
    }
    const auto keep = [&](uint32_t nid) {
        Node* n = nid ? node(nid) : nullptr;
        if (n && !shown(n)) t.reach(t.find(b, shown, n));
    };
    keep(b.wrapping_node_id);
    if (b.pointers) for (const auto& kv : *b.pointers) if (const Node* n = kv.second.current) keep(n->id); // "lostpointercapture" is still to come
    if (b.busy_nodes && *b.busy_nodes) {
        std::vector<uint32_t> ids;
        (*b.busy_nodes)(ids);
        for (const uint32_t id : ids) keep(id);
    }
}

// Marks the trees that were reached since the last call; true if there were any
bool mark_reached_trees(JSRuntime* rt, DomBridge& b) {
    if (!b.removed_trees) return false;
    RemovedTrees& t = *b.removed_trees;
    for (const JSObject* o : rt->hostMarked) {
        if (const auto it = b.bound_objects.find(o); it != b.bound_objects.end()) t.reach(it->second.at);
        else if (const auto range = t.ranges.find(o); range != t.ranges.end()) t.reach(range->second);
    }
    rt->hostMarked.clear();
    if (t.fresh.empty()) return false;
    for (const uint32_t tree : std::exchange(t.fresh, {})) {
        for (uint32_t i = t.trees[tree].parts; i != RemovedTrees::kEnd; i = t.parts[i].next) {
            t.parts[i].object->flags &= ~OBJ_HOST;
            rt->markObj(t.parts[i].object);
        }
        for (uint32_t i = t.trees[tree].listeners; i != RemovedTrees::kEnd; i = t.listeners[i].next) mark_listeners(rt, b, t.listeners[i].nid);
    }
    return true;
}
