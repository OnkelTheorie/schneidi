// What every code clip script finds besides `ctx` (src/engine/picture/CodeScene.cpp evaluates this once per engine):
// the helpers, a seeded Math.random, size limits for lists and texts, then everything is frozen, so that nothing a
// script leaves behind can reach the next picture. Returns what the C++ side calls.
// `ctx` is a plain frozen object made here (facade): the program's own object behind it has more than drawing commands
// (signals that would call a script back at any time), so no script ever gets hold of it.
// The size limits keep one call of the engine from running for minutes, where the time limit cannot stop it. They do
// not limit the memory of a script as a whole.
(function (global) {
  "use strict";
  const MAX = 1000000; // entries of a list, characters of a text
  const tooBig = function (what) { return new RangeError(what + " larger than " + MAX); };

  // ---- randomness: from the clip's seed, started afresh for every picture ----
  let seed = 1, state = 1;
  const hash = function (a, b) { // 0..1 from two numbers
    let h = Math.imul((Math.floor(a * 4096) | 0) ^ 0x9e3779b9, 0x85ebca6b) ^ Math.imul((Math.floor(b * 4096) | 0) ^ seed, 0xc2b2ae35);
    h = Math.imul(h ^ (h >>> 15), 0x2c1b3c6d);
    h = Math.imul(h ^ (h >>> 12), 0x297a2d39);
    return ((h ^ (h >>> 15)) >>> 0) / 4294967296;
  };
  // random() = the next number of the picture's row; random(i) = always the same number for i
  const random = function (i) {
    if (i !== undefined) return hash(Number(i), 77.7);
    state = (state + 0x6d2b79f5) | 0;
    let x = Math.imul(state ^ (state >>> 15), 1 | state);
    x = (x + Math.imul(x ^ (x >>> 7), 61 | x)) ^ x;
    return ((x ^ (x >>> 14)) >>> 0) / 4294967296;
  };
  // Smooth randomness -1..1, one bump per unit of x (and y)
  const noise = function (x, y) {
    y = y === undefined ? 0 : y;
    const xi = Math.floor(x), yi = Math.floor(y), fx = x - xi, fy = y - yi;
    const u = fx * fx * fx * (fx * (fx * 6 - 15) + 10), v = fy * fy * fy * (fy * (fy * 6 - 15) + 10);
    const a = hash(xi, yi), b = hash(xi + 1, yi), c = hash(xi, yi + 1), d = hash(xi + 1, yi + 1);
    return (a + (b - a) * u + (c - a) * v + (a - b - c + d) * u * v) * 2 - 1;
  };

  // ---- movement ----
  const clamp = function (x, lo, hi) {
    lo = lo === undefined ? 0 : lo;
    hi = hi === undefined ? 1 : hi;
    return x < lo ? lo : x > hi ? hi : x === x ? x : lo;
  };
  const lerp = function (a, b, k) { return a + (b - a) * k; };
  const progress = function (t, start, length) { return length > 0 ? clamp((t - start) / length) : t >= start ? 1 : 0; };
  const ease = function (k) { return ease.inOut(k); };
  ease.in = function (k) { k = clamp(k); return k * k * k; };
  ease.out = function (k) { k = 1 - clamp(k); return 1 - k * k * k; };
  ease.inOut = function (k) { k = clamp(k); return k < 0.5 ? 4 * k * k * k : 1 - Math.pow(2 - 2 * k, 3) / 2; };
  ease.back = function (k) { k = clamp(k) - 1; return 1 + 2.7 * k * k * k + 1.7 * k * k; };
  // From 0 to 1 with a swing past it, x in seconds since the start; bounce 0 (none) .. 1 (much), 0.5 by itself
  const spring = function (x, bounce) {
    if (!(x > 0)) return 0;
    bounce = clamp(bounce === undefined ? 0.5 : bounce);
    return 1 - Math.exp(-(11 - 6 * bounce) * x) * Math.cos(14 * bounce * x);
  };

  // ---- the sound: input.words and input.beats ----
  // Made when a picture first asks for them and kept for the pictures after it (an hour of talk is 9000 objects); `sound`
  // (CodeCanvas.h) says for which times. Only open while a picture is drawn: what runs before draw() hears nothing.
  // The words and beats themselves are frozen; a script only gets a copy of the list, its own for this picture (Qt's
  // push() adds to a frozen list too)
  const kept = [], copy = Array.prototype.slice;
  let now = 0, sound = null, heard = null;
  const bare = function (s) { return String(s).toLowerCase().replace(/^[\s.,;:!?…"'„“”‚‘’«»()\[\]¿¡-]+|[\s.,;:!?…"'„“”‚‘’«»()\[\]¿¡-]+$/g, ""); };
  const fixed = function (list) {
    for (let i = 0; i < list.length; i++) Object.freeze(list[i]);
    return list;
  };
  // (Through a local name: Qt 6.8 loses the value in `heard.words || (heard.words = call())`)
  const wordsNow = function () {
    const h = heard;
    if (h === null) return [];
    if (h.words === null) h.words = fixed(sound.words());
    return h.words;
  };
  const beatsNow = function () {
    const h = heard;
    if (h === null) return [];
    if (h.beats === null) h.beats = fixed(sound.beats());
    return h.beats;
  };
  // What input.words and input.beats are: the same list each time a picture asks
  let givenWords = null, givenBeats = null;
  const giveWords = function () {
    if (givenWords === null) givenWords = copy.call(wordsNow());
    return givenWords;
  };
  const giveBeats = function () {
    if (givenBeats === null) givenBeats = copy.call(beatsNow());
    return givenBeats;
  };
  const hear = function (from, t) {
    now = t;
    sound = from;
    const key = from.key();
    heard = kept.find(function (h) { return h.key === key; }) || null;
    if (heard !== null) return;
    heard = {key: key, words: null, beats: null, places: null};
    if (kept.length >= 4) kept.shift(); // clips drawn in turn
    kept.push(heard);
  };
  const silence = function () { now = 0; sound = heard = givenWords = givenBeats = null; };
  // The first word of a text
  const wordNamed = function (name) {
    const words = wordsNow();
    if (words.length === 0) return undefined;
    const h = heard;
    if (h.places === null) {
      h.places = new Map();
      for (let i = 0; i < words.length; i++) {
        const b = bare(words[i].text);
        if (!h.places.has(b)) h.places.set(b, words[i]);
      }
    }
    return h.places.get(bare(name));
  };
  // Seconds since a word began (its text: the first one of it; its place in the list, -1 = the last; a word or beat
  // itself), negative before it, -Infinity when it is not there
  const since = function (what) {
    let item = what;
    if (typeof what === "number") item = wordsNow()[what < 0 ? wordsNow().length + what : what];
    else if (typeof what === "string") item = wordNamed(what);
    const at = item ? (item.start === undefined ? item.t : item.start) : undefined;
    return typeof at === "number" ? now - at : -Infinity;
  };
  // 1 on a beat, falling to 0 within `length` seconds; strong = only the first beat of each bar
  const pulse = function (length, strong) {
    length = length === undefined ? 0.3 : length;
    const beats = beatsNow();
    let lo = 0, hi = beats.length; // the first beat after now
    while (lo < hi) {
      const mid = (lo + hi) >> 1;
      if (beats[mid].t <= now) lo = mid + 1;
      else hi = mid;
    }
    let i = lo - 1;
    while (strong && i >= 0 && !beats[i].strong) i--;
    const k = i >= 0 && length > 0 ? clamp(1 - (now - beats[i].t) / length) : 0;
    return k * k;
  };

  // ---- limits: these run inside the engine, where the time limit cannot stop them ----
  const RealArray = Array;
  const LimitedArray = function () {
    if (arguments.length === 1 && typeof arguments[0] === "number" && arguments[0] > MAX) throw tooBig("a list");
    return RealArray.apply(null, arguments);
  };
  LimitedArray.prototype = RealArray.prototype;
  LimitedArray.isArray = RealArray.isArray;
  LimitedArray.of = RealArray.of;
  LimitedArray.from = function (source, fn, self) {
    if (source && source.length > MAX) throw tooBig("a list");
    return fn === undefined ? RealArray.from(source) : RealArray.from(source, fn, self);
  };
  const define = function (object, name, value) {
    Object.defineProperty(object, name, {value: value, writable: true, configurable: true, enumerable: false});
  };
  // Qt 6.8 changes a frozen list all the same (Array.prototype is one): that would stay for the next picture
  const extensible = Object.isExtensible, changes = ["pop", "shift", "unshift", "splice", "fill", "copyWithin", "sort", "reverse"];
  const fixedList = function () { return new TypeError("a fixed list cannot be changed"); };
  define(RealArray.prototype, "constructor", LimitedArray);
  Object.getOwnPropertyNames(RealArray.prototype).forEach(function (name) {
    const real = RealArray.prototype[name];
    if (typeof real !== "function" || name === "constructor" || name === "push") return;
    const writes = changes.indexOf(name) >= 0;
    define(RealArray.prototype, name, function () {
      if (writes && !extensible(this)) throw fixedList();
      if (this.length > MAX) throw tooBig("a list");
      return real.apply(this, arguments);
    });
  });
  const realPush = RealArray.prototype.push;
  define(RealArray.prototype, "push", function (x) {
    if (!extensible(this)) throw fixedList();
    return arguments.length === 1 ? realPush.call(this, x) : realPush.apply(this, arguments);
  });
  define(RealArray.prototype, Symbol.iterator, RealArray.prototype.values || RealArray.prototype[Symbol.iterator]);
  ["repeat", "padStart", "padEnd"].forEach(function (name) {
    const real = String.prototype[name];
    define(String.prototype, name, function (n, pad) {
      if (n * (name === "repeat" ? this.length : 1) > MAX) throw tooBig("a text");
      return pad === undefined ? real.call(this, n) : real.call(this, n, pad);
    });
  });

  // What they put together is counted before it is made: a short list of long texts is a huge text
  const text = function (x) { return x === null || x === undefined ? "" : String(x); };
  const realJoin = RealArray.prototype.join, realConcat = RealArray.prototype.concat;
  define(RealArray.prototype, "join", function (separator) {
    const between = separator === undefined ? "," : String(separator), parts = [];
    let size = 0;
    if (this.length > MAX) throw tooBig("a list");
    for (let i = 0; i < this.length; i++) {
      parts.push(text(this[i]));
      size += parts[i].length + between.length;
      if (size > MAX + between.length) throw tooBig("a text");
    }
    return realJoin.call(parts, between);
  });
  define(RealArray.prototype, "toString", function () { return this.join(); });
  define(RealArray.prototype, "concat", function () {
    let size = this.length;
    for (let i = 0; i < arguments.length; i++) size += RealArray.isArray(arguments[i]) ? arguments[i].length : 1;
    if (size > MAX) throw tooBig("a list");
    return realConcat.apply(this, arguments);
  });
  define(String.prototype, "concat", function () {
    let out = String(this);
    for (let i = 0; i < arguments.length; i++) {
      out += String(arguments[i]);
      if (out.length > MAX) throw tooBig("a text");
    }
    return out;
  });
  const realReplace = String.prototype.replace, realMatch = String.prototype.match;
  delete RegExp.prototype[Symbol.replace]; // the same without a limit; the engine's replace does not need it
  define(String.prototype, "replace", function (what, by) {
    const s = String(this), pattern = what instanceof RegExp;
    if (!pattern) what = String(what);
    let size = 0;
    if (typeof by === "function") {
      const out = realReplace.call(s, what, function () {
        const part = String(by.apply(undefined, arguments));
        size += part.length;
        if (size > MAX) throw tooBig("a text");
        return part;
      });
      if (out.length > MAX) throw tooBig("a text");
      return out;
    }
    const insert = String(by), last = pattern ? what.lastIndex : 0;
    let found = pattern ? realMatch.call(s, what) || [] : s.indexOf(what) >= 0 ? [what] : [];
    if (pattern) {
      what.lastIndex = last;
      if (!what.global) found = found.slice(0, 1); // the others are its groups
    }
    const times = found.length;
    size = s.length + times * insert.length;
    found.forEach(function (part) { size -= part.length; });
    // $&, $1: all matches together are at most the whole text; $`, $' and a group in a lookahead: each one is
    const wide = /\$[`']/.test(insert) || (pattern && what.source.indexOf("(?") >= 0);
    size += (insert.split("$").length - 1) * s.length * (wide ? times : 1);
    if (size > MAX) throw tooBig("a text");
    return realReplace.call(s, what, insert);
  });
  const realStringify = JSON.stringify;
  define(JSON, "stringify", function (value, pick, space) {
    let size = 0;
    const list = RealArray.isArray(pick) ? pick.map(String) : null;
    return realStringify(value, function (key, v) {
      if (list && key !== "" && !RealArray.isArray(this) && list.indexOf(key) < 0) return undefined;
      if (typeof pick === "function") v = pick.call(this, key, v);
      size += key.length + (typeof v === "string" || v instanceof String ? v.length : 1);
      if (size > MAX) throw tooBig("a text");
      return v;
    }, space);
  });

  // ---- what AIs write and this engine (ES2016) does not have ----
  define(RealArray.prototype, "at", function (i) { return this[i < 0 ? this.length + i : i]; });
  define(RealArray.prototype, "flat", function (depth) {
    depth = depth === undefined ? 1 : depth;
    const out = [];
    this.forEach(function (x) {
      if (RealArray.isArray(x) && depth > 0) x.flat(depth - 1).forEach(function (y) { out.push(y); });
      else out.push(x);
    });
    return out;
  });
  define(RealArray.prototype, "flatMap", function (fn, self) { return this.map(fn, self).flat(); });
  define(String.prototype, "replaceAll", function (a, b) {
    return a instanceof RegExp ? this.replace(a, b) : this.split(a).join(b);
  });
  define(Object, "fromEntries", function (entries) {
    const out = {};
    for (const e of entries) out[e[0]] = e[1];
    return out;
  });
  // The same on every computer: 1,234.5 (the real one follows the system's language)
  define(Number.prototype, "toLocaleString", function (language, options) {
    const digits = options && options.maximumFractionDigits !== undefined ? options.maximumFractionDigits : 3;
    const least = options && options.minimumFractionDigits || 0;
    let s = Math.abs(this).toFixed(Math.max(digits, least));
    while (s.indexOf(".") >= 0 && s.length - s.indexOf(".") - 1 > least && s[s.length - 1] === "0") s = s.slice(0, -1);
    if (s[s.length - 1] === ".") s = s.slice(0, -1);
    const parts = s.split(".");
    parts[0] = parts[0].replace(/\B(?=(\d{3})+(?!\d))/g, ",");
    return (this < 0 ? "-" : "") + parts.join(".");
  });

  Math.random = function () { return random(); };
  global.Array = LimitedArray;
  global.random = random;
  global.noise = noise;
  global.clamp = clamp;
  global.lerp = lerp;
  global.progress = progress;
  global.ease = ease;
  global.spring = spring;
  global.since = since;
  global.pulse = pulse;
  // The clock, raw memory and threads
  ["Date", "ArrayBuffer", "SharedArrayBuffer", "DataView", "Atomics", "Promise", "WeakMap", "WeakSet", "Int8Array",
   "Uint8Array", "Uint8ClampedArray", "Int16Array", "Uint16Array", "Int32Array", "Uint32Array", "Float32Array",
   "Float64Array"].forEach(function (name) { delete global[name]; });

  delete Function.prototype.connect; // Qt's signals
  delete Function.prototype.disconnect;

  // Everything a script can reach, functions and their properties too: one left open keeps state between pictures
  const freeze = Object.freeze, seen = new Set(), open = [];
  const reach = function (v) {
    if (v === null || (typeof v !== "object" && typeof v !== "function") || seen.has(v)) return;
    seen.add(v);
    open.push(v);
  };
  const freezeAll = function () {
    while (open.length > 0) {
      const o = open.pop();
      reach(Object.getPrototypeOf(o));
      Object.getOwnPropertyNames(o).concat(Object.getOwnPropertySymbols(o)).forEach(function (name) {
        const d = Object.getOwnPropertyDescriptor(o, name);
        if (!d) return;
        reach(d.value);
        reach(d.get);
        reach(d.set);
      });
      freeze(o);
    }
  };
  reach(global);
  [[][Symbol.iterator](), ""[Symbol.iterator](), new Map()[Symbol.iterator](), new Set()[Symbol.iterator](),
   function* () {}, (function* () {})(), giveWords, giveBeats].forEach(reach);
  freezeAll();

  // ---- ctx ----
  // The commands of `canvas` (CodeCanvas.h) on a plain object. A gradient is a plain object too, with the
  // number the canvas knows it by (one made up is checked there). Not in a WeakMap: Qt 6.8 crashes in it after a
  // garbage collection
  const facade = function (canvas) {
    const ctx = {}, number = Symbol("number");
    const property = function (name, get, set) {
      Object.defineProperty(ctx, name, {get: get, set: set, enumerable: true});
    };
    ["lineWidth", "lineCap", "lineJoin", "miterLimit", "lineDashOffset", "globalAlpha", "globalCompositeOperation", "font",
     "textAlign", "textBaseline", "letterSpacing", "shadowBlur", "shadowColor", "shadowOffsetX", "shadowOffsetY"].forEach(function (name) {
      property(name, function () { return canvas[name]; }, function (v) { canvas[name] = v; });
    });
    const paint = function (name, set) {
      property(name, function () { return canvas[name]; }, function (v) {
        const n = typeof v === "object" && v !== null ? v[number] : undefined;
        set.call(canvas, v, n === undefined ? -1 : n);
      });
    };
    paint("fillStyle", canvas.setFill);
    paint("strokeStyle", canvas.setStroke);
    ["save", "restore", "translate", "rotate", "scale", "transform", "setTransform", "resetTransform", "beginPath", "closePath",
     "moveTo", "lineTo", "bezierCurveTo", "quadraticCurveTo", "arc", "ellipse", "arcTo", "rect", "roundRect", "fill", "stroke",
     "clip", "fillRect", "strokeRect", "clearRect", "setLineDash", "getLineDash", "fillText", "strokeText", "measureText",
     "drawImage", "imageSize"].forEach(function (name) {
      const real = canvas[name];
      ctx[name] = function () { return real.apply(canvas, arguments); };
    });
    ["createLinearGradient", "createRadialGradient", "createConicGradient"].forEach(function (name) {
      const real = canvas[name];
      ctx[name] = function () {
        const n = real.apply(canvas, arguments);
        const gradient = {addColorStop: freeze(function (at, color) {
          if (arguments.length < 2) throw new TypeError("addColorStop(place, color)");
          canvas.addColorStop(n, at, color);
        })};
        freeze(gradient.addColorStop.prototype);
        gradient[number] = n;
        return freeze(gradient);
      };
    });
    Object.defineProperty(ctx, Symbol.toStringTag, {value: "ctx"}); // what messages call it
    reach(ctx);
    freezeAll();
    return ctx;
  };

  // Errors only leave as Error objects (anything else thrown would look like a result)
  const guarded = function (fn) {
    /(?:)/.exec(""); // RegExp.$1 and the like: not those of the picture before
    try {
      return fn();
    } catch (e) {
      if (e instanceof Error) throw e;
      throw new Error("the script threw: " + String(e));
    }
  };
  return {
    seed: function (s) { seed = s | 0; state = Math.imul(s | 0, 0x9e3779b1) ^ 0x5bd1e995; },
    open: facade,
    params: function (script) {
      silence();
      return guarded(function () { return script().params; });
    },
    draw: function (script, ctx, t, w, h, input, from) {
      hear(from, t);
      // A param of that name takes the place
      if (!("words" in input)) Object.defineProperty(input, "words", {get: giveWords, enumerable: true});
      if (!("beats" in input)) Object.defineProperty(input, "beats", {get: giveBeats, enumerable: true});
      try {
        return guarded(function () {
          const s = script();
          if (typeof s.draw !== "function") throw new Error("the script has no function draw(ctx, t, w, h, input)");
          s.draw(ctx, t, w, h, input);
        });
      } finally {
        silence();
      }
    }
  };
})(this)
