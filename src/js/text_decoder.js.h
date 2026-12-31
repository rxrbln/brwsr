// TextDecoder of the Encoding Standard, for pages and Workers. The state of a stream is a number that the engine makes.
// Copyright (C) 2026 René Rebe <rene@exactco.de>
// SPDX-License-Identifier: GPL-2.0-only
// Part of kWebApiPrelude in js_engine.cc and of kWorkerRequests; G, _decodeBytes and _encodingName are defined there

R"JS(
  G.TextDecoder = class TextDecoder {
    #name; #flags; #state = new Float64Array(1);
    constructor(label, options) {
      const s = label === undefined ? 'utf-8' : String(label);
      this.#name = _encodingName(s);
      if (!this.#name || this.#name === 'replacement') throw new RangeError("Failed to construct 'TextDecoder': The encoding label provided ('" + s + "') is invalid.");
      this.#flags = (options && options.fatal ? 1 : 0) | (options && options.ignoreBOM ? 2 : 0);
    }
    get encoding() { return this.#name; }
    get fatal() { return (this.#flags & 1) !== 0; }
    get ignoreBOM() { return (this.#flags & 2) !== 0; }
    decode(input, options) {
      const stream = !!(options && options.stream);
      if (input === undefined) input = new Uint8Array(0);
      else if (ArrayBuffer.isView(input)) input = input instanceof Uint8Array ? input : new Uint8Array(input.buffer, input.byteOffset, input.byteLength);
      else if (input instanceof ArrayBuffer || (typeof G.SharedArrayBuffer === 'function' && input instanceof G.SharedArrayBuffer)) input = new Uint8Array(input);
      else throw new TypeError("Failed to execute 'decode' on 'TextDecoder': parameter 1 is not of type 'ArrayBuffer'.");
      const text = _decodeBytes(input, this.#name, this.#flags | (stream ? 4 : 0), this.#state);
      if (text === null) throw new TypeError("Failed to execute 'decode' on 'TextDecoder': The encoded data was not valid.");
      return text;
    }
    get [Symbol.toStringTag]() { return 'TextDecoder'; }
  };
)JS"
