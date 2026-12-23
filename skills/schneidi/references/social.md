# Short, Reel, TikTok (vertical 9:16)

Goal: a vertical video that works on a phone, muted, in the first two seconds.

## One call: `short`
From recordings to a finished short in one step, e.g. a game clip:
`short` with `files` `["/clips/cs2/cs2_clip_….mkv"]` (CLI: `schneidi-cli short /clips/cs2/cs2_clip_….mkv`).
It runs the steps below with the usual commands and answers with `out`, `length_s`, the `moments` it used, `done`
(every step), `check` (what it fixed, what is left), `notes` (+ `note_keys`) and `sheet` (8 frames of the video):
1. `highlights` per file - with the kill feed of `game` (`cs2`, `valorant`; by default from the folder or file name,
   `none` = loud moments only), the best ones within `min_s`..`max_s` (default 15-45 s). A moment starts at most
   1.5 s before its first hit (loud moments: their first peak) and is padded only after it - up to 6 s after its
   last hit, never past the player's death (CS2: the red death screen; it ends 0.7 s after it, before the
   spectating). When the moments do not reach `min_s` that way the short stays shorter (`note_keys`
   `short_shorter`) - `min_s` is a wish, not a force. Game recordings also give laughter and shouts in a voice
   stream (Mikrofon, Discord: reason `voice_laughter`/`voice_shout`, from the sentence before it) as moments below
   a kill, and a replay clip of up to 60 s without any moment gives its end (`clip_end_death` around the player's
   death, `clip_end_loud`, `clip_end`; below every found moment). Nothing at all = the end of the recording.
2. A timeline "Short-Schnitt" with them (`keep`) in the recordings' shape, then the `aspect` copy "Short"
   (`9:16` default, `1:1`, `4:5`) with `reframe` (`auto` default, `center`, `fit`); game footage keeps its kill
   feed readable at the top (`keep`, below). A mild zoom punch on each kill's hit (`accents` `punch` default, `off`;
   only the punch, no flash or shake). Sound (`audio_stream` `auto`, the default for game footage): the game
   streams, plus each voice stream that speaks or laughs inside a moment, the game ducked 6 dB under it (captions
   then come from it); `game` = only the game sound.
3. Word captions (`captions` `karaoke` default, `word`, `off`; `language`) - only when whisper is installed. Otherwise
   a note with the install command; it never installs: ask the user first.
   Effect sounds only on request: `sfx` `off` (default) or `mild` (a soft whoosh on the hard cuts, a hit on the
   kills, sparingly - op `sfx`).
4. `check` for the platform `for` (`shorts` default, `reels`, `tiktok`: length limit, -14 LUFS, true peak) and its sound
   fix (limiter, fader) applied.
5. `render` with the platform's preset into `out` (default `<first file>-short.mp4` beside it, numbered; an existing
   `out` needs `overwrite`). The project (`project`, default beside `out`) keeps both timelines for reworking.
Without `files`: `project` (also `"@app"`) and `timeline` = an existing cut to turn into the short. Look at the
result yourself afterwards: the answer's `sheet` (`<out>-sheet.jpg`, `sheet:false` = none; more with `frames`) - one
call does not replace that.

**Choose first, then cut**: `direct` with `recipe` `short` suggests the moments (up to 3 `variants` without shared
moments, each with a `reason` like "2 kills (multi kill)" or "laughter (2.1 s)") and changes nothing; show them or
pick yourself, then `direct` `session` `'d3-7f2a'` `apply` `{"on":"all"}` (or `on:[1,3]`, `adjust`, `order`, `variant:2`)
builds the cut and the 9:16 copy as one edit (`plan:true` = a plan first), leveled to -14 LUFS like `short`. A hook
starts on the action: a hard cut in its lead-in (a CS2 round restarting after the round-end screen) moves its start
there (label `hook_trimmed`). Then captions: `direct` with `project` and
`finish` `{"timeline": <the answer's timeline>}` adds word captions (`captions` karaoke|word|off; whisper needed) and,
only on request, `sfx` `"mild"` as one more edit; render after that as usual.

**A template instead**: `short-hook` (hook text over the first clip, three clips, music) or a user's own short
template - `templates` `fill` with the clips and the hook text ([templates.md](templates.md)).

