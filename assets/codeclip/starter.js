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
