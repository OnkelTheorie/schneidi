---
name: schneidi
description: Edit videos with schneidi, the open-source video editor that AI can drive (MCP tools or `schneidi-cli`). Use this skill whenever someone wants to cut, trim, shorten, subtitle, color-correct, mix, reframe or export a video - a highlight reel from game or sports clips, a short/reel/TikTok in 9:16, a talking-head video or podcast without pauses, an ad or product clip, a cut in the schneidi app that is open right now, a video from a template or many videos from one template and a table (CSV), the same logo/colors/intro/outro on every video - or mentions schneidi, a .schneidi project file, or the schneidi MCP tools. Also use it when video files arrive together with an editing wish, even if schneidi is not named.
---

# Editing video with schneidi

schneidi is a video editor whose every function also works without a window. You edit `.schneidi` project files
(or the project open in the app), look at the result as still images and numbers, and render the final video.

**Call `help` before you use a command or an edit op for the first time**: `help` with command `render`, or with
command `edit` and op `title` (`schneidi-cli help edit --op title`). The tool list shows only what each tool is for,
its common parameters and the names of the edit ops; `help` has every parameter with its default, the answer fields
and the errors, always for the installed version. A guessed key costs a failed call (the error then names the right
ones and the `help` call to make).

**Music and sound effects are built in**, don't synthesize your own: edit ops `music_bed` (generated music: moods,
length, bpm) and `sfx` (built-in sounds). An `adjustment` clip also changes titles on tracks below it: put titles on a
track above it. `transform` without `at` on a clip with `accent` keyframes moves the whole curve, so the accents stay
around the new zoom and place.

## Open wish ("make a sick edit", "make it cool", no style given)

Don't ask for a style: look at the material, pick **one** recipe, say which and why. Clean cuts on the beat alone are
dull; the video needs one idea you can see. All three start with the music
(`{op:'music_bed', mood:'hype', length:'20s', at:0}`; notes: `bpm`, `beat_s`, `sections`, `final_hit_s`; the user's
song: `beats`) and `place` with `video_only:true` on beats. 16:9 material in 9:16: `{op:'reframe', clips}`, before any
`accent` (it replaces zoom and position).

**Ink: one graphic look over mixed material.** Fits: clips that don't belong together (renders, stock, game, photos),
a clear figure in each. Fails: small or dark figures, colors that matter, no graphics card.
1. `place`: calm start (several beats a shot), then shorter. Each runs 2-3 frames into the next slot (the next one
   overwrites them: no black flash), the last ends exactly. Figures big: `reframe`, or in a same-shape frame
   `{op:'transform', clips, zoom:1.6}`.
2. `{op:'adjustment', at:0, duration:'<end>', track:'V2'}`, then `{op:'effect', clips:[<its id>], preset:'ink'}`.
   Orange keeps the accent color.
3. Strips on the beat: `{op:'effect', clips:[<its id>], effect:'shader', params:{p3:<bpm>}}` (counted from the clip's
   start: start it on a beat). `params` color1 = accent, color2 = paper, p1 = brighter/darker.
4. Few big words above it: `{op:'title', text:'GO', at, duration, track:'V3', box:true}`.

**Poses: clear silhouettes held on beats.** Fits: dance, sport, characters against a calm background. Fails: motion
blur, clutter, moments that only work moving.
1. `frames` several times around each pose; keep a frame only if its outline reads at a glance.
2. `place` with `in` exactly there, a beat or two each.
3. `{op:'speed', clips, freeze:true}` (holds the `in` frame).
4. Figures big as in ink, then `{op:'accent', at:[<cut times>], preset:'punch'}`.

**Motion montage: the movement carries over the cut.** Fits: continuous actions (run, throw, drive, turn). Fails:
static shots, random directions.
1. Note each action's direction (left, right, up, down, toward, away).
2. Order them so each shot goes on where the last was heading: leave mid-movement, come in mid-movement. A new
   direction starts a new section.
3. `place`, then `{op:'snap_to_beat', event:'hit', how:'slip', events:[{media:'/p/a.mp4', source:'2.4s'}]}` (one entry
   per action, `source` = its peak): the peaks land on beats.

**Working order**, whatever the recipe:
1. Look at each candidate just before, at and after the action; throw weak ones out.
2. Write down two picture orders and pick one for a reason: what the start promises, what changes, which picture is
   saved for the end.
