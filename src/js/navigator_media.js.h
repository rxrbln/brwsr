// Interfaces on navigator for media and devices: mediaSession, mediaCapabilities, getGamepads(), vibrate(), wakeLock
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  const _needs = (where, n, given) => { if (given < n) throw new TypeError(where + n + (n > 1 ? ' arguments' : ' argument') + ' required, but only ' + given + ' present.'); };
  const _isObject = (v) => typeof v === 'object' ? v !== null : typeof v === 'function';
  function _finite(o, key, where, type) { // a member of the type double
    const n = Number(o[key]);
    if (!Number.isFinite(n)) throw new TypeError(where + "Failed to read the '" + key + "' property from '" + type + "': The provided double value is non-finite.");
    return n;
  }

  // --- navigator.mediaSession (Media Session 5 to 7): the state and the handlers of the page. The browser does not show them yet ---
  function _sequence(value, where, each) {
    if (!_isObject(value) || typeof value[Symbol.iterator] !== 'function') throw new TypeError(where + 'The provided value cannot be converted to a sequence.');
    return Object.freeze(Array.from(value, each));
  }
  const _images = (value, where) => _sequence(value, where, (entry) => {
    const o = _dictionary(entry, where, 'MediaImage'), text = (v) => v === undefined ? '' : `${v}`;
    const sizes = text(o.sizes), given = o.src;
    if (given === undefined) throw new TypeError(where + "Failed to read the 'src' property from 'MediaImage': Required member is undefined.");
    const name = `${given}`, type = text(o.type);
    let src;
    try { src = new G.URL(name, _apiBase(own)).href; } catch (_) { throw new TypeError(where + "'" + name + "' can't be resolved to a valid URL."); }
    return Object.freeze({ sizes, src, type });
  });
  class ChapterInformation {
    constructor() {
      _single(arguments[0]);
      const where = "Failed to construct 'MediaMetadata': ", o = _dictionary(arguments[1], where, 'ChapterInformationInit');
      this._artwork = _images(o.artwork === undefined ? [] : o.artwork, where);
      this._startTime = o.startTime === undefined ? 0 : _finite(o, 'startTime', where, 'ChapterInformationInit');
      this._title = o.title === undefined ? '' : `${o.title}`;
    }
  }
  _members(ChapterInformation, 'title startTime artwork');
  class MediaMetadata {
    constructor() {
      const where = "Failed to construct 'MediaMetadata': ", o = _dictionary(arguments[0], where, 'MediaMetadataInit'), text = (key) => { const v = o[key]; return v === undefined ? '' : `${v}`; };
      this._kind = 'MediaMetadata';
      this._album = text('album');
      this._artist = text('artist');
      const art = o.artwork, chapters = o.chapterInfo;
      this._artwork = _images(art === undefined ? [] : art, where);
      this._chapterInfo = _sequence(chapters === undefined ? [] : chapters, where, (c) => new ChapterInformation(_make, c));
      this._title = text('title');
    }
    get artwork() { return this._artwork; }
    set artwork(v) { this._artwork = _images(v, "Failed to set the 'artwork' property on 'MediaMetadata': "); }
  }
  _members(MediaMetadata, 'title artist album', (v) => `${v}`);
  _members(MediaMetadata, 'chapterInfo');
  const _sessionActions = new Set(('play pause seekbackward seekforward previoustrack nexttrack skipad stop seekto togglemicrophone togglecamera togglescreenshare hangup ' +
    'previousslide nextslide enterpictureinpicture voiceactivity').split(' '));
  async function _captureActive(session, what, given) { // no tracks are muted by it, which the standard allows
    const where = "Failed to execute '" + what + "' on 'MediaSession': ";
    _mustBe(session, 'MediaSession');
    _needs(where, 1, given);
    if (!_fullyActive()) throw new G.DOMException(where + 'The document is not fully active.', 'InvalidStateError');
  }
  class MediaSession {
    constructor() {
      _single(arguments[0]);
      this._metadata = this._position = null;
      this._playbackState = 'none';
      this._actions = new Map();
    }
    get metadata() { _mustBe(this, 'MediaSession'); return this._metadata; }
    set metadata(v) {
      _mustBe(this, 'MediaSession');
      if (v !== null && v !== undefined && v._kind !== 'MediaMetadata') throw new TypeError("Failed to set the 'metadata' property on 'MediaSession': Failed to convert value to 'MediaMetadata'.");
      this._metadata = v || null;
    }
    get playbackState() { _mustBe(this, 'MediaSession'); return this._playbackState; }
    set playbackState(v) {
      _mustBe(this, 'MediaSession');
      v = `${v}`;
      if (v === 'none' || v === 'paused' || v === 'playing') this._playbackState = v;
    }
    setActionHandler(action, handler) {
      const where = "Failed to execute 'setActionHandler' on 'MediaSession': ";
      _mustBe(this, 'MediaSession');
      _needs(where, 2, arguments.length);
      action = `${action}`;
      if (!_sessionActions.has(action)) throw new TypeError(where + "The provided value '" + action + "' is not a valid enum value of type MediaSessionAction.");
      if (handler === null || handler === undefined) { this._actions.delete(action); return; }
      if (typeof handler !== 'function') throw new TypeError(where + "parameter 2 is not of type 'Function'.");
      this._actions.set(action, handler);
    }
    setPositionState() {
      const where = "Failed to execute 'setPositionState' on 'MediaSession': ", type = 'MediaPositionState';
      _mustBe(this, 'MediaSession');
      const o = _dictionary(arguments[0], where, type), fail = (why) => { throw new TypeError(where + why); };
      const given = o.duration, duration = Number(given);
      const rate = o.playbackRate === undefined ? 1 : _finite(o, 'playbackRate', where, type), position = o.position === undefined ? 0 : _finite(o, 'position', where, type);
      if (given === undefined) {
        if (o.playbackRate !== undefined || o.position !== undefined) fail('The duration must be provided.');
        this._position = null;
        return;
      }
      if (!(duration >= 0)) fail('The provided duration must be a number that is not negative.');
      if (!(position >= 0 && position <= duration)) fail('The provided position must be between zero and the duration.');
      if (rate === 0) fail('The provided playbackRate cannot be equal to zero.');
      this._position = { duration, playbackRate: rate, position, updated: _clockNow() };
    }
    setMicrophoneActive(active) { return _captureActive(this, 'setMicrophoneActive', arguments.length); }
    setCameraActive(active) { return _captureActive(this, 'setCameraActive', arguments.length); }
    setScreenshareActive(active) { return _captureActive(this, 'setScreenshareActive', arguments.length); }
  }
  W.MediaSession = MediaSession; W.MediaMetadata = MediaMetadata; W.ChapterInformation = ChapterInformation;
  _navAttribute('mediaSession', MediaSession);

  // --- navigator.mediaCapabilities (Media Capabilities 2), by the table of our codecs and their speed, which codec_speed.cc measures once ---
  function _mediaPart(given, kind, where) { // VideoConfiguration or AudioConfiguration
    const type = kind === 'video' ? 'VideoConfiguration' : 'AudioConfiguration', o = _dictionary(given, where, type), out = {};
    const number = (key, needed, convert) => {
      if (o[key] === undefined) { if (needed) throw new TypeError(where + "Failed to read the '" + key + "' property from '" + type + "': Required member is undefined."); return; }
      out[key] = convert(Number(o[key]));
    };
    const size = (n) => Number.isFinite(n) ? Math.trunc(n) : 0, video = kind === 'video';
    number('bitrate', video, size);
    if (!video && o.channels !== undefined) out.channels = `${o.channels}`;
    if (video) out.colorGamut = _enumMember(o, 'colorGamut', ['srgb', 'p3', 'rec2020'], where, type, 'ColorGamut');
    if (o.contentType === undefined) throw new TypeError(where + "Failed to read the 'contentType' property from '" + type + "': Required member is undefined.");
    out.contentType = `${o.contentType}`;
    if (video) {
      if (o.framerate === undefined) number('framerate', true);
      out.framerate = _finite(o, 'framerate', where, type);
      if (o.hasAlphaChannel !== undefined) out.hasAlphaChannel = !!o.hasAlphaChannel;
      out.hdrMetadataType = _enumMember(o, 'hdrMetadataType', ['smpteSt2086', 'smpteSt2094-10', 'smpteSt2094-40'], where, type, 'HdrMetadataType');
      number('height', true, (n) => n >>> 0);
      if (o.scalabilityMode !== undefined) out.scalabilityMode = `${o.scalabilityMode}`;
      if (o.spatialScalability !== undefined) out.spatialScalability = !!o.spatialScalability;
      out.transferFunction = _enumMember(o, 'transferFunction', ['srgb', 'pq', 'hlg'], where, type, 'TransferFunction');
      number('width', true, (n) => n >>> 0);
    } else {
      number('samplerate', false, (n) => n >>> 0);
      if (o.spatialRendering !== undefined) out.spatialRendering = !!o.spatialRendering;
    }
    for (const key of Object.keys(out)) if (out[key] === undefined) delete out[key];
    return out;
  }
  function _mediaConfiguration(given, what, type, name, types) {
    const where = "Failed to execute '" + what + "' on 'MediaCapabilities': ", o = _dictionary(given, where, type), out = {};
    for (const kind of ['audio', 'video']) if (o[kind] !== undefined) out[kind] = _mediaPart(o[kind], kind, where);
    const keys = what === 'decodingInfo' ? o.keySystemConfiguration : undefined;
    if (keys !== undefined) {
      const k = _dictionary(keys, where, 'MediaCapabilitiesKeySystemConfiguration');
      if (k.keySystem === undefined) throw new TypeError(where + "Failed to read the 'keySystem' property from 'MediaCapabilitiesKeySystemConfiguration': Required member is undefined.");
      out.keySystemConfiguration = { ...k, keySystem: `${k.keySystem}` };
    }
    out.type = _enumMember(o, 'type', types, where, type, name);
    if (out.type === undefined) throw new TypeError(where + "Failed to read the 'type' property from '" + type + "': Required member is undefined.");
    const bad = (why) => { throw new TypeError(where + why); };
    if (!out.audio && !out.video) bad('The configuration has neither video nor audio.');
    for (const kind of ['audio', 'video']) {
      if (!out[kind]) continue;
      const m = /^\s*([^\s\/;]+)\/([^\s\/;]+)\s*(?:;\s*(.*?)\s*)?$/.exec(out[kind].contentType), names = m && m[3] ? m[3].split(/;(?=(?:[^"]*"[^"]*")*[^"]*$)/).map((p) => p.split('=')[0].trim().toLowerCase()) : [];
      if (!m || ![kind, 'application'].includes(m[1].toLowerCase()) || (kind === 'video' && !(out.video.framerate > 0)) || (out.type !== 'webrtc' && names.length && names.join() !== 'codecs'))
        bad('The ' + kind + ' configuration is not valid.');
    }
    if (out.keySystemConfiguration) {
      if (out.type === 'webrtc') bad('The configuration is not valid: a key system needs the type file or media-source.');
      for (const kind of ['audio', 'video']) if (keys[kind] !== undefined && !out[kind]) bad('The configuration of the key system has ' + kind + ', but there is none.');
      if (_H.__brwsr_worker_port) throw new G.DOMException(where + 'Key systems cannot be asked for in a Worker.', 'InvalidStateError');
      if (!_secure) throw new G.DOMException(where + 'Key systems can only be asked for in a secure context.', 'SecurityError');
    }
    return out;
  }
  // One codec, which has to be named where the container may have several. Nothing is sent over RTP yet
  function _mediaSupported(part, type) {
    const mime = part.contentType, named = /;\s*codecs\s*=\s*"?([^";]*)/i.exec(mime);
    if (type === 'webrtc' || (named ? named[1].includes(',') : /\/(?:mp4|webm|ogg|quicktime|x-matroska)\b/i.test(mime))) return false;
    if (part.hasAlphaChannel || part.hdrMetadataType || part.spatialRendering || (part.colorGamut || 'srgb') !== 'srgb' || (part.transferFunction || 'srgb') !== 'srgb') return false;
    return type === 'file' ? _H.__brwsr_can_play_type(mime) !== '' : type === 'media-source' ? _H.__brwsr_mse_is_supported(mime) : _H.__brwsr_recorder_is_supported(mime);
  }
  async function _mediaAnswer(configuration, decoding) {
    const { audio, video, type } = configuration;
    const supported = !configuration.keySystemConfiguration && (!audio || _mediaSupported(audio, type)) && (!video || _mediaSupported(video, type));
    const job = supported && video ? _H.__brwsr_measure_video(video.contentType, !decoding) : 0;
    if (job) await new Promise(resolve => { _jobs.set(job, resolve); });
    return { powerEfficient: supported && !video, smooth: supported && (!video || _H.__brwsr_video_is_smooth(video.contentType, !decoding, video.width * video.height * video.framerate, video.bitrate)), supported, configuration };
  }
  class MediaCapabilities {
    constructor() { _single(arguments[0]); }
    async decodingInfo(configuration) {
      _mustBe(this, 'MediaCapabilities');
      _needs("Failed to execute 'decodingInfo' on 'MediaCapabilities': ", 1, arguments.length);
      return { ...await _mediaAnswer(_mediaConfiguration(configuration, 'decodingInfo', 'MediaDecodingConfiguration', 'MediaDecodingType', ['file', 'media-source', 'webrtc']), true), keySystemAccess: null };
    }
    async encodingInfo(configuration) {
      _mustBe(this, 'MediaCapabilities');
      _needs("Failed to execute 'encodingInfo' on 'MediaCapabilities': ", 1, arguments.length);
      return _mediaAnswer(_mediaConfiguration(configuration, 'encodingInfo', 'MediaEncodingConfiguration', 'MediaEncodingType', ['record', 'webrtc']), false);
    }
  }
  W.MediaCapabilities = MediaCapabilities;
  _navAttribute('mediaCapabilities', MediaCapabilities);

  // --- Devices that are not there: gamepads, a vibration motor, and a screen that stays on ---
  proto.getGamepads = function getGamepads() { return []; };
  proto.vibrate = function vibrate(pattern) {
    _needs("Failed to execute 'vibrate' on 'Navigator': ", 1, arguments.length);
    if (_isObject(pattern) && pattern[Symbol.iterator] !== undefined) Array.from(pattern, (n) => Number(n) >>> 0);
    else Number(pattern);
    // Vibration 4.2, without sticky activation false; "if the device is unable to vibrate, then return true"
    return !_scriptDocument().hidden && _H.__brwsr_user_activation(id) > 0;
  };
  class WakeLock {
    constructor() { _single(arguments[0]); }
    async request() {
      const where = "Failed to execute 'request' on 'WakeLock': ";
      _mustBe(this, 'WakeLock');
      const type = arguments[0] === undefined ? 'screen' : `${arguments[0]}`;
      if (type !== 'screen') throw new TypeError(where + "The provided value '" + type + "' is not a valid enum value of type WakeLockType.");
      if (!_fullyActive()) throw new G.DOMException(where + 'The document is not fully active.', 'InvalidStateError');
      throw new G.DOMException(where + 'The screen cannot be kept on.', 'NotAllowedError');
    }
  }
  if (_secure) { W.WakeLock = WakeLock; _navAttribute('wakeLock', WakeLock); }
)JS"
