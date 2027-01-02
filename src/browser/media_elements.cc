// What <audio> and <video> do and tell their page (HTML 4.8.11). All of it happens in tasks of one queue
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
#include "browser/browser.h"
#include "browser/page_loads.h"
#include "core/bytes.h"
#include "core/str.h"
#include "media/media_types.h"
#include "net/security.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <limits>

namespace brwsr {

namespace {

constexpr int64_t kHeadlessLoadsMs = 4000; // there each load waits for its data

bool has_own_source(const Node& n) { return n.has_attr("src"); }

bool has_source(const Node& n) {
    return has_own_source(n) || std::any_of(n.children.begin(), n.children.end(), [](const auto& c) { return c->is_element() && c->tag == "source"; });
}

bool wants_no_preload(const Node& n) { return ascii_ieq(trim_view(n.attr("preload")), "none"); }

std::string number_text(auto v) {
    char buf[64];
    return std::string(buf, std::to_chars(buf, buf + sizeof(buf), v).ptr);
}

bool same_number(double a, double b) { return a == b || (std::isnan(a) && std::isnan(b)); }

void take_media(std::vector<NodeRef>& from, std::vector<NodeRef>& to) {
    to.insert(to.end(), from.begin(), from.end());
    from.clear();
}

} // namespace

MediaElementPlayer* Page::player_of(const Node* n) const {
    const auto it = n ? _media_players.find(n->id) : _media_players.end();
    return it != _media_players.end() ? it->second.get() : nullptr;
}

void Page::tell_media(const NodeRef& n, const char* type) { _media_tasks.push_back({n, MediaTask::Kind::Tell, type}); }

void Page::settle_plays(const NodeRef& n, const char* type, const char* error) {
    _media_tasks.push_back({n, MediaTask::Kind::Settle, type, error, _plays});
}

void Page::drop_media_tasks(const Node& n, MediaTask::Kind kind) {
    std::erase_if(_media_tasks, [&](const MediaTask& t) { return t.node == &n && t.kind == kind; });
}

// Those that are there now: what their handlers cause comes after other tasks
void Page::run_media_tasks() {
    take_media_sources();
    if (_in_media_task) return;
    _in_media_task = true;
    const int64_t deadline = _headless ? mono_ms() + kHeadlessLoadsMs : 0;
    std::vector<MediaTask> later;
    for (size_t left = _media_tasks.size(); left-- && !_media_tasks.empty();) {
        MediaTask task = std::move(_media_tasks.front());
        _media_tasks.pop_front();
        MediaElementPlayer* const mp = task.node ? player_of(task.node) : nullptr;
        switch (task.kind) {
        case MediaTask::Kind::Tell:
            if (task.node) _js.dispatch_event(task.node, task.type);
            break;
        case MediaTask::Kind::Settle:
            if (task.node && task.type) _js.dispatch_event(task.node, task.type);
            if (task.node) _js.settle_play(task.node, task.error, task.plays);
            break;
        case MediaTask::Kind::Select:
            if (mp) select_source(task.node, *mp);
            break;
        case MediaTask::Kind::Load:
            if (!mp) break;
            if ((deadline && mono_ms() >= deadline) || (!_initial_load_done && initial_load_elapsed_ms() >= kInitialLoadTotalBudgetMs)) {
                later.push_back(std::move(task));
                break;
            }
            load_media_element(task.node, !_headless);
            note_media(task.node);
            break;
        case MediaTask::Kind::Seek:
            if (!mp || !mp->seeking) break;
            mp->seek(mp->seek_to, task.node);
            mp->seek_waits = true;
            if (_doc) _doc->dirty_paint = true;
            note_media(task.node);
            break;
        }
    }
    for (MediaTask& t : later) _media_tasks.push_back(std::move(t));
    _in_media_task = false;
}

// "If a src attribute of a media element is set or changed, the user agent must invoke the media element load algorithm"
void Page::take_media_sources() {
    if (!_doc) return;
    for (const ResourceScope& scope : resource_scopes())
        for (const NodeRef& n : std::exchange(scope.doc->media_sources, {}))
            if (n && has_own_source(*n)) reset_media(n);
}

// The media element load algorithm
void Page::reset_media(const NodeRef& n, bool asked) {
    MediaElementPlayer* mp = ensure_media_player(n);
    if (!mp) return;
    std::vector<MediaTask> settled;
    std::erase_if(_media_tasks, [&](const MediaTask& t) {
        if (t.node != n) return false;
        if (t.kind == MediaTask::Kind::Settle) settled.push_back(t);
        return true;
    });
    for (const MediaTask& t : settled) _js.settle_play(n, t.error, t.plays);
    _js.settle_play(n, "AbortError", _plays);
    if (!(mp = ensure_media_player(n))) return;
    if (mp->mse_mode()) _js.detach_media_source(*n);
    const int network = mp->selecting ? 3 : mp->network_state;
    if (network != 0) {
        if (network != 3) tell_media(n, "abort");
        tell_media(n, "emptied");
        if (mp->current_time > 0.0) tell_media(n, "timeupdate");
        mp->seek_to = 0.0; // before the first load it is the place to start from
    }
    mp->pause();
    if (mp->playback_rate != mp->default_rate) {
        mp->playback_rate = mp->default_rate;
        tell_media(n, "ratechange");
    }
    mp->clear();
    mp->failed_sources.clear();
    mp->sources_told = 0;
    mp->told = {};
    mp->played.clear();
    n->media_ui.captions.clear();
    mp->cues_at = -1.0;
    mp->seeking = mp->seek_waits = false;
    mp->autoplays = true;
    mp->asked_to_load = asked;
    mp->blob.reset();
    // Its address may be given back right after this
    if (const std::string_view src = trim_view(n->attr("src")); ascii_istarts_with(src, "blob:")) mp->blob = _js.read_blob(node_document_id(*n), std::string(src));
    choose_source(n, *mp);
}

void Page::choose_source(const NodeRef& n, MediaElementPlayer& mp) {
    mp.selecting = true;
    _media_tasks.push_back({n, MediaTask::Kind::Select});
}

// The resource selection algorithm
void Page::select_source(const NodeRef& n, MediaElementPlayer& mp) {
    if (!std::exchange(mp.selecting, false)) return;
    if (const auto stream = _attached_streams.find(n->id); stream != _attached_streams.end()) {
        mp.network_state = 2;
        tell_media(n, "loadstart");
        return start_stream(n, mp, stream->second);
    }
    if (!has_source(*n)) {
        mp.network_state = 0;
        return;
    }
    const bool held = wants_no_preload(*n) && !mp.play_waiting && !mp.asked_to_load && !n->has_attr("autoplay");
    std::string mime_hint;
    const Url base = document_base(*n);
    const std::string raw = media_source(*n, mp, base, mime_hint);
    tell_media(n, "loadstart");
    if (raw.empty()) {
        mp.network_state = 3;
        return note_media(n);
    }
    mp.current_src = Url::resolve(base, raw).str();
    if (held) { // "waiting state": it has chosen what it will play and asks for nothing
        mp.network_state = 1;
        return tell_media(n, "suspend");
    }
    mp.network_state = 2;
    _media_tasks.push_back({n, MediaTask::Kind::Load});
}

// An element that came into a document, got a <source> or another `preload`
void Page::consider_media(const NodeRef& n) {
    if (n->has_attr("controls")) n->media_ui.has_controls = true;
    if (!has_source(*n)) return;
    MediaElementPlayer* mp = ensure_media_player(n);
    if (!mp || mp->selecting) return;
    const bool held = mp->network_state == 1 && mp->ready_state == 0, waits = mp->network_state == 3 && !has_own_source(*n);
    if (mp->network_state == 0) return choose_source(n, *mp);
    if (waits || (held && !wants_no_preload(*n))) {
        mp->network_state = 2;
        _media_tasks.push_back({n, MediaTask::Kind::Load});
    }
}

// What changed since it was last looked at becomes events
void Page::note_media(const NodeRef& n) {
    MediaElementPlayer* mp = player_of(n);
    if (!mp || mp->selecting) return;
    for (; mp->sources_told < mp->failed_sources.size(); ++mp->sources_told) { // each <source> gets the error of its address
        const std::string& url = mp->failed_sources[mp->sources_told];
        const Url base = document_base(*n);
        const auto source = std::find_if(n->children.begin(), n->children.end(), [&](const auto& c) { return c->tag == "source" && c->has_attr("src") && Url::resolve(base, c->attr("src")).str() == url; });
        if (source != n->children.end()) tell_media(NodeRef(source->get()), "error");
    }
    if (mp->network_state == 3) {
        if (!has_own_source(*n) || std::exchange(mp->error_sent, true)) return;
        mp->play_waiting = false;
        return settle_plays(n, "error", "NotSupportedError");
    }
    if (mp->ready_state == 0) return;
    auto& told = mp->told;
    const double duration = mp->duration > 0.0 ? mp->duration : std::numeric_limits<double>::quiet_NaN();
    if (!same_number(std::exchange(told.duration, duration), duration)) tell_media(n, "durationchange");
    if (mp->video_width && (mp->video_width != told.width || mp->video_height != told.height)) {
        told.width = mp->video_width;
        told.height = mp->video_height;
        tell_media(n, "resize");
        if (_doc) _doc->dirty_layout = _doc->dirty_paint = true;
    }
    if (!std::exchange(told.metadata, true)) {
        tell_media(n, "loadedmetadata");
        if (mp->seek_to > 0.0) seek_media(n, mp->seek_to);
    }
    if (mp->network_state != 1) told.idle = false;
    else if (!std::exchange(told.idle, true)) {
        tell_media(n, "progress");
        tell_media(n, "suspend");
    }
    if (mp->seeking) {
        if (!mp->seek_waits || mp->ready_now() < 2) return;
        mp->seeking = mp->seek_waits = false;
        mp->seek_to = 0.0;
        tell_media(n, "timeupdate");
        tell_media(n, "seeked");
    }
    const int ready = mp->ready_now(), before = std::exchange(told.ready, ready);
    if (ready == before) return;
    if (ready < 3) {
        if (before >= 3 && !mp->paused) {
            tell_media(n, "timeupdate");
            tell_media(n, "waiting");
        }
    }
    if (ready >= 2 && !std::exchange(told.data, true)) tell_media(n, "loadeddata");
    if (ready >= 3 && before < 3) {
        tell_media(n, "canplay");
        if (mp->play_waiting) mp->play();
        if (!mp->paused) settle_plays(n, "playing");
    }
    if (ready == 4) {
        tell_media(n, "canplaythrough");
        if (mp->autoplays && mp->paused && n->has_attr("autoplay")) {
            mp->play();
            tell_media(n, "play");
            settle_plays(n, "playing");
        }
    }
    mp->sync_node_ui(n);
}

// False: nothing it has can be played
bool Page::play_media(const NodeRef& n) {
    MediaElementPlayer* mp = ensure_media_player(n);
    if (!mp) return false;
    if (!mp->selecting && mp->network_state == 3 && has_own_source(*n)) return false;
    ++_plays;
    mp->autoplays = false;
    const bool was_paused = mp->paused && !mp->play_waiting;
    if (mp->ended && !mp->seeking) seek_media(n, 0.0);
    const bool ready = told_ready(*mp) >= 3;
    if (was_paused) {
        tell_media(n, "play");
        if (ready) mp->play();
        else mp->play_waiting = true;
        if (!ready) tell_media(n, "waiting");
    }
    if (ready) settle_plays(n, was_paused ? "playing" : nullptr);
    if (!mp->selecting && mp->network_state == 0) choose_source(n, *mp);
    else if (!mp->selecting && mp->network_state == 1 && mp->ready_state == 0) { // it was held back
        mp->network_state = 2;
        _media_tasks.push_back({n, MediaTask::Kind::Load});
    }
    mp->sync_node_ui(n);
    if (_doc) _doc->dirty_paint = true;
    return true;
}

void Page::pause_media(const NodeRef& n) {
    MediaElementPlayer* mp = ensure_media_player(n);
    if (!mp) return;
    mp->autoplays = false;
    if (mp->paused && !mp->play_waiting) return;
    mp->pause();
    mp->sync_node_ui(n);
    if (_doc) _doc->dirty_paint = true;
    tell_media(n, "timeupdate");
    settle_plays(n, "pause", "AbortError");
}

// The user starts or pauses it
void Page::toggle_playback(const NodeRef& n) {
    const MediaElementPlayer* mp = ensure_media_player(n);
    if (!mp) return;
    if (mp->paused && !mp->play_waiting) play_media(n);
    else pause_media(n);
}

int Page::told_ready(const MediaElementPlayer& mp) { return mp.selecting ? 0 : mp.seeking ? std::min(mp.ready_state, 1) : mp.ready_now(); }

// "Seek": the last of several that come together is the one that is done
void Page::seek_media(const NodeRef& n, double seconds) {
    MediaElementPlayer* mp = ensure_media_player(n);
    if (!mp) return;
    if (mp->selecting || mp->ready_state == 0) {
        mp->seek_to = std::max(0.0, seconds);
        return;
    }
    mp->seek_to = std::clamp(seconds, 0.0, mp->duration > 0.0 ? mp->duration : 0.0);
    mp->ended = false;
    mp->seek_waits = false;
    drop_media_tasks(*n, MediaTask::Kind::Seek);
    mp->seeking = true;
    tell_media(n, "seeking");
    if (std::exchange(mp->told.ready, 1) >= 3 && !mp->paused) tell_media(n, "waiting");
    _media_tasks.push_back({n, MediaTask::Kind::Seek});
}

MediaElementPlayer* Page::ensure_media_player(Node* node) {
    if (!node || !node->is_element() || (node->tag != "audio" && node->tag != "video")) return nullptr;
    auto& slot = _media_players[node->id];
    if (!slot) {
        slot = std::make_unique<MediaElementPlayer>();
        slot->muted = node->has_attr("muted");
        slot->loop = node->has_attr("loop");
    }
    return slot.get();
}

// What the element plays: its src or the first <source> that may work
std::string Page::media_source(const Node& node, const MediaElementPlayer& player, const Url& base, std::string& mime_hint) const {
    if (has_own_source(node)) return std::string(trim_view(node.attr("src")));
    const auto& failed = player.failed_sources;
    for (const auto& ch : node.children) {
        if (!ch->is_element() || ch->tag != "source" || !ch->has_attr("src")) continue;
        const std::string_view type = trim_view(ch->attr("type"));
        if (!type.empty() && play_support(type) == MediaSupport::No) continue;
        if (std::find(failed.begin(), failed.end(), Url::resolve(base, ch->attr("src")).str()) != failed.end()) continue;
        if (mime_hint.empty()) mime_hint = std::string(type);
        return std::string(ch->attr("src"));
    }
    return {};
}

// The resource fetch algorithm
void Page::load_media_element(const NodeRef& node, bool allow_async) {
    MediaElementPlayer* mp = ensure_media_player(node);
    if (!mp) return;
    std::string mime_hint(node->attr("type"));
    const bool from_list = !has_own_source(*node);
    const Url base = !node->owner_doc || node->owner_doc == _doc.get() ? base_url() : document_base(*node);
    const std::string raw = media_source(*node, *mp, base, mime_hint);
    if (raw.empty()) {
        mp->network_state = 3; // it waits for another <source>
        return;
    }
    const uint32_t client_id = node_document_id(*node);
    const Url& client = client_url(client_id);
    HttpRequest req = page_request(Url::resolve(base, raw), node->tag == "audio" ? RequestDestination::Audio : RequestDestination::Video, RequestMode::NoCors,
                                   client, client_referrer_policy(client_id), node->owner_doc && node->owner_doc != _doc.get() ? static_cast<uint32_t>(node->owner_doc->root->id) : 0u);
    const Url& u = req.url;
    const std::string ustr = u.str();
    // HTML 4.8.11.5: a <source> that fails hands over to the next one
    const auto failed = [&] {
        mp->network_state = 3;
        if (!from_list) return;
        mp->failed_sources.push_back(ustr);
        load_media_element(node, allow_async);
    };
    const bool is_blob = u.scheme == "blob";
    if ((!is_blob && (!is_url_allowed_from(client, u) || is_tracker_host(u.host))) || !csp_admits(req, *node)) {
        mp->clear();
        mp->current_src = ustr;
        return failed();
    }
    if ((mp->ready_state > 0 || mp->is_live_stream()) && mp->current_src == ustr) return;
    mp->current_src = ustr;
    mp->error_sent = false;
    mp->origin_clean = true;
    if (is_blob) {
        std::shared_ptr<const BlobFile> file = std::exchange(mp->blob, nullptr);
        if (!file) file = _js.read_blob(client_id, raw);
        if (!file && _js.attach_media_source(*node, raw)) return;
        if (!file || !(mp = ensure_media_player(node)) || !mp->load_bytes(reinterpret_cast<const uint8_t*>(file->bytes.data()), file->bytes.size(), node)) {
            if (mp) failed();
            return;
        }
        if (_doc) _doc->dirty_layout = _doc->dirty_paint = true;
        return;
    }
    const bool is_remote = u.scheme == "http" || u.scheme == "https";
    apply_crossorigin(req.policy, node->has_attr("crossorigin"), node->attr("crossorigin"));
#ifndef BRWSR_KRNL
    if (is_remote && node->tag == "audio") {
        // Use bounded incremental live HTTP streaming for remote <audio> streams
        // (Icecast/Shoutcast MP3/AAC/Ogg/FLAC/WAV and extensionless live endpoints)
        // so infinite radio streams start playing immediately without buffering to EOF.
        const std::string path = ascii_lower(u.path), type = ascii_lower(mime_hint);
        const auto is_one_of = [&](std::initializer_list<std::string_view> ends, std::initializer_list<std::string_view> types) {
            return std::any_of(ends.begin(), ends.end(), [&](std::string_view e) { return path.ends_with(e); }) ||
                   std::any_of(types.begin(), types.end(), [&](std::string_view t) { return type.find(t) != std::string::npos; });
        };
        const bool needs_container_demux = is_one_of({".mp4", ".m4a", ".m4v", ".webm", ".mkv", ".m3u8", ".mpd"}, {"mp4", "webm", "mpegurl"});
        if (!needs_container_demux && mp->start_live_stream(_http.all(), u, node, mime_hint, &req.policy)) {
            if (_doc) _doc->dirty_paint = _dirty_present = true;
            return;
        }
    }
#endif
    if (allow_async && !_headless && is_remote) {
        for (const auto& kv : _pending_async_media)
            if (kv.second.node_id == node->id && kv.second.url == ustr) return;
        mp->network_state = 2;
        const uint64_t fid = _http.fetch_async_shared(req, 6);
        _pending_async_media[fid] = PendingMediaFetch{node->id, ustr};
        return;
    }
    std::shared_ptr<const HttpResponse> res;
    std::vector<uint8_t> streamed_bytes;
    const uint8_t* media_data = nullptr;
    size_t media_size = 0;
    ResponseType type = ResponseType::Basic;
    if (is_remote && _headless) {
        // Bound remote <video>/<audio> fetches in headless mode (max 8 MiB / 4 s)
        // so 100+ MB hero background videos never stall page load while still decoding MP4 keyframes.
        constexpr size_t kMaxHeadlessMediaBytes = 8u * 1024u * 1024u;
        const int64_t media_deadline = mono_ms() + kHeadlessLoadsMs;
        bool head_ok = false;
        const HttpStreamResult sr = _http.fetch_stream(
            req,
            [&](const HttpStreamHead& head) -> bool {
                head_ok = head.status >= 200 && head.status < 300;
                if (head_ok && head.content_length > 0) streamed_bytes.reserve(std::min(static_cast<size_t>(head.content_length), kMaxHeadlessMediaBytes));
                return head_ok;
            },
            [&](const uint8_t* data, size_t len) -> bool {
                append_bytes(streamed_bytes, data, std::min(len, kMaxHeadlessMediaBytes - streamed_bytes.size()));
                return streamed_bytes.size() < kMaxHeadlessMediaBytes && mono_ms() < media_deadline;
            },
            6, {}, 3500);
        if (!head_ok || streamed_bytes.empty()) return failed();
        type = sr.type;
        media_data = streamed_bytes.data();
        media_size = streamed_bytes.size();
    } else {
        res = _http.fetch_shared(req, 8, {}, &type);
        if (!res || !res->ok() || res->body.empty()) return failed();
        media_data = res->body.data();
        media_size = res->body.size();
    }
    mp->origin_clean = type != ResponseType::Opaque;
    if (!mp->load_bytes(media_data, media_size, node)) return failed();
    if (_doc) _doc->dirty_layout = _doc->dirty_paint = true;
}

// The answer to a request of load_media_element(); false: it is not for what the element plays now
bool Page::take_media_answer(const PendingMediaFetch& asked, const uint8_t* data, size_t size, bool origin_clean) {
    const NodeRef n = _doc ? _doc->find_by_node_id(asked.node_id) : nullptr;
    MediaElementPlayer* mp = player_of(n);
    if (!mp || mp->selecting || mp->current_src != asked.url || mp->ready_state > 0) return false;
    mp->origin_clean = origin_clean;
    const bool loaded = size && mp->load_bytes(data, size, n);
    if (!loaded) {
        mp->network_state = 3;
        if (!has_own_source(*n)) {
            mp->failed_sources.push_back(asked.url);
            load_media_element(n, !_headless);
        }
    }
    note_media(n);
    return loaded;
}

void Page::pause_removed_media() {
    if (!_doc) return;
    std::vector<NodeRef> removed;
    for (const ResourceScope& scope : resource_scopes()) take_media(scope.doc->removed_media, removed);
    for (const NodeRef& n : removed)
        if (const MediaElementPlayer* mp = n && !n->connected ? player_of(n) : nullptr; mp && (!mp->paused || mp->play_waiting)) pause_media(n);
}

// What scripts put into a document since the last step
void Page::load_inserted_media() {
    if (!_doc) return;
    take_media_sources();
    std::vector<NodeRef> inserted;
    std::vector<NodeRef> tracks;
    for (const ResourceScope& scope : resource_scopes()) take_media(scope.doc->inserted_media, inserted), take_media(scope.doc->track_changes, tracks);
    for (const NodeRef& n : tracks) if (n) _js.track_changed(*n);
    for (const NodeRef& n : inserted) if (n) consider_media(n);
    run_media_tasks();
}

void Page::collect_media_elements(bool load) {
    if (!_doc || !_doc->root) return;
    take_media_sources();
    walk_nodes(_doc->root.get(), false, [&](Node* n) {
        if (n->is_element() && (n->tag == "audio" || n->tag == "video")) consider_media(n);
        return true;
    });
    if (!load) return;
    for (const int64_t deadline = mono_ms() + kHeadlessLoadsMs; !_media_tasks.empty() && mono_ms() < deadline;) {
        const size_t before = _media_tasks.size();
        run_media_tasks();
        if (_in_media_task || _media_tasks.size() >= before) break;
    }
}

// A MediaStream as the source
void Page::start_stream(const NodeRef& n, MediaElementPlayer& mp, const std::string& stream) {
    mp.ready_state = 4;
    mp.network_state = 1;
    mp.duration = std::numeric_limits<double>::infinity();
    mp.told.idle = true;
    draw_stream(n, stream, &mp);
    note_media(n);
}

bool Page::draw_stream(const NodeRef& n, const std::string& stream, MediaElementPlayer* mp) {
    media::VideoFrame vf;
    if (!_media_session.capture_stream_video_frame(stream, vf) || !vf.valid()) return false;
    if (mp) {
        mp->video_width = vf.width;
        mp->video_height = vf.height;
        ++mp->video_frames_shown;
    }
    auto img = std::make_shared<Image>();
    img->width = static_cast<int>(vf.width);
    img->height = static_cast<int>(vf.height);
    img->rgba = std::move(vf.rgba);
    n->media_image = std::move(img);
    return true;
}

AudioOutput* BrowserShared::audio_output() {
    if (!_audio && !_headless && mono_ms() >= _audio_retry_ms) {
        _audio = AudioOutput::open();
        _audio_retry_ms = mono_ms() + 5000; // a device may be plugged in
    }
    return _audio.get();
}

bool Page::tick_media_players(float dt_sec) {
    if (!_doc) return false;
    run_media_tasks();
    if (_media_players.empty() && _attached_streams.empty()) return false;
    bool any_dirty = false;
    std::vector<NodeRef> nodes;
    nodes.reserve(_media_players.size());
    for (auto it = _media_players.begin(); it != _media_players.end();) {
        nodes.emplace_back(_doc->find_by_node_id(it->first));
        it = nodes.back() ? std::next(it) : _media_players.erase(it);
    }
    for (const NodeRef& n : nodes) { // no script runs in here: that is what the tasks are for
        MediaElementPlayer* player = player_of(n);
        if (!player || player->selecting) continue;
        // HTML 4.8.11.8: an element that leaves the page pauses; one that never was in it plays
        const bool left = std::exchange(player->in_page, in_page(*n)) && !player->in_page;
        if (left && (!player->paused || player->play_waiting)) pause_media(n);
        if (!has_own_source(*n) && player->network_state == 3 && !player->mse_mode() && player->note_failed_source()) load_media_element(n, !_headless); // a stream: what it has is known late
        const double before = player->current_time;
        bool timeupdate = false, ended = false;
        if (!player->seeking && player->tick(static_cast<double>(dt_sec), player->paused ? nullptr : _shared.audio_output(), n, timeupdate, ended)) any_dirty = true;
        if (player->current_time > before) player->add_played(before, player->current_time);
        if (player->current_time < before && !player->paused && player->loop) { // it starts again
            tell_media(n, "seeking");
            tell_media(n, "timeupdate");
            tell_media(n, "seeked");
        } else if (timeupdate) tell_media(n, "timeupdate");
        if (ended) {
            settle_plays(n, "pause", "AbortError");
            tell_media(n, "ended");
        }
        note_media(n);
    }
    for (const auto& [id, stream] : _attached_streams) {
        const NodeRef n = _doc->find_by_node_id(id);
        MediaElementPlayer* mp = player_of(n);
        if (mp && !mp->paused && draw_stream(n, stream, mp)) any_dirty = true;
    }
    if (any_dirty) _doc->dirty_paint = _dirty_present = true;
    send_cues();
    run_media_tasks();
    return any_dirty;
}

// "Time marches on"
void Page::send_cues() {
    std::vector<NodeRef> due;
    for (const auto& [id, mp] : _media_players)
        if (mp && mp->watches_cues && !mp->seeking && !mp->selecting && (!mp->paused || mp->current_time > 0.0) && std::exchange(mp->cues_at, mp->current_time) != mp->current_time) due.emplace_back(_doc->find_by_node_id(id));
    for (const NodeRef& n : due) if (const MediaElementPlayer* mp = player_of(n)) _js.time_marches(*n, mp->current_time);
}

// HTMLVideoElement.requestVideoFrameCallback(): before the callbacks of the frame that shows the new picture
void Page::send_video_frames() {
    std::vector<NodeRef> with_new;
    for (const auto& [id, mp] : _media_players)
        if (mp && mp->wants_frames && std::exchange(mp->told.frames, mp->video_frames_shown) != mp->video_frames_shown) with_new.emplace_back(_doc ? _doc->find_by_node_id(id) : nullptr);
    for (const NodeRef& n : with_new) {
        MediaElementPlayer* mp = player_of(n);
        if (!mp) continue;
        mp->wants_frames = false; // the callbacks may ask again
        _js.send_video_frame(*n, mp->shown_time(), mp->video_frames_shown, mp->video_width, mp->video_height);
    }
}

std::string Page::media_operation(Node* node, std::string_view op, std::string_view arg) {
    const NodeRef n(node);
    take_media_sources();
    MediaElementPlayer* mp = ensure_media_player(n);
    if (!mp) return {};
    const auto number = [&] { return std::strtod(std::string(arg).c_str(), nullptr); };
    const auto ranges = [](const std::vector<TimeRange>& list) {
        std::string out;
        for (const TimeRange& r : list) out += (out.empty() ? "" : ";") + number_text(r.start) + "," + number_text(r.end);
        return out;
    };
    const auto set = [&](auto& place, auto value, const char* type) {
        if (place == value) return;
        place = value;
        tell_media(n, type);
        mp->sync_node_ui(n);
        if (_doc) _doc->dirty_paint = true;
    };
    if (op == "take") return {};
    if (op == "load") return reset_media(n, true), "";
    if (op == "play") return play_media(n) ? std::to_string(_plays) : "failed";
    if (op == "pause") return pause_media(n), "";
    if (op == "setCurrentTime") return seek_media(n, number()), "";
    if (op == "setMuted") return set(mp->muted, arg == "1", "volumechange"), "";
    if (op == "setVolume") return set(mp->volume, static_cast<float>(number()), "volumechange"), "";
    if (op == "setPlaybackRate") return set(mp->playback_rate, static_cast<float>(number()), "ratechange"), "";
    if (op == "setDefaultRate") return set(mp->default_rate, static_cast<float>(number()), "ratechange"), "";
    if (op == "setLoop") return mp->loop = arg == "1", "";
    if (op == "wantFrames") {
        if (!std::exchange(mp->wants_frames, true)) mp->told.frames = mp->video_frames_shown;
        return {};
    }
    if (op == "watchCues") return mp->watches_cues = arg == "1", "";
    if (op == "hasShown") return !mp->selecting && mp->ready_state > 0 && (!mp->paused || mp->current_time > 0.0 || mp->ended) ? "1" : "0";
    if (op == "setCaptions") {
        if (std::string& now = node->media_ui.captions; now != arg) {
            now = arg;
            if (_doc) _doc->dirty_paint = _dirty_present = true;
        }
        return {};
    }
    if (op == "currentSrc") return mp->current_src;
    if (op == "getCurrentTime") return number_text(mp->seeking || mp->ready_state == 0 ? mp->seek_to : mp->current_time);
    if (op == "getDuration") return mp->ready_state == 0 || mp->duration <= 0.0 ? "NaN" : std::isinf(mp->duration) ? "Infinity" : number_text(mp->duration);
    if (op == "getPaused") return mp->paused && !mp->play_waiting ? "1" : "0";
    if (op == "getSelecting") return mp->selecting ? "1" : "0";
    if (op == "getSeeking") return mp->seeking ? "1" : "0";
    if (op == "getEnded") return mp->ended && !mp->seeking ? "1" : "0";
    if (op == "getMuted") return mp->muted ? "1" : "0";
    if (op == "getVolume") return number_text((mp->volume));
    if (op == "getPlaybackRate") return number_text((mp->playback_rate));
    if (op == "getDefaultRate") return number_text((mp->default_rate));
    if (op == "getReadyState") return std::to_string(told_ready(*mp));
    if (op == "getNetworkState") return std::to_string(mp->selecting ? 3 : mp->network_state);
    if (op == "getVideoWidth") return std::to_string(mp->video_width);
    if (op == "getVideoHeight") return std::to_string(mp->video_height);
    if (op == "getVideoFrames") return std::to_string(mp->video_frames_shown) + "," + std::to_string(mp->video_frames_dropped);
    if (op == "getBuffered") return ranges(mp->buffered_ranges(arg));
    if (op == "getPlayed") return ranges(mp->played);
    if (op == "getSeekable") {
        if (mp->ready_state == 0) return {};
        if (std::isfinite(mp->duration) && mp->duration > 0.0) return ranges({{0.0, mp->duration}});
        const auto all = mp->buffered_ranges();
        return all.empty() ? std::string() : ranges({{0.0, all.back().end}});
    }
    if (op == "mseAttach") {
        if (arg != "reopen") mp->clear();
        mp->set_mse_mode(true);
        return {};
    }
    if (op == "mseEndOfStream") return mp->mse_end_of_stream(), note_media(n), "";
    if (op == "mseSetDuration") return mp->set_mse_duration(number()), note_media(n), "";
    if (op == "mseRemove") { // start, end, type
        const size_t c1 = arg.find(','), c2 = c1 == std::string_view::npos ? c1 : arg.find(',', c1 + 1);
        if (c2 == std::string_view::npos) return "0";
        const bool gone = mp->remove_buffered_range(std::strtod(std::string(arg.substr(0, c1)).c_str(), nullptr), std::strtod(std::string(arg.substr(c1 + 1, c2 - c1 - 1)).c_str(), nullptr), arg.substr(c2 + 1));
        note_media(n);
        return gone ? "1" : "0";
    }
    return {};
}

} // namespace brwsr