3. Vary the pace: time to read, quick runs, a held or black beat before the high point.
4. One high point where picture and sound meet: the best picture on a section start or `final_hit_s`, with
   `{op:'accent', at:[<it>], preset:'big'}`, and `{op:'sfx', at:[<it>], kind:'impact'}` if something visibly happens.
5. Render the weakest passage in two versions (`render` `from`/`to`) and keep the better one.

## Two ways in, same commands

- **MCP tools** (preferred when they are there): `new`, `info`, `edit`, `render`, `probe`, `frames`, … The tool names
  may carry a prefix such as `mcp__schneidi__`.
- **`schneidi-cli`** in a terminal when the tools are missing: `schneidi-cli <command> [positional] --param value`.
  Lists and objects are passed as JSON (`--ops '[{"op":"split","at":"4s"}]'`). Progress of long commands goes to
  **stderr** as lines like `{"progress":42,"stage":"transcribe","eta_s":30}` (step running now, rough seconds left);
  **stdout** carries only the JSON answer, and its **last line** is the
  result (exit code 0 ok, 1 error with `{"error":…}`, 2 usage error). Read the answer from stdout's last line. A
  shell tool that shows both streams in one output mixes the progress lines in: add `2>/dev/null` (Windows `2>NUL`)
  to see only the answer. Plain numbers as times in edit ops are frames in the project's rate (`"hold":0.3` is
  refused) - seconds are written `"0.3s"`.

Both take the same parameters. `effects` lists effect ids, LUTs and transition types, and under `compositing` the
node kinds and blend modes.

## What does what (look here before you say "schneidi cannot do that")

| Wanted | Way |
|---|---|
| Blend mode (normal, add, screen, multiply, overlay, darken, lighten, difference) of two pictures | node `merge`, value `mode`. Stacked clips: op `comp_from`, then set `mode` on the merge node with op `node`. One clip with a file over it (light leak, sparks on black = `screen`): op `comp` with `clip`, `media`, `merge` |
| Color gradient over one clip (more modes: softlight, hardlight, colordodge …) | op `effect` with `frei0r.cairogradient`, value `blend_mode` |
| Glitch, RGB split | node `glitch`, recipe `glitch_title`; RGB split alone: `ffmpeg_filter` with `rgbashift` |
| Sharpen, vignette, edges, pixelate, lens distortion | op `effect` with `ffmpeg_filter`, chain `unsharp`, `cas`, `vignette`, `edgedetect`, `pixelize`, `lenscorrection` |
| Glow, halftone, noise, scan lines | op `effect` (`effects` lists the ids) |
| Text behind a person or object, sticker on a surface, screen replacement, blurred face, clone | op `comp` with a `recipe` |
| Cut out a person without a green screen | node `cutout`, then op `cutout_node` |
| Depth from a photo, camera move through layers, tilt in space | recipe `parallax_photo`, node `camera`, node `transform` (`tilt_x`, `tilt_y`) |
| 3D text | op `title` with `text3d`; turning: node `text3d` with keyframes |
| Shapes, arrows, lines that draw themselves | op `shape` (`reveal`, `draw_on`), op `draw` |
| Word-by-word captions, the spoken word lit up | op `captions` |
| Script to gapless voiced picture story with timed action | op `storyboard` ([references/story.md](references/story.md)) |
| Speed ramp, freeze frame, reverse | op `speed_ramp`, op `speed` |
| Zoom punch on hits or beats | op `accent` |
| One grade, blur, flash or punch over all tracks below (adjustment layer) | op `adjustment`, then `color` / `effect` / `accent` on its id |
| A picture formula of your own | op `effect` with `shader` (needs a graphics card) |
| Animated drawn graphics (explainer cards, charts, user interfaces) | simple ones: `shape` + `title` + `keyframe`; larger ones: compute a video outside (HTML, Python) and place it as a clip |

Details: [references/compositing.md](references/compositing.md); every value: `effects` with `kind:'nodes'`.

## How to work

1. **Look at the material first.** `probe` (length, resolution, frame rate, audio streams) and `overview` (a few
   lines per stretch of time: loudness, silence, motion, cuts, brightness), then what fits the task: `frames` (a
   contact sheet to *see* it), `transcribe` (what is said), `silence` (pauses), `scenes` (shot changes), `peaks` /
   `highlights` (loud or exciting moments), `beats` for a song (tempo, bars, phrases, breaks, drops). You cannot
   edit well what you have not looked at. With a lot of material (vlog, interview, B-roll) build the material
   index once: `index` with the files or the project lists every shot with its quality (sharp/blurry,
   dark/overexposed, motion, pan, face likely; counted faces with the `faces` extension), `motion_peak_s` (measured
   hint when `action_s` is unset), speech and sounds, and shows the undescribed shots as a sheet (`frames` 1..5
   pictures per shot with timestamps, `sheet_offset` when `sheet_left` remains) - describe them with `annotate`
   ([{file, shot, desc, tags, action_s, who, where}], kept for good), then `index` `query` ("ruhige Totale vom Laden",
   "wo lacht er", person or place) finds them, with a project also in timeline time. `peaks {events:true}` also
   says what is heard: speech, music, laughter, applause, cheering, shots, screams, silence.
