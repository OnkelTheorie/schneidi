# Story: hook, sections, notes, plan and review

Goal: a video with a shape (a hook that holds, a build, a resolution, a call to action) that you checked yourself
before anyone else sees it. Everything here is an `edit` op or a `render`/`check` option; nothing runs by itself.

## First the story, then the pictures
Viewers hear each line once. Before any picture is cut:
- Each line follows from the one before: "because", "but" or "therefore" fits between them, not just "and then".
- Every surprise has its reason in the text. Every new figure comes with what it wants.
- The end answers the question the opening raises.

**Test it**: give only the lines to a reader who knows nothing else (a fresh agent, the user; else read them cold
yourself). They retell the story in two sentences and answer "why?" for each turn. What the text does not answer needs
a line or goes out; then test again.
**The finished cut too**: each shot shows what its line says, and a zoom in shows something that matters there.

## From a script to pictures
When you have a script and clips (not a recorded talking head), use `storyboard` instead of `speak` + `broll`:
`{"op":"storyboard","lines":[{"text":"First line.","media":"/p/a.mp4","action":"3s","on":"line"},{"hold":"1.5s","media":"/p/b.png"}],"captions":"karaoke"}`.
- Every line is spoken with Piper (cached per line; a stand-in, see "A good voice") and gets a gapless picture until
  the next line starts (last line: speech + `tail`, default 0.5 s). Use `pause` (seconds, default 0.2) for beats like a 0.8 s punch line, and `hold`
  without `text` for a silent beat.
- `action` (source time, e.g. `action_s` or `motion_peak_s` from `index`) lands on `on` (word text or 1-based number,
  default last word); too little footage before/after clamps as little as needed, reports `off_ms`, and for
  `|off_ms| > 150` adds a plain-text note with why and up to 4 ready `on` words landing within 80 ms. Several pictures
  in one line: `shots` with `from` on the second and later shots. Clips shorter than their slot slow down down to 0.7x;
  `sound:true` keeps a clip's own audio under the voice.
- Sound & emphasis in one call: `lines[].voice` overrides the default voice per character (one voice track);
  `lines[].sfx` (`[{sound, on?, at?, db?}]`) puts built-in sounds or audio files (reused jingles share one media entry)
  on an `SFX` track (`at:"action"` is default when the line has an action, else line start); `lines[].stress` (`[words]`)
  highlights punch words in the captions (bigger + accent colour; also available directly in `captions`); `music`
  (`[{from_line, to_line?, mood|media, db?, seed?}]`) places non-overlapping music sections (gaps = hard stop at the
  turn) ducked to ~10 LU under the voice.
  Example with a music stop at line 3:
  `{"op":"storyboard","voice":"de_DE-ramona","captions":"karaoke","lines":[{"text":"Alles lief nach Plan.","media":"/p/a.mp4"},{"text":"Bis der Knopf klemmte.","media":"/p/b.mp4","action":"2.4s","on":"klemmte","sfx":[{"sound":"impact"}]},{"text":"Totenstille.","voice":"de_DE-thorsten","media":"/p/c.mp4","pause":0.8,"stress":["Totenstille"]},{"text":"Und dann ging es erst los!","media":"/p/d.mp4","sfx":[{"sound":"whoosh","at":"start"}]}],"music":[{"from_line":1,"to_line":2,"mood":"lofi"},{"from_line":4,"mood":"hype"}]}`.
- **A good voice is your own audio**: the built-in Piper voice is only a stand-in to time the cut; tell the user so.
  Pass a recording as `lines[].audio` per line (may be mixed with Piper lines; `text` stays
  recommended for captions and word matching, word times come from whisper or sound levels; without `text`, whisper
  supplies it) or top-level `audio` for one continuous recording split across all spoken lines in order (aligned to the
  script at quiet stretches, or without whisper at clearly longest pauses; all clips share one media entry). Lead-in
  and tail silence of recordings is trimmed to 40 ms; `max_gap` (seconds) shortens longer quiet pauses inside a line
  with short fades; notes include per-line `speech_rate` (syllables/s).
  Example with one recording and `max_gap`:
  `{"op":"storyboard","audio":"/p/story.wav","max_gap":0.4,"captions":"karaoke","lines":[{"text":"Alles lief nach Plan.","media":"/p/a.mp4"},{"text":"Bis der Knopf klemmte.","media":"/p/b.mp4","action":"2.4s","on":"klemmte","sfx":[{"sound":"impact"}]}]}`.
- Run `check` afterwards: mismatched clip shapes warn as `bars` (suppressed where completely hidden by an opaque
  full-frame clip above) with ready `reframe` / `transform fit:'blur'` ops; wanted pauses between spoken lines and
  deliberate music stops (up to 4 s) over continuous video stay quiet (no warning; info from 1.2 s on).

## Sections: the shape of the timeline
- `{"op":"sections","auto":true}` marks a first shape from the cuts: hook (the opening up to the first cut after
  1 s; at most 3 s vertical, 5 s otherwise), resolution (the last shot), build (the rest). Refine with
  `{"op":"section","kind":"cta","from":"28s","to":"30s"}` (kinds: hook, build, question, turn, resolution, cta,
  free; no overlaps: `{"op":"section","remove":true,"at":"29s"}` first). `info` lists them.
- `check` reads them: `story_no_hook`, `story_open_question` (a question section the video never answers),
  `story_resolution_late`, `story_no_cta`, `story_gap`. Fix what it says, or say why it is fine.

## Hook variants: let the user pick the opening
`{"op":"hook_variants"}` makes new timelines "Hook A/B/C" next to the edit (the original stays): A = the strongest
moment as a 2 s teaser in front (`at` = the hit_s of `highlights`, or the first marker), B = the question as a title
over the opening (`question`, else a question section or the first spoken question), C = straight into the action.
Render each short (`render` with `from`/`to`) or show `frames` sheets, then let the user choose.

## Notes: comments at a time
`{"op":"note","at":"12s","text":"zu lang?"}` leaves a comment; the answer names its id and the clip under it.
`info` lists the notes. Work through the open ones and tick them off with `{"op":"note","done":3}` - the user sees
which are done in the app.

## Plan first, look at your own edit
`plan:true`, the review render (`render` `review`) and how to read them: main guide, "How to work" 3 and 4. `broll` and
`rough_cut` are best as a plan.

## Building blocks for the shape
- Talking: `cut_pauses` (pauses of a conversation), `rough_cut` (script → timeline from the best takes),
  `best_takes`, `hide_jumps`, `broll`, `jl_cut`, `room_tone` - see [talking.md](talking.md).
- Music: `fit_music` (song to the length, whole phrases out, the end kept), then `snap_to_beat` (cuts or hits on
  the beat) - see [highlights.md](highlights.md). No song: `music_bed` (mood `lofi`, `hype`, `epic` or `funk`;
  the exact length, its beats known).
- Sounds: `sfx` (whoosh, riser, hit, impact …; `effects` kind `sfx` lists them) when the user asks, and in an edit a
  few well placed ones on actions the picture shows (a landing, a hit, a door): mild, never on every cut.
