// Before and after
const params = {
  title: "Views per week",
  before: {type: "number", label: "Before", default: 38},
  after: {type: "number", label: "After", default: 96},
  unit: "k",
  tint: "#f2b84b",
};

function draw(ctx, t, w, h, input) {
  // Laid out in units of 1/100 of the shorter side, centred: fits every format
  const u = Math.min(w, h) / 100;
  ctx.fillStyle = "#14181d";
  ctx.fillRect(0, 0, w, h);
  ctx.translate(w / 2, h / 2);
  ctx.textAlign = "center";

  // 0 s: the title, a line draws itself under it
  ctx.globalAlpha = progress(t, 0, 0.3);
  ctx.font = `800 ${9 * u}px sans-serif`;
  ctx.fillStyle = "#f4f1ea";
  ctx.fillText(input.title, 0, -33 * u, 90 * u);
  ctx.globalAlpha = 1;
  ctx.fillStyle = input.tint;
  const line = 30 * u * ease.out(progress(t, 0.2, 0.5));
  ctx.fillRect(-line / 2, -28 * u, line, 0.8 * u);

  // 0.6 s: the first bar grows; 1.8 s: the second one passes it
  const most = Math.max(1, Math.abs(input.before), Math.abs(input.after));
  const bar = (x, value, start, color) => {
    const k = ease.inOut(progress(t, start, 0.8));
    const height = 48 * u * Math.abs(value) / most * k;
    ctx.fillStyle = color;
    ctx.beginPath();
    ctx.roundRect(x - 11 * u, 34 * u - height, 22 * u, height, [2 * u, 2 * u, 0, 0]);
    ctx.fill();
    ctx.globalAlpha = progress(t, start, 0.2);
    ctx.fillStyle = "#f4f1ea";
    ctx.font = `800 ${8 * u}px sans-serif`;
    ctx.fillText(Math.round(value * k) + input.unit, x, 31 * u - height);
    ctx.globalAlpha = 1;
  };
  bar(-16 * u, input.before, 0.6, "#5b6672");
  bar(16 * u, input.after, 1.8, input.tint);
  ctx.fillStyle = "#3a434d";
  ctx.fillRect(-36 * u, 34 * u, 72 * u, 0.6 * u);

  // 3.1 s: what it comes to
  const s = spring(t - 3.1);
  if (s > 0) {
    const gain = input.after - input.before;
    ctx.translate(0, 43 * u);
    ctx.scale(s, s);
    ctx.font = `700 ${7 * u}px sans-serif`;
    ctx.fillStyle = input.tint;
    ctx.fillText((gain > 0 ? "+" : "") + Math.round(gain) + input.unit, 0, 2.5 * u);
  }
}
