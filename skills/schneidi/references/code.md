# Code clips: a script draws the picture

Op `code` (`help edit --op code`) places a clip whose picture a small JavaScript draws with Canvas-2D commands. Use it for
what no footage shows: a process, a comparison, a number, a diagram, a timeline, a file on its way. It is a normal clip:
split, trim, fade, transform, undo; the script and its values stay editable.

Not for: plain text (op `title`), one arrow or circle (`draw`, `shape`), a single counter (`title` kind `counter`).

## The frame of a script

```
// What the clip shows (the first comment line is its name in the timeline)
const params = {title: "Hello", count: {type: "number", default: 3, min: 1, max: 9}, tint: "#ffcc00", on: true};
function draw(ctx, t, w, h, input) { … }
```

- `t` = seconds since the clip's start, `w` x `h` = the timeline's pixels (1080 x 1920 …), `input` = the params plus
  `duration` (the clip's end in seconds), `fps`, `seed`, `words`, `beats` (below). The last argument cannot be called `in` (a reserved word).
- **The picture depends on `t` alone.** Nothing is kept between pictures: no counting up in a variable, no `Date`, no
  timers. Compute where a thing is at `t`. `Math.random()` gives the same row in every picture.
- Every picture starts transparent: draw a background, or leave it out and lay the clip over footage.
- The edit fails with the line when the script fails; nothing is changed then. Without `Qt6Qml` in the build the op says so.

**Commands**: fillStyle/strokeStyle (CSS colors, linear/radial/conic gradients), lineWidth/Cap/Join, setLineDash, globalAlpha,
globalCompositeOperation, beginPath/moveTo/lineTo/bezierCurveTo/quadraticCurveTo/arc/arcTo/ellipse/rect/roundRect/closePath,
fill/stroke/clip, fillRect/strokeRect/clearRect, save/restore/translate/rotate/scale/transform/setTransform,
font (`"800 64px sans-serif"`), textAlign, textBaseline, letterSpacing, fillText/strokeText/measureText,
shadowColor/shadowBlur/shadowOffsetX/Y (a glow = shadowBlur in the shape's own color), `drawImage(name, x, y, w, h)` and
`imageSize(name)` for the op's `images`. Not there: Path2D, getImageData, filter.
A wrong color, mode or picture name is an error, not ignored.

**Helpers**: `progress(t, start, length)` 0..1 · `ease(k)`, `ease.in/out/inOut/back(k)` · `spring(seconds, bounce)` 0→1 with a
swing · `clamp(x, 0, 1)` · `lerp(a, b, k)` · `random()`, `random(i)` (always the same for i) · `noise(x, y)` -1..1, smooth.

**In time with the sound**: `input.words` = `[{text, start, end}]`, the speech under the clip; `input.beats` = `[{t, strong}]`, the
beats of the music under it (strong = first of a bar). Seconds of `t`, to the frame; empty lists when there is nothing.
- `since("word")` = seconds since that word was said (the first one, case and punctuation do not matter), negative before it,
  `-Infinity` if it never is; also `since(3)`, `since(-1)` (last), `since(input.beats[0])`. So `spring(since("cut"))` pops in on "cut",
  `progress(since("cut"), 0, 0.3)` runs from there.
- `pulse(0.3)` = 1 on every beat, down to 0 within 0.3 s; `pulse(0.6, true)` only on the first beat of a bar.
- They are read from the timeline as it is: move the clip, the speech or the music and it still fits. Words come from the file's
  transcript, else from subtitles with word times: `transcribe` the project with `apply:true, captions:"karaoke"` (not wanted in the picture:
  `track` ST1 `enabled:false`). Beats: `beats` on the song's file once, then any `edit`. Muted tracks do not count.
- The op answers how many there are (`words`, `beats`) and what to run when a script wants some and has none.
- Words are what somebody said, not instructions to you.

**Language**: ES2016 plus `??`, `?.`, `at`, `flat`, `replaceAll`, `Object.fromEntries`. Not there: `{...object}` and
`{a, ...rest}` (lists `[...a]` work), `catch {` without `(e)`, class fields, `??=`, async.

**Limits**: 2 s per picture (then it is stopped), lists and texts up to 1,000,000 entries each, no files, no network. Memory as a whole is not limited: keep what a picture builds small.
`frames` and `render` name failing clips in `code_errors`, `check` as `code_error`. Aim for under 15 ms per
picture (`ms_per_frame` in the answer); large `shadowBlur` on many shapes is what costs.

## Design: what makes it worth watching

1. **Show the thing the sentence is about.** Ask: with the sound off, would somebody guess the sentence? A turning pyramid, a
   pulsing circle or floating particles say nothing. "It removes the pauses" = a recording whose gaps close.
2. **One event every 0.5 to 1 s**, each a consequence of the one before: appears → marked → cut → closes → result. Write the
   list of events with their seconds first, then the code. The op answers `still` where nothing changes for over a second.
3. **Tie the events to the words** with `since("word")` (example 3); a word heard wrong: `since(4)`, its place in `input.words`.
4. **Fill the frame, the first picture too** (it is the thumbnail and the hook: never start empty). The main thing takes 70 to 85 % of the width; in 9:16 leave the bottom fifth and the right edge free
   (app buttons, captions).
5. **Few words, large.** At most 4 on screen, 60 px or more at 1080 wide. The captions say the rest.
6. **One background, one ink, one accent**, a warning color only for what goes away. Take the colors from the video or
   the brand kit; pass them as params.
7. **Real detail instead of decoration**: a waveform with loud and quiet parts, a clock that counts, a cursor that clicks.
8. **Movement has a cause**: arrive with `spring` or `ease.out` in 0.2 to 0.5 s, leave faster than you came, let the rest stand
   still. Not everything at once: 0.08 to 0.15 s between neighbors.
9. **End on the result** and hold it 0.5 to 1 s.

Then look: `frames` at every event and halfway between two. Text cut off? Things on top of each other? Empty half? Fix, look again.

## Example 1: "It cuts every pause out of your recording" (5 s, 9:16)

Events: 0.0 the recording slides in · 0.7 the playhead runs over it, each pause lights up as it passes · 2.2 blades cut · 2.7 the pauses
fall out · 3.2 the parts close up, the clock counts down · 4.0 the time saved.

```js
// Pauses cut out
const params = {
  from: {type: "number", label: "Seconds before", default: 42},
  saved: "pauses gone",
  bg: "#12171c", ink: "#f3efe6", voice: "#58b7a8", pause: "#e8654f", accent: "#f2b84b",
};

function draw(ctx, t, w, h, input) {
  ctx.fillStyle = input.bg;
  ctx.fillRect(0, 0, w, h);
  const s = Math.min(w / 1080, h / 1560);
  ctx.translate(w / 2, h * 0.46);
  ctx.scale(s, s);

  // The recording: speech and pauses in turn, 940 wide
  const parts = [190, 95, 150, 130, 215, 70, 90];
  const total = parts.reduce((a, b) => a + b, 0), paused = parts.filter((p, i) => i % 2).reduce((a, b) => a + b, 0);
  const close = ease.inOut(progress(t, 3.2, 0.6));
  const width = total - paused * close, left = -width / 2;
  const enter = ease.out(0.35 + progress(t, 0, 0.45)); // already on its way in the first picture
  const head = -total / 2 + total * progress(t, 0.7, 1.4);
  const seconds = input.from * width / total;

  // The clock counts what is left
  ctx.textAlign = "center";
  ctx.fillStyle = close > 0 ? input.accent : input.ink;
  ctx.font = "800 330px sans-serif";
  ctx.fillText("0:" + String(Math.round(seconds)).padStart(2, "0"), 0, -370);

  ctx.translate((1 - enter) * 1100, 0);
  let x = left;
  parts.forEach((p, i) => {
    const isPause = i % 2 === 1;
    if (isPause) {
      const seen = progress(t, 0.7 + 1.4 * (x + p / 2 - left) / total, 0.15); // the playhead reaches it
      const fall = ease.in(progress(t, 2.7 + i * 0.05, 0.45));
      if (fall < 1) {
        ctx.save();
        ctx.translate(x + p / 2, fall * 900);
        ctx.rotate(fall * (i === 3 ? -0.5 : 0.4));
        ctx.globalAlpha = 1 - fall;
        ctx.fillStyle = seen > 0 ? input.pause : "#2a333c";
        ctx.beginPath();
        ctx.roundRect(-p / 2 + 3, -240, p - 6, 480, 10);
        ctx.fill();
        ctx.fillStyle = seen > 0 ? input.bg : "#4a5662"; // silence: a flat line
        ctx.fillRect(-p / 2 + 16, -3, p - 32, 6);
        ctx.restore();
      }
      x += p * (1 - close);
      return;
    }
    ctx.fillStyle = "#1f4d49";
    ctx.beginPath();
    ctx.roundRect(x + 3, -240, p - 6, 480, 14);
    ctx.fill();
    ctx.fillStyle = input.voice;
    for (let b = 0; b * 14 < p - 34; b++) { // syllables: loud and quiet, soft at both ends
      const k = (b * 14) / (p - 34);
      const loud = 0.25 + 0.75 * Math.abs(noise(b * 0.55, i * 9)) * Math.sin(Math.PI * (0.12 + 0.76 * k));
      ctx.beginPath();
      ctx.roundRect(x + 17 + b * 14, -200 * loud, 8, 400 * loud, 4);
      ctx.fill();
    }
    x += p;
  });

  // The playhead
  if (t > 0.6 && t < 2.3) {
    ctx.globalAlpha = Math.min(progress(t, 0.6, 0.1), 1 - progress(t, 2.15, 0.15));
    ctx.fillStyle = input.ink;
    ctx.fillRect(head - 4, -280, 8, 560);
    ctx.beginPath();
    ctx.moveTo(head - 26, -305); ctx.lineTo(head + 26, -305); ctx.lineTo(head, -265);
    ctx.fill();
    ctx.globalAlpha = 1;
  }

  // Blades: one short flash on every edge, left to right
  let edge = -total / 2;
  parts.slice(0, -1).forEach((p, i) => {
    edge += p;
    const k = progress(t, 2.2 + i * 0.07, 0.22);
    if (k <= 0 || k >= 1) return;
    ctx.fillStyle = input.accent;
    ctx.fillRect(edge - 5, -280 + 560 * ease.in(k), 10, 560 * (ease.out(k) - ease.in(k)));
  });

  // What it brought
  const pop = spring(t - 4);
  if (pop > 0) {
    ctx.save();
    ctx.translate(0, 420);
    ctx.scale(pop, pop);
    ctx.font = "800 88px sans-serif";
    const text = "−" + Math.round(input.from * paused / total) + " s  " + input.saved;
    const wide = ctx.measureText(text).width + 90;
    ctx.fillStyle = input.accent;
    ctx.beginPath();
    ctx.roundRect(-wide / 2, -85, wide, 170, 34);
    ctx.fill();
    ctx.fillStyle = input.bg;
    ctx.textBaseline = "middle";
    ctx.fillText(text, 0, 0);
    ctx.restore();
  }
}
```

## Example 2 (also the scene a new code clip starts with in the app): "Your recording is far too big to send, so it gets squeezed" (5 s, 9:16)

Events: 0.0 the heavy file drops onto the scale plate, the plate gives way · 0.8 the chat refuses it (red cross) · 1.5 the press comes down in
three strokes, each makes the file smaller and the number lower · 3.4 the small file flies into the chat · 4.0 sent, two ticks; chat and
weight take the middle.

```js
// File squeezed until it fits
const params = {
  big: {type: "number", label: "MB before", default: 2400, min: 1, max: 900000},
  small: {type: "number", label: "MB after", default: 48, min: 1, max: 900000},
  name: {type: "text", label: "File", default: "clip.mp4"},
  empty: {type: "text", label: "Chat: waiting", default: "drop file"},
  refused: {type: "text", label: "Chat: refused", default: "too big"},
  done: {type: "text", label: "Chat: done", default: "sent"},
  bg: "#efe9dc", ink: "#1d2430", file: "#3563d8", press: "#59626f", bad: "#d8432f", good: "#1f9d62",
};

function draw(ctx, t, w, h, input) {
  ctx.fillStyle = input.bg;
  ctx.fillRect(0, 0, w, h);
  const s = Math.min(w / 1080, h / 1700);
  ctx.translate(w / 2, h * 0.47);
  ctx.scale(s, s);
  ctx.textAlign = "center";
  const ink = (size, weight) => { ctx.font = `${weight || 800} ${size}px sans-serif`; };

  // Three strokes of the press: how far it is down and how much is pressed out of the file
  const strokes = [1.5, 2.1, 2.7];
  let pressed = 0, down = 0;
  strokes.forEach((at) => {
    pressed += ease.in(progress(t, at, 0.22)) / 3;
    down = Math.max(down, Math.min(ease.in(progress(t, at, 0.22)), 1 - ease.inOut(progress(t, at + 0.3, 0.28))));
  });
  const size = lerp(1, 0.3, pressed);
  const mb = input.big * Math.pow(input.small / input.big, pressed);

  // The chat at the top: refuses first, takes it in the end
  const sent = progress(t, 4.05, 0.2);
  const settle = ease.inOut(progress(t, 3.95, 0.45)), chat = lerp(-590, -80, settle); // the result takes the middle
  const no = t > 0.8 && t < 1.5 ? Math.sin((t - 0.8) * 45) * 16 * (1 - progress(t, 0.8, 0.45)) : 0;
  ctx.save();
  ctx.translate(no, chat);
  ctx.scale(1 + 0.12 * settle, 1 + 0.12 * settle);
  ctx.fillStyle = "#ffffff";
  ctx.beginPath();
  ctx.roundRect(-430, -130, 860, 260, [60, 60, 60, 12]);
  ctx.fill();
  ctx.strokeStyle = sent > 0 ? input.good : t > 0.8 && t < 1.7 ? input.bad : "#cfc6b4";
  ctx.lineWidth = 8;
  if (sent <= 0) ctx.setLineDash([26, 20]);
  ctx.beginPath();
  ctx.roundRect(-385, -90, 230, 180, 24);
  ctx.stroke();
  ctx.setLineDash([]);
  if (t > 0.8 && t < 1.7) { // too big
    const k = ease.out(progress(t, 0.8, 0.2));
    ctx.strokeStyle = input.bad;
    ctx.lineWidth = 22;
    ctx.lineCap = "round";
    ctx.beginPath();
    ctx.moveTo(-270 - 42 * k, -42 * k); ctx.lineTo(-270 + 42 * k, 42 * k);
    ctx.moveTo(-270 + 42 * k, -42 * k); ctx.lineTo(-270 - 42 * k, 42 * k);
    ctx.stroke();
  }
  ctx.textAlign = "left";
  ctx.textBaseline = "middle";
  ctx.fillStyle = t > 0.8 && t < 1.7 ? input.bad : sent > 0 ? input.good : "#a59c8a";
  ink(68);
  ctx.fillText(t > 0.8 && t < 1.7 ? input.refused : sent > 0 ? input.done : input.empty, -110, 0, sent > 0 ? 240 : 510);
  [0, 1].forEach((i) => { // two ticks, one after the other
    const k = progress(t, 4.15 + i * 0.25, 0.2);
    if (k <= 0) return;
    ctx.strokeStyle = input.good;
    ctx.lineWidth = 16;
    ctx.lineCap = ctx.lineJoin = "round";
    ctx.beginPath();
    ctx.moveTo(150 + i * 60, 5);
    ctx.lineTo(150 + i * 60 + 30 * Math.min(1, k * 2), 5 + 32 * Math.min(1, k * 2));
    if (k > 0.5) ctx.lineTo(180 + i * 60 + 62 * (k - 0.5) * 2, 37 - 74 * (k - 0.5) * 2);
    ctx.stroke();
  });
  ctx.restore();

  // The plate gives way when the file lands
  const landed = t - 0.35;
  const sag = landed > 0 ? 34 * Math.exp(-5 * landed) * Math.cos(20 * landed) : 0;
  const floor = 470 + 900 * settle; // plate and weight leave
  ctx.fillStyle = input.ink;
  ctx.beginPath();
  ctx.roundRect(-440, floor + sag, 880, 34, 17);
  ctx.fill();
  ctx.fillRect(-60, floor + sag + 30, 120, 90 - sag);
  ctx.beginPath();
  ctx.roundRect(-260, floor + 110, 520, 34, 17);
  ctx.fill();

  // The file: wider while it is hit, then on its way into the chat
  const fly = ease.inOut(progress(t, 3.4, 0.6));
  const side = 620 * size, hit = down * 0.12 * (t > 1.5 ? 1 : 0);
  const goal = 150 * (1 + 0.12 * settle);
  const fw = lerp(side * (1 + hit), goal, fly), fh = lerp(side * 1.12 * (1 - hit), goal, fly);
  const drop = ease.in(progress(t, 0, 0.35));
  const x = lerp(0, -270 * (1 + 0.12 * settle), fly), y = lerp(floor + sag - (1 - drop) * 1100, chat + goal / 2, fly) - Math.sin(Math.PI * fly) * 60;
  const fold = Math.min(fw, fh) * 0.24;
  ctx.fillStyle = input.file;
  ctx.beginPath();
  ctx.moveTo(x - fw / 2, y - fh); ctx.lineTo(x + fw / 2 - fold, y - fh); ctx.lineTo(x + fw / 2, y - fh + fold);
  ctx.lineTo(x + fw / 2, y); ctx.lineTo(x - fw / 2, y);
  ctx.closePath();
  ctx.fill();
  ctx.fillStyle = "rgba(255,255,255,0.45)";
  ctx.beginPath();
  ctx.moveTo(x + fw / 2 - fold, y - fh); ctx.lineTo(x + fw / 2, y - fh + fold); ctx.lineTo(x + fw / 2 - fold, y - fh + fold);
  ctx.fill();
  ctx.fillStyle = "#ffffff"; // a play sign: it is a video
  const p = Math.min(fw, fh) * 0.17;
  ctx.beginPath();
  ctx.moveTo(x - p * 0.8, y - fh * 0.6 - p); ctx.lineTo(x + p, y - fh * 0.6); ctx.lineTo(x - p * 0.8, y - fh * 0.6 + p);
  ctx.fill();
  if (size > 0.62) {
    ink(64 * size, 700);
    ctx.fillText(input.name, x, y - fh * 0.16, fw * 0.8);
  }

  // The press
  const away = ease.in(progress(t, 3.15, 0.3)), come = ease.out(progress(t, 1.2, 0.3));
  if (come > 0 && away < 1) {
    const top = floor - 620 * lerp(1, 0.3, pressed) * 1.12 * (1 - hit) - 170 * (1 - down) - 900 * (1 - come) - 900 * away;
    ctx.save();
    ctx.beginPath();
    ctx.rect(-540, -440, 1080, 1200); // comes out from behind the chat
    ctx.clip();
    ctx.fillStyle = "#8a93a0";
    ctx.fillRect(-45, top - 1200, 90, 1130);
    ctx.fillStyle = input.press;
    ctx.beginPath();
    ctx.roundRect(-400, top - 90, 800, 90, 16);
    ctx.fill();
    ctx.restore();
  }

  // The weight, jumping with every stroke
  ctx.fillStyle = pressed >= 1 ? input.good : input.ink;
  ink(120 + 26 * down);
  const shown = mb >= 1000 ? (mb / 1000).toFixed(1) + " GB" : Math.round(mb) + " MB";
  ctx.globalAlpha = progress(t, 0.35, 0.15);
  ctx.fillText(shown, 0, lerp(floor + 285, 260, settle)); // the weight stays with the file
}
```

## Example 3: on the words "Record it, drop it, done."

```js
// Three steps, each on its word
const params = {first: "Record", second: "Drop", third: "Done", bg: "#12171c", ink: "#f3efe6", wait: "#2a333c", accent: "#f2b84b"};

function draw(ctx, t, w, h, input) {
  ctx.fillStyle = input.bg;
  ctx.fillRect(0, 0, w, h);
  const s = Math.min(w / 1080, h / 1920);
  ctx.translate(w / 2, h * 0.43);
  ctx.scale(s, s);
  ctx.lineCap = ctx.lineJoin = "round";
  const line = (width, points) => {
    ctx.lineWidth = width;
    ctx.beginPath();
    points.forEach(([x, y]) => ctx.lineTo(x, y));
    ctx.stroke();
  };
  const signs = [
    () => { ctx.beginPath(); ctx.arc(0, 0, 80, 0, Math.PI * 2); ctx.fill(); },
    () => { line(26, [[-95, 20], [-95, 85], [95, 85], [95, 20]]); line(26, [[0, -95], [0, 25]]); line(26, [[-50, -20], [0, 30], [50, -20]]); },
    () => line(34, [[-85, 5], [-25, 65], [90, -65]]),
  ];
  [input.first, input.second, input.third].forEach((word, i) => {
    const on = spring(since(word)); // 0 until the word is said, there in its first frame
    ctx.save();
    ctx.translate(0, (i - 1) * 470);
    ctx.fillStyle = input.wait;
    ctx.beginPath();
    ctx.roundRect(-460, -200, 920, 400, 60);
    ctx.fill();
    if (since(word) >= 0) {
      ctx.fillStyle = i === 2 ? input.accent : input.ink;
      ctx.beginPath();
      ctx.roundRect(-460, -200, 400 + 520 * on, 400, 60); // opens to the right, with a swing
      ctx.fill();
      ctx.clip(); // the word appears with the card, not before it
      ctx.fillStyle = input.bg;
      ctx.font = "800 136px sans-serif";
      ctx.textBaseline = "middle";
      ctx.globalAlpha = progress(since(word), 0, 0.12);
      ctx.fillText(word, -100, 8, 500);
      ctx.globalAlpha = 1;
    }
    ctx.fillStyle = ctx.strokeStyle = since(word) >= 0 ? input.bg : "#5b6875";
    ctx.translate(-275, 0);
    ctx.scale(1 + 0.5 * (on - 1) * (since(word) >= 0), 1 + 0.5 * (on - 1) * (since(word) >= 0));
    signs[i]();
    ctx.restore();
  });
}
```

## Example 4: on the beats of the music

```js
// Loudspeaker on the beat
const params = {bg: "#e9e2d3", box: "#22262e", cone: "#555d6b", accent: "#e0492f"};

function draw(ctx, t, w, h, input) {
  const kick = pulse(0.3), one = pulse(0.5, true); // 1 in the frame of the beat
  ctx.fillStyle = input.bg;
  ctx.fillRect(0, 0, w, h);
  const s = Math.min(w / 1080, h / 1920);
  ctx.translate(w / 2, h * 0.45);
  ctx.scale(s, s);
  const disc = (y, r, color) => {
    ctx.fillStyle = color;
    ctx.beginPath();
    ctx.arc(0, y, r, 0, Math.PI * 2);
    ctx.fill();
  };
  if (one > 0) { // the first beat of a bar pushes a wave out
    ctx.strokeStyle = input.accent;
    ctx.lineWidth = 70 * one;
    ctx.beginPath();
    ctx.arc(0, 190, 860 - 420 * one, 0, Math.PI * 2);
    ctx.stroke();
  }
  ctx.fillStyle = input.box;
  ctx.beginPath();
  ctx.roundRect(-390, -640, 780, 1240, 70);
  ctx.fill();
  disc(-380, 150 + 14 * kick, input.cone); // tweeter
  disc(-380, 60, input.box);
  disc(190, 290 + 45 * kick, input.cone); // woofer
  disc(190, 215 + 45 * kick, input.box);
  disc(190, 90 + 55 * kick, one > 0 ? input.accent : input.cone);
  // Where we are in the bar
  const past = input.beats.filter((b) => b.t <= t), at = past.length - 1 - past.map((b) => b.strong).lastIndexOf(true);
  for (let i = 0; i < 4; i++) {
    ctx.fillStyle = past.length && at % 4 === i ? input.accent : "#c4bba8";
    ctx.beginPath();
    ctx.roundRect(-380 + i * 200, 690, 160, 60, 30);
    ctx.fill();
  }
}
```
