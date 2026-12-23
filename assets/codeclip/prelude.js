// What every code clip script finds besides `ctx` (src/engine/picture/CodeScene.cpp evaluates this once per engine):
// the helpers, a seeded Math.random, size limits for lists and texts, then everything is frozen, so that nothing a
// script leaves behind can reach the next picture. Returns what the C++ side calls.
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
  define(RealArray.prototype, "constructor", LimitedArray);
  Object.getOwnPropertyNames(RealArray.prototype).forEach(function (name) {
    const real = RealArray.prototype[name];
    if (typeof real !== "function" || name === "constructor" || name === "push" || name === "pop") return;
    define(RealArray.prototype, name, function () {
      if (this.length > MAX) throw tooBig("a list");
      return real.apply(this, arguments);
    });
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
  define(String.prototype, "replace", function (what, by) {
    const s = String(this);
    let size = s.length;
    if (typeof by === "function") {
      return realReplace.call(s, what, function () {
        const part = String(by.apply(undefined, arguments));
        size += part.length;
        if (size > MAX) throw tooBig("a text");
        return part;
      });
    }
    const insert = String(by);
    const times = what instanceof RegExp && what.global ? (realMatch.call(s, what) || []).length : 1;
    size += times * insert.length;
    // $&, $1: all matches together are at most the whole text; $`, $' and a group in a lookahead: each one is
    const wide = /\$[`']/.test(insert) || (what instanceof RegExp && what.source.indexOf("(?") >= 0);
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
      size += key.length + (typeof v === "string" ? v.length : 1);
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
  // The clock, raw memory and threads
  ["Date", "ArrayBuffer", "SharedArrayBuffer", "DataView", "Atomics", "Promise", "WeakMap", "WeakSet", "Int8Array",
   "Uint8Array", "Uint8ClampedArray", "Int16Array", "Uint16Array", "Int32Array", "Uint32Array", "Float32Array",
   "Float64Array"].forEach(function (name) { delete global[name]; });

  // Everything a script can reach, functions and their properties too: one left open keeps state between pictures
  const freeze = Object.freeze, seen = new Set(), open = [global];
  const reach = function (v) {
    if (v === null || (typeof v !== "object" && typeof v !== "function") || seen.has(v)) return;
    seen.add(v);
    open.push(v);
  };
  seen.add(global);
  [[][Symbol.iterator](), ""[Symbol.iterator](), new Map()[Symbol.iterator](), new Set()[Symbol.iterator](),
   function* () {}, (function* () {})()].forEach(reach);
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
    open: function (ctx) { Object.preventExtensions(ctx); return ctx; },
    params: function (script) { return guarded(function () { return script().params; }); },
    draw: function (script, ctx, t, w, h, input) {
      return guarded(function () {
        const s = script();
        if (typeof s.draw !== "function") throw new Error("the script has no function draw(ctx, t, w, h, input)");
        s.draw(ctx, t, w, h, input);
      });
    }
  };
})(this)