## Format
- New project `width` 1080, `height` 1920 (or `template` "vertical"), frame rate of the material (`new` with `media` takes it from the first video). (`render` `size`
  only letterboxes a landscape timeline into a portrait file - that is not a vertical edit.) In an existing project
  (the one open in the app, `@app`, a 16:9 edit): a timeline of its own resolution next to it,
  `{"op":"new_timeline","name":"Short","aspect":"9:16"}` (or `{"op":"format","timeline":"Short","aspect":"9:16"}`
  for one that exists) - never `format` without `timeline` there, that turns every timeline portrait. A 16:9
  timeline placed into the short (`place_timeline`) is fitted like a 16:9 clip. Game recordings with a
  Mix stream next to the single streams: `template` "game" with `width` 1080, `height` 1920 mutes the Mix (else
  everything plays twice). `short` keeps the game sound of game recordings (a known game, or a Mix next to Discord/Spotify)
  plus the voice streams heard in its moments (`audio_stream` "auto"; music never); "game" = only the game sound, "all"
  or stream names choose yourself. By hand: `keep` with `audio_streams`, then `duck` with `track` "System Output" `by` "Mikrofon".
- **The short of an existing 16:9 edit in one call**: `{"op":"new_timeline","from":"<edit>","aspect":"9:16",
  "reframe":"auto"}` copies the edit (clips, titles, sound) into a new 9:16 timeline and reframes every video clip;
  mattes fill the new frame and titles, plates and logos in the apps' zones move into the safe area (check them
  with `frames` `"guides":true`; animated ones stay where they were).
  Clips already in a 9:16 timeline: `{"op":"reframe"}` (all) or with `clips`/`track`.
- A 16:9 clip in a 9:16 project is fitted: full width, black above and below. Choose per clip:
  - **Auto-Reframe** (people, one subject, most footage): `{"op":"reframe","clips":[…]}` zooms to fill and writes
    x/y keyframes that keep the subject in view - it measures motion, detail and faces, holds still while the
    subject stays inside a dead zone, moves eased (no overshoot) and jumps only at scene cuts; a game's busy picture
    stays near the middle (crosshair). `smoothness` 0..1 (default 0.5; lower = follows closer, higher = calmer).
    `mode` `"center"` = fill without keyframes, `"fit"` = the blurred-background build below (also for 9:16 footage
    in a 16:9 timeline). Check the result with `frames` (a few times per clip) and fine-tune single moments with
    `keyframe` param `x`.
  - **The kill feed of game footage** (top right, cut away by a 9:16 crop): `reframe` keeps it by itself (`keep`
    `"auto"`, default) for a known game (`game` `cs2`/`valorant`, by default from the folder or file name) - a copy
    of the clip cropped to the kill feed on a free track above, centred near the top under the platforms' buttons
    (`info`: `keep_region`). For CS2 the copy follows the feed's lines: hidden while the feed is empty, as tall
    as its lines and as wide as the widest (a clip without any line gets no copy; one of 20 s of footage or more without a line keeps the whole region, as the HUD may look different). `keep` `"killfeed"` = always, `"none"` = no copy (removes earlier ones), a region
    `"x,y,w,h"` (fractions of the whole picture) = any other part (a scoreboard, the minimap). Reframing a clip
    again replaces its copies.
  - **Fill and reframe by hand**: `transform` `zoom` ≈ 3.16 fills the height; `x` moves the visible window
    left/right (pixels from the center, about ±1160 at that zoom). Look with `frames` where the subject is.
  - **Fit with blurred background** (gameplay, wide shots, HUD that must stay visible): one track, one clip per
    scene, and `transform` with `fit` `"blur"` on all of them in one op
    (`{"op":"transform","clips":[…],"fit":"blur","zoom":1.3}`): the bars above and below are filled with a blurred,
    enlarged copy of the same picture. `zoom` 1.2-1.5 crops the edges of the sharp picture (more cuts off the HUD,
    e.g. the kill feed that proves a kill); `fit_blur` (0-100, default 70) and `fit_dim` (percent darker, default
    20) tune the background. Don't build it from a blurred second copy of every clip on the track below: twice the
    ops, every cut kept twice, and the preview stutters.
  - **One part of the picture, centered** (a facecam, the minimap, a kill feed): `transform` with `crop_*` keeps
    the part where it was in the picture - x/y/zoom move the whole picture around its own center. Center the part
    with `x` = -zoom * (crop_left - crop_right) / 2 and `y` = zoom * (crop_top - crop_bottom) / 2. Example, a
    1920x1080 clip in 1080x1920 (crop px = source px * 0.5625), facecam at source x 1440-1920, y 0-360, full width:
    `{"op":"transform","clips":[…],"crop_left":810,"crop_bottom":405,"zoom":4,"x":-1620,"y":-810}` (270 px left
    * zoom 4 = 1080). On a track above the gameplay this is the usual facecam-on-top layout.
  - Material that is already vertical needs nothing.
