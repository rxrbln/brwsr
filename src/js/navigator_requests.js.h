// What a page asks of the browser: handlers of schemes; refused are key systems and MIDI
// Copyright (C) 2027 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc

R"JS(
  // --- HTML 8.10.1.4; the user is asked later, and the page does not learn the answer ---
  const _handlerSchemes = new Set('bitcoin ftp ftps geo im irc ircs magnet mailto matrix mms news nntp openpgp4fpr sftp sip sms smsto ssh tel urn webcal wtai xmpp'.split(' '));
  function _protocolHandler(what, scheme, url, given) {
    const where = "Failed to execute '" + what + "' on 'Navigator': ", fail = (why, name) => { throw new G.DOMException(where + why, name); };
    _needs(where, 2, given);
    scheme = `${scheme}`; url = `${url}`;
    const low = scheme.replace(/[A-Z]/g, (c) => c.toLowerCase());
    if (!_handlerSchemes.has(low) && !/^web\+[a-z]+$/.test(low)) fail("The scheme '" + scheme + "' cannot have a handler.", 'SecurityError');
    if (!url.includes('%s')) fail("The url provided ('" + url + "') does not contain '%s'.", 'SyntaxError');
    let to;
    try { to = new G.URL(url, _apiBase(own)); } catch (_) { fail("The url provided ('" + url + "') is not valid.", 'SyntaxError'); }
    if (!/^https?:$/.test(to.protocol) || to.origin !== _originKey()) fail("The url provided is not of the document's origin.", 'SecurityError');
    _H.__brwsr_protocol_handler(low, to.href, what[0] === 'r');
  }
  if (_secure) Object.assign(proto, {
    registerProtocolHandler(scheme, url) { _protocolHandler('registerProtocolHandler', scheme, url, arguments.length); },
    unregisterProtocolHandler(scheme, url) { _protocolHandler('unregisterProtocolHandler', scheme, url, arguments.length); },
    // Encrypted Media 3.2.1: there is no key system
    async requestMediaKeySystemAccess(keySystem, supportedConfigurations) {
      const where = "Failed to execute 'requestMediaKeySystemAccess' on 'Navigator': ";
      _needs(where, 2, arguments.length);
      keySystem = `${keySystem}`;
      const list = _sequence(supportedConfigurations, where, (c) => _dictionary(c, where, 'MediaKeySystemConfiguration'));
      if (!keySystem) throw new TypeError(where + 'The keySystem parameter is empty.');
      if (!list.length) throw new TypeError(where + 'The supportedConfigurations parameter is empty.');
      throw new G.DOMException('Unsupported keySystem or supportedConfigurations.', 'NotSupportedError');
    },
    // Web MIDI 4.3: "due to platform limitations, jump to the step labeled failure"
    async requestMIDIAccess() {
      _dictionary(arguments[0], "Failed to execute 'requestMIDIAccess' on 'Navigator': ", 'MIDIOptions');
      throw new G.DOMException('There is no access to MIDI devices.', 'NotSupportedError');
    }
  });
  return W;
  };
  const _navigatorInterfaces = _navigatorParts({}, Navigator.prototype, _H.__brwsr_worker_port ? undefined : -1);
  Object.assign(G, _navigatorInterfaces);
)JS"