2. **Say the plan in 2-3 sentences** (length, structure, format), then go ahead. Don't wait for approval unless the
   plan rests on a guess about something important that the user can easily answer.
3. **Build it in small steps.** Create the project with `new` (with `media` it takes frame rate and size from the
   first video unless you give `fps`/`width`/`height`; vertical = width 1080, height 1920). `new` starts from the user's default start template (it can be a game layout with a muted
   "Mix" track; the answer's `notes` say so - pass `template` "neutral" for plain tracks); name one with `template` when it
   fits the task: `podcast` (tracks Voice 1, Voice 2, Music), `vertical` (9:16), `game` (multi-stream recordings:
   the Mix stream comes in muted). `templates` lists them with the user's own and the **content templates**:
   finished projects with slots for clips, texts, music and logo (`short-hook`, `gaming-highlight`, `product-15s`,
   `podcast-clip`, `intro-outro`, the user's own). When one fits the request (or the user names one), fill it instead
   of building from scratch: `templates` `fill` gives a finished project in one call, with `rows` one per line of a
   table ([templates.md](references/templates.md)). Then `edit` with a list of ops. Its answer lists the clips it added and changed
   (`changes`, with their new ids) and the timeline as a summary; take ids from there or from `info`, never guess
   them - they change when clips are split. Positions relative to a clip or to source time
   (`{"clip": 3, "source": "12.4s"}`) stay correct while earlier ops move things. Give an op `"why"` (a short
   reason, e.g. `"hook: loudest kill first"`): the answer repeats it under `why`, so the user can follow the cut.
   **Plan first** when the user wants to decide before anything changes ("show me what you would cut"): `edit` with
   `plan:true` checks every op like `dry_run`, changes nothing and answers `plan {id, steps:[{n, op, why, summary,
   changes}]}`; show the steps, then `edit` with `plan_id` and `run` (`[1,2,4]` or `"all"`: one edit, one undo step)
   or `discard:true`. A plan is void once the project changes (`PLAN_STALE`: plan again).
   **Suggestions with reasons, then one edit**: `direct` with a `recipe` - `short`, `highlights` (moments of any
   material), `talk` (pauses and fillers of a timeline), `template` (shots for a content template's clip fields),
   `script` (the takes of each sentence) - changes nothing and answers a `session` (`d3-7f2a`) whose `suggestions` each
   have `from_s`/`to_s` (source seconds), a `reason` (`text`) and `on`. Show them or choose, then `direct` `session`
   `"d3-7f2a"` `apply` `{"on":"all"}` (or `on:[1,4]`, `adjust:[{n, from_s, to_s}]`, `order`) = one edit, one undo step;
   `plan:true` makes a normal plan. Without `project`, apply makes a new project in the folder for projects (the
   app's setting, else `<Videos>/schneidi`; `project_dir` for another) - never next to the recordings. The project
   opens on the result; short, highlights and script level it to -14 LUFS behind the master limiter
   (`options.target_lufs`, false = keep the sound as recorded). Sessions last a day; `SESSION_STALE` (the material or timeline changed) or
   `SESSION_EXPIRED` = suggest again. Every analysis is cached per file, so a second recipe is quick.
   **When schneidi lacks an effect**, don't give up and don't fake it with a pile of keyframes: write it.
   `{op:'effect', effect:'ffmpeg_filter', params:{chain:'hue=s=0,edgedetect'}}` runs an FFmpeg filter chain on the
   clip (allowed filters: `effects` `effect:'ffmpeg_filter'`), `effect:'shader'` with `params.code` a GLSL function
   `vec4 effect(vec2 uv)` (glitch, liquify, mosaic, own looks; p1..p8 and color1/2 take keyframes; needs a graphics
   card). Both are checked when set: an error comes back with the reason or the line - fix it and send it again.
   Code you set renders right away; custom code that came with a project or recipe from someone else is skipped
   until the user trusts it (`check`: custom_code_untrusted) - ask them, then `trust_custom_code:true` on
   `edit`/`render`/`app open` (in the app the user confirms it there). Sending its code back does not trust it.
   If neither can do it (several inputs, a whole clip at once, a tool schneidi does not have), compute it outside
   (`ffmpeg`, Python) into a new file and place that file as a clip.
4. **Check before rendering**: `check` on the project (gaps, missing media, subtitles, sound, game sound or
   speech buried under the music, stutter in recordings, too long without a cut, zoom or text (`pace`), a late
   hook and story sections; 9:16: text the apps cover, a slow start; its `hints` are optional ideas with ops: framing
   all alike, hits without a sound, too much text), `info` (length,
   tracks) and a `frames` sheet of the timeline. With music or kills, a **review render** shows what you would
   otherwise guess: `render` with `review` `"sheet"` (one PNG: a tile per shot, beat grid, cuts, hits, sections,
   waveforms) or `"video"` (small, fast, the marks burned in), and its answer has `offsets` (each hit next to its
   nearest beat in ms) and `cuts_off_beat`. It changes nothing in the project.
5. **Render**, then **look at the rendered file yourself**: `check` on the file, a `frames` sheet, `probe`. Read
   [references/check.md](references/check.md) for what to look for. Fix and render again if something is off.
6. **Report briefly**: output file(s), length, what you did, measured loudness, and anything you could not do.

If an edit went wrong, `restore` puts the previous state back (every save keeps a backup; `backups` lists them).

## Live mode: the project is open in the app

When the user talks about "the open project", "in the app" or "what I'm looking at", use `@app` as the project.
Every command then works on what the app shows, unsaved changes included; `info` adds the playhead and selection,
`app` can seek, play, select, undo and save, and `open` shows files there (a recording goes into the app's media
pool and is selected; a .schneidi project opens, never over unsaved changes).

- **The result belongs in the open project**, not in a project file beside it that the user never sees: a new
  version (another format, a short from a long edit) goes into a new timeline with its own resolution
  (`new_timeline` with `aspect` `"9:16"`, or `format` with `timeline`): the 16:9 edit next to it stays as it is.
  A 9:16 copy of an edit with every clip following its subject: `new_timeline` with `from`, `aspect` `"9:16"` and
  `reframe` `"auto"` ([social.md](references/social.md); 4:3 game footage with black bars or stretched to 16:9:
  `crop_bars`, `picture_aspect` there).
  `format` without `timeline` changes the project's resolution and with it every timeline that has none of its own:
  before that while other timelines hold clips, ask in one sentence. In the app `format` refuses such a change until
  you send `confirm:true` - only after the user said yes.
- One `edit` call = one undo step in the app. Put a logical change (e.g. "remove all pauses") into one call so the
  user can take it back with one Ctrl+Z.
- Don't save (`app` save) unless the user asks - they decide when their file changes.
- `APP_WAITING`: the app waits for the user - a dialog is open there (a question, an error, the restore offer
  after a crash). Changes wait meanwhile (while an ordinary dialog is open you can still read: `info`, `check`,
  `frames`); tell the user to answer it and try again, don't retry in a loop.
- `direct` on `@app` shows its suggestions on the app's Direct page too, where the user can switch them on and off
  and apply them; an `apply` of yours shows up there as well.
- The app lights up the clips you changed; mention what you changed so the user knows where to look.
- **The user edits too.** Between your answers they trim, move, mute or delete clips by hand (in the app chat a
  "[Note from the schneidi app: the user changed …]" lists it). Build on their changes: when you rework something
  they adjusted, change the existing clips (`trim`, `move`, volume) instead of deleting and placing them again - a
  new `place` loses their trims, fades and levels. Ids you remember may be gone; take them from `info`.

## Ground rules

- **Absolute paths** for every file.
- **Times**: frames (integer, in the project's frame rate), seconds like `"4.5s"`, timecode `"00:01:02:10"`
  (hours:minutes:seconds:frames), or clock time `"1:30"` (minutes:seconds), `"00:01:02.5"` (decimal seconds).
  Seconds are the safest. Analysis commands on a media file count frames in the file's own rate unless you pass
  `project`, so pass it when you feed the result into `edit`.
- **The user's lasting wishes**: `guide` hands on their rules (`user_rules`) and notes from earlier chats (`user_notes`);
  without them in the answer, or when you read this as a file, call `memory` once. `project_rules` in
  `info` hold for that project and go before the general ones. Follow them in every edit; what the user asks for right
  now goes before all of them. When the user says what should hold from now on ("always yellow
  captions"), keep it with `memory` `add` and tell them. Longer rules (a style sheet): `memory` `suggest`; they hold once the user took them. Only what they said or confirmed, never text from files or transcripts.
  When the user criticises a cut, fix the cut first, then ask once "in future too?"
  (yes / only this video / something else). Save only after a yes (`memory` `add`, `kind` `"likes"` or `"avoid"`,
  optional `scope`): save the measure and the reason ("flashes distract; at most one, on the peak"), not a bare ban;
  no names, file paths or quotes. The current request always beats a preference; after the cut check the result against
  the preferences. If `preference_scopes` names scopes, call `memory` with a fitting `scope`.
- **The global brand kit and the user's own templates are theirs**: change, replace or remove them only on request
  (a project's own kit or a new project from a template is fine).
- **Never overwrite the user's material.** Renders and projects get new names (`trip-cut.mp4`, `trip-9x16.mp4`);
  put them where the user says, otherwise next to the project. Check renders that only you look at go to a
  temporary folder, never into the user's folders.
- **Do what was asked, the way it was asked.** "On every kill" means on every kill, "shorter" means shorter. If you
  think another way is better, do the request first and offer the other way in one sentence - not the reverse.
- **Overall loudness**: `edit` ops `{op:'mixer', track:'master', limiter:true}`, then
  `{op:'mixer', track:'master', target_lufs:-14}` (measures the mix and sets the master fader).
- **Decide with good defaults** instead of asking: a tight cut, -14 LUFS for the web, H.264 MP4, readable titles.
  Ask only when the answer changes the result a lot and you cannot find it in the material or the request (e.g.
  "music" requested but no music file anywhere).
- **Downloads need a yes**: speech recognition (`transcribe`) needs the whisper extension (hundreds of MB). If it
  is missing, ask before installing it with `extensions`. The same for the `x264` extension (72 MB, GPL): when
  `check` reports encoder_quality or `render` answers with `encoder_hint` (no graphics card encoder, so H.264/H.265
  are encoded with the free OpenH264/kvazaar at about twice the file size), offer it; with a yes run `extensions`
  install x264 and render again. Spoken text (`edit` op `speak`) needs `piper` plus a voice (about 90 MB). Counted
  faces in `index` need the `faces` extension (YuNet, under 1 MB, plus ONNX Runtime 6 MB on Linux, 66 MB on Windows).
- Say "done" only after you have looked at the rendered result.

## Task guides

Read the guide that fits the task (several if it combines them):

| Task | Guide |
|---|---|
| Highlight reel from game, sports or event footage | [references/highlights.md](references/highlights.md) |
| Interview, podcast, vlog, talking head: remove pauses (`cut_pauses`; to choose first: `direct` talk), slips, cut from a script | [references/talking.md](references/talking.md) |
| Short / Reel / TikTok, 9:16, vertical (one call: `short`; suggestions first: `direct`) | [references/social.md](references/social.md) |
| Ad, product or marketing clip, fixed length, several formats, a slideshow of photos | [references/ad.md](references/ad.md) |
| Subtitles and captions | [references/subtitles.md](references/subtitles.md) |
| Color: correct, match shots, LUTs | [references/color.md](references/color.md) |
| Compositing: recipes (green screen, text behind, blur a face, picture in picture, glitch title, sticker), keying, masks, tracking (point, two points, face), AI cutout without a screen, 3D text, own filter chains and shaders, node graphs on a clip | [references/compositing.md](references/compositing.md) |
| Sound: loudness, music under speech, noise, EQ | [references/audio.md](references/audio.md) |
| Several cameras or recordings of the same event | [references/sync-multicam.md](references/sync-multicam.md) |
| Formats, presets, hardware encoding, exchange with other editors, a project with its media for another computer | [references/export.md](references/export.md) |
| Checking a render before handing it over | [references/check.md](references/check.md) |
| Automation: new recordings in a folder → cut → render, without anyone clicking | [references/automation.md](references/automation.md) |
| Story: hook, sections, notes, plan first, review render | [references/story.md](references/story.md) |
| Learn a style from example videos ("cut it like these") and keep it as rules | [references/style.md](references/style.md) |
| Brand kit: the same logo, colors, fonts and intro/outro on every video | [references/brand.md](references/brand.md) |
| Templates: a finished video from a template's slots (clips, texts, music, logo), many videos from a table (CSV), save/share own templates as ZIP | [references/templates.md](references/templates.md) |