- **4:3 game footage** (many CS2/Valorant players play in 4:3): two kinds in a 16:9 recording.
  - **Black bars left and right** (pillarbox): `reframe` finds and crops them by itself (`bars` default true) and
    only the game picture fills the short; `probe` with `bars:true` shows `content` (the picture between the bars,
    in %). Outside a reframe: `{"op":"crop_bars"}` crops them on every clip (one step; then `transform` zoom).
  - **Stretched to 16:9** (wide heads, oval circles - looks like a normal 16:9 picture without bars): there is no
    reliable automatic detection; when the footage looks stretched (`frames`), `{"op":"picture_aspect",
    "aspect":"4:3"}` shows it at its true shape in preview, export and reframe (`"file"` undoes it). In a 16:9
    edit it then has room left and right (`fit:"blur"` fills it), a 4:3 timeline (`aspect:"4:3"`, 1440x1080)
    fits it exactly. Do it before `reframe` (the zoom depends on the shape). For a file whose every clip is
    stretched: `{"op":"media","media":"<file>","picture_aspect":"4:3"}` makes clips placed from it from then on
    come in at 4:3; a recorder that always stretches: `watch` `add` with `picture_aspect` `"4:3"` does that for
    each new recording of the folder (default: the file's shape).
- Keep text and faces inside the safe area: platforms cover roughly the bottom 20 % (caption, buttons), a strip
  on the right and a bar at the top. Titles and subtitles about 25-35 % up from the bottom, or in the upper third.
  `check` on the project lists text in those zones (`safe_area`, `subtitle_safe_area`); `frames` with
  `"guides":true` draws them (red) with title/action safe on the stills, to see where things sit.

## Content
- **Hook in the first 1-2 s**: start with the strongest moment or a bold question/claim as a `title` (pop-in:
  `"enter":"pop"`, no size keyframes needed); the first
  frame already moves and shows the payoff, not the build-up; no slow intros, no logo first. `check` gives a
  `slow_hook` hint when the first second hardly moves, `story_hook_late` when the first hit, word or text comes
  after 2 s, and `pace_slow` for every stretch over 3 s without a cut, zoom or text.
- **Story sections** make the structure checkable: `{"op":"sections","auto":true}` suggests hook / build /
  resolution from the cuts, `{"op":"section","kind":"question","from":"4s","to":"7s"}` adds one (kinds hook, build,
  question, turn, resolution, cta, free). Not sure which opening works: `{"op":"hook_variants","at":["12.4s"],
  "question":"Wer gewinnt?"}` makes timelines "Hook A/B/C" (teaser of the moment in front / the question as a title /
  straight into the action) - compare them with `render` `review`, keep one. `short` opens with the best moment as
  its hook section by default (`hook` `"chronological"` keeps the order).
- **Notes**: "faster at 0:07" from the user becomes `{"op":"note","at":"0:07","text":"faster"}`; `info` lists open
  notes, tick each off when done (`{"op":"note","done":<id>}`).
- Length: what the user asks; otherwise 15-45 s. Cut tight, every second must earn its place.
- **Subtitles burned in** - most people watch muted ([subtitles.md](subtitles.md)): short lines (`max_chars` ~20-28),
  big font, outline or box. Word-by-word captions (karaoke or one word at a time) hold attention best: `transcribe`
  with `apply` true and `captions` `"karaoke"`.
- **Narration without a recording** (no voice in the material, a story over gameplay, a product short): `edit` op
  `speak` with the text turns it into a spoken voice clip (offline, Piper), e.g.
  `{"op":"speak","text":"Drei Kills in fünf Sekunden.","at":"0.5s","captions":"karaoke"}` - `captions` makes the word
  captions of it in the same step. Needs the extension once: `extensions` `install` `"piper,de_DE-ramona"`
  (English: `en_US-ljspeech`; ask the user first, about 90 MB). Keep lines short, one thought per `speak`; duck the
  game sound under it ([audio.md](audio.md)).
- Loud enough: about -14 LUFS ([audio.md](audio.md)).
- **Motion that keeps people watching** (use a few, not all):
  - A **progress bar** shows how much is left: `{"op":"title","kind":"progress"}` spans the whole timeline at the
    top edge (yellow bar on a dark track; `color`, `box_color`, `thickness`, `margin`, `rounded`). Keep it at the
    top: at the bottom the apps draw their own bar, caption and buttons (`check` warns). `span` `"clip"` fills over
    the title's own length instead (a countdown for one part).
  - An **animated counter** for numbers worth showing: `{"op":"title","kind":"counter","from":0,"to":1000,
    "suffix":" kills","at":"2s","duration":"1.5s","size":160}` counts up over its length (`ease` out by default,
    `decimals`, `prefix` like "$", `separators` `"comma_point"` 1,000 / `"point_comma"` 1.000 / `"space_comma"`;
    a new counter takes the UI language's and keeps them). Same style fields as a text title.
  - **Title looks** when a plain color is not enough: `gradient` (`["#ffd200","#ff3c00"]`, top to bottom; or
    `{"stops":[…],"angle":0}`), `texture` (a picture file the letters show), `edge3d` (an extruded 2.5D edge, `true` or
    `{"depth":12,"angle":45,"color":"#3c3c3c"}`), `shadow` (`true` or `{"x":6,"y":6,"soft":6,"opacity":0.6}`), `glow`
    (`{"radius":16,"strength":0.5}`), `text3d` (real 3D letters: `true` or `{"depth":30,"bevel":2,"rot_y":-25,
    "side":"#8c8c8c","shine":0.3}`; to animate the turn use the comp node `text3d` with keyframes). One or two per
    title; glow, a deep edge or 3D only for the big moment.
  - **A flash or zoom punch over everything** on a beat (dance edits, several tracks: picture, facecam, sticker):
    an adjustment clip around the hit and the accent on it, not on each clip -
    `{"op":"adjustment","at":"7.0s","duration":"0.6s"}`, then `{"op":"accent","clips":[<id>],"at":["7.2s"],
    "preset":"drop"}` (`"flash"` for a white flash; the notes give the id as `{adjustment: id}`). Everything below it
    punches as one picture; titles on a track above stay still. One long adjustment clip can carry many accents.
  - **Pose edit / dance power-up** (a person poses or dances on the beat; the edit only adds effects and speed - the
    person made the moves): `beats` of the music for the hit times; `speed_ramp` slow (0.3-0.5) into a pose and fast
    (1.5-2) between them, the change on a beat (`smooth` a few frames); one `adjustment` clip over the whole part and
    `accent` with its id on the beats (`pulse` on beats, `drop` on the drop, `flash` only when asked); on the person
    (comp graph, [compositing.md](compositing.md)): `cutout` → `echo` (clones on the moves: the node's `range`) →
    `aura` (color per beat section) → `sparkle`, merged over the clip; a big title with `glow` or `text3d` and
    `"enter":"pop"` for the name or the drop. Few at a time: a power-up on every beat wears off.
  - **Pushes and whip pans** between shots instead of dissolves: `transition` with `type` `push_left`/`push_up` …
    (the new shot pushes the old one out) or `whip_left` … (a fast push with motion blur; `blur` 0-100), 0.2-0.4 s
    on the beat. `ease` (`in_out` is the default for whips) shapes the speed; wipes (`wipe_*`, `softness`) work too.
  - **Hits on the cut** for fast edits: `transition` with `type` `impact` (both shots as a hard negative, then the new
    one inverted; 4 frames), `zoom_in`/`zoom_out`, `spin_left`/`spin_right` (motion blur `blur` 0-100) or `glitch`.
    The picture changes exactly on the cut, so put the cut on the beat; they need no spare material and are short by
    default (leave `length` out). One kind as the edit's signature, `impact` only for the drop or the hardest beats.

## Render
`render` with `preset` `"shorts"`, `"reels"` or `"tiktok"` (YouTube Shorts, Instagram Reels, TikTok: 1080x1920
H.264 in web quality, the timeline's frame rate up to 60 fps, AAC 48 kHz) - `"phone"` is the same without the
60 fps limit. `subtitles` `"burn"` if the subtitles are on a subtitle track. Before it, `check` with the same
`for` (the platform): `too_long` = longer than the platform takes as a short (Shorts and Reels 3 min, TikTok 10 min), and the
sound fix for -14 LUFS / -1 dBTP. Then [check.md](check.md): is the subject in frame in every shot, is all text inside
the safe area?
