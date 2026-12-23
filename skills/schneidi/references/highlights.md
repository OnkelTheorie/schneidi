# Highlight reel (games, sports, events)

Goal: the best moments, tight, with a rising arc, often with music. For a vertical video (Short, Reel, TikTok)
also read [social.md](social.md).

A fixed shape the user wants every time (title, five clips with the Edit look, song cut to length): the built-in
`gaming-highlight` template or their own - pick the moments as below, then `templates` `fill` them
([templates.md](templates.md)).

## Find the moments
- **Quickest**: `direct` with `recipe` `highlights` and `files` (`options`: `length_s` seconds or `"all"`, `order`
  `best`/`time`, `music` `{"file": …}` or `{"mood": "hype"}` (a music bed, below), `transitions` `soft`, `aspect`) suggests moments of any material - kills, loud,
  laughter, applause, cheering, screams, lots of movement, scene changes - with a reason each, not the same scene
  twice; then `direct` `session` + `apply` `{"on":"all"}` builds the timeline in one edit (music fitted, cuts on its
  beat). Look at it and refine by hand as below.
- `highlights` with all clips at once (`files`) gives candidates as source ranges with lead-in and lead-out, best
  first (`best`), and a ready `keep` list per file. Pass `project` so the frames match your project.
- **Games with a kill feed**: CS2 and Valorant are known (`game`, by default from the folder or file name such as
  `clips/cs2/…` or `cs2_clip_…`): `highlights` reads their kill feed by itself and names `game` and `region` in its
  answer. Other games: look at the kill feed first with `frames` + `crop` (e.g. `"0.7,0.0,0.3,0.3"` = top right) on
  a moment with a kill, pick the region and the color that marks the player's *own* kills, then pass `region` +
  `color` - the region as small as the lines allow (game picture inside it, a red sign, can count as a kill).
  Without a kill feed (`game` `none`, or an unknown game) `highlights` uses the sound alone (bursts of loud
  moments) - fine for sports, events, vlogs. A thin mark needs a higher `tolerance` than a filled one: CS2 frames
  the player's own kills in red (`region` "0.88,0.06,0.115,0.19", `color` "#d8444a", `tolerance` 40). Fewer `kills`
  than you saw in the kill feed: raise `tolerance` step by step (too high counts red walls and blood as kills).
  With `game` `cs2` (from 1080p) the lines are read by their red frame in a taller area: the answer's `region`
  "0.88,0.06,0.115,0.34" is that area, not a mistake. 0 candidates and `kill_feed_most_pct` 0 there mean the player
  had no kill of their own in the recording (`kills_note` says so) - other players' lines, the player's own death and
  a line already shown at the recording's start don't count. Look with `frames` before you doubt it.
- Each kill has two times: `kill_s` = when its kill feed line is there, `hit_s` = the hit itself (the last shot
  before the line, ~0.1-0.3 s earlier). Put accents, sounds and beats on `hit_s`, never on `kill_s` - an effect after
  the kill looks late. `hit_by` "feed" means no shot was heard (a silent first audio stream: pass `audio_stream`
  of the game sound).
- CS2 teamkills (the victim's name in the player's own team colour) are not kills: they are listed in `teamkills`
  (seconds), and a candidate with one has `teamkills` + `teamkill_s` and a lower score. Don't put a kill accent on them.
- `direct` (recipe short) and `short` read more of a game recording than `highlights` does: the player's death in
  CS2 (the red tint over the whole picture fading into the black screen with the killer's card; a moment ends 0.7 s
  after it, the spectating after it is never shown - label `death`), laughter and shouts in a voice stream
  (Mikrofon, Discord: `voice_laughter`, `voice_shout`) and, for a replay clip of up to 60 s without a kill, its end
  (`clip_end_death` / `clip_end_loud` / `clip_end` - clip tools save right after the moment). Cutting by hand: end a
  kill's moment before the death screen too, and start it at most ~1.5 s before the first `hit_s`.
- CS2 assists ("A + player  weapon  victim": a teammate killed, the player helped) are not the player's kills
  either: listed in `assists` (seconds), not counted, no moment of their own.
- Look at the top candidates (`frames` with `at` around each kill time, or a cropped sheet) before you trust them.
  Drop near-duplicates and moments that only are loud. Banners in the kill feed's colour (a yellow "BUY PHASE")
  are not counted as kills but listed in `banners`; a `kill_feed_most_pct` far above the other files still means:
  look at that file's kills.
- **Lag**: game capture with `variable_frame_rate` stutters where the game lagged (the picture stands still).
  `highlights` marks such candidates with `stutter` and gives their `clean` parts (with the kills in them) and a
  `keep_clean` list; `probe` with `gaps` lists the jumps of any file. Cut out the lagging part, keep the moment -
  don't drop a multi-kill because of half a second of lag.

## Build
- Project in the material's frame rate (60 fps gameplay → 60): `new` with the recordings as `media` takes it from the
  first video; without media give `fps` 60.
- `keep` places several source ranges of one file one after another; use one `keep` per file, or `append`/`place`
  for single ranges in the order you want.
- Rules of thumb:
  - each moment at least ~1.5 s, lead-in at most ~2 s before the action, lead-out ~0.5-1 s after it;
  - open strong (a good moment as the hook), keep the best for the end (rising arc);
  - multi-kills and clutch moments beat single kills; vary the moments, don't repeat the same kind five times;
  - show a multi-kill or clutch in one piece (a `speed_ramp`: fast between the kills, normal on them, with
    `interpolate:"flow"` when a part is slower than 100 %), don't chop it into short bits;
  - 30 s ≈ 5-8 moments. Hit the requested length within about a second.
- Short `transition`s (cross dissolve 0.2-0.3 s) or hard cuts; hard cuts on the beat feel best.
- With music, follow the song, not a fixed grid: the strongest moments on its accents (the drop, the first beat
  after a break), a change of pace where the song changes, the end on the end of a phrase. Same scene length for
  every moment feels mechanical. `beats` tells you where those are (see Music).
- **Effects (zoom punch, flash, shake) only when the user asks for them** (a "sick / krass / epic edit" counts as
  asking). "Cut out the kills", "make a TikTok" is
  no request for effects: put none and offer them in one line at the end. Users find flash and shake on every kill
  too much, even mild ones, and short-video edits do not use them - when asked for effects on the kills: `hit` (a
  small zoom punch) on the kills, at most one `big` (a stronger punch) on the best moment; `flash` and `shake` only when
  the user names them.
- A sound on every kill (or hit, beat): all copies on **one** track, each starting on its moment (cut off silence at
  the file's start first, `silence` shows it). When a kill comes before the previous sound has ended, end the
  previous copy there (`trim`), like a sampler starting the sound again - copies on separate tracks pile up, get
  loud and clip. Keep them overlapping only when the user asks for it.
- Effect sounds of schneidi's own (whoosh, riser, hit, impact, click, swish; `effects` `kind` `sfx` lists them and the
  user's): op `sfx`, e.g. `{"op":"sfx","on":"kills"}` (a hit on each `hit_s`), `{"op":"sfx","on":"cuts","kind":"whoosh"}`
  (the peak on the cut), `{"op":"sfx","on":"drops"}` (a riser ending on the drop) or `at` times. It keeps them sparse by
  itself (1.5 s apart, a few per minute, one impact per video) on the track "SFX", mild by default (each sound as loud
  as the mix where it lands, as heard, so it comes across over loud game sound; `volume_db` only to set it by hand; lengths as
  `"2s"` - a bare number is frames). `min_gap:"0s"` lets a sound share a moment with another one (a riser bed on its
  own track ending on a cut that has a whoosh); when nothing is placed, the note says why. Only when the user wants
  sounds - never on every cut unasked.
- `accent` puts them on many moments in one op, as keyframes: `{"op":"accent","at":["3.3s","7.2s"],"preset":"hit"}`
  (drops from `beats`; for kills the `hit_s` of `highlights` as `{"media":"/path/clip.mkv","source":"7.67s"}`, which
  finds the moment on the timeline wherever the clip ended up). Presets: `punch`, `flash`, `shake`, `hit` (a small zoom punch, a kill), `big` (a stronger
  punch, the one big moment), `drop` (a big punch on a music drop), `pulse` (small, for beats); `strength` scales one, `effects` lists them.
  Flashes keep 0.5 s apart by themselves (a burst of kills would strobe); the quiet choice is a punch alone. Don't
  write punches and flashes as single `keyframe` ops. A `transform` `zoom`/`x`/`y` without `at` afterwards moves
  the accents along (no need to clear and redo them).
- Vertical (9:16) from 16:9 gameplay: one track with `transform` `fit` `"blur"` on every clip (see
  [social.md](social.md)), not a blurred copy of each clip on a second track.
- Optional intro/outro: `title` for 1.5-2 s (name of the player/event), not longer. A title that names a moment
  ("UNREAL", "ACE") appears on that moment, not before.

## Music
- Cut to the song: `beats` gives bars, phrases, breaks and drops in one call. Pick the part on the song file (with
  `project`); once the song is on the timeline, run `beats` on the project with `tracks` = the music track: then
  every time is a timeline frame, no offset to add. Beat k is at `beat_phase` +
  k * `beat_period`, bar ones every `downbeats.every_s`; `phrases` are the sections (4 or 8 bars) with their
  energy, `drops` the big moments (best first). Many songs jump by half a beat or change their tempo: then the
  answer has `sections`, each with its own grid (`first`, `every`, `beats`); `beat_phase` is only the first one's. Put the best moment on the top drop, change scenes on bar ones or
  phrase starts, let the end land on a phrase end. `apply` `"markers"` marks the phrase starts on the timeline.
- Kills on the beat: cut the clips on beats first, then one `align` puts each clip's kill on its nearest beat (or
  bar one) by slipping the content - the cuts stay put: `{"op":"align","events":[{"media":"/path/clip.mkv",
  "source":"7.67s"}, …],"to":{"first":<beat_phase.s>,"every":<beat_period.s>},"accent":"hit"}` with the `hit_s` of
  `highlights` and `beats` run on the project (bar ones: `downbeats.s` / `downbeats.every_s`; with `sections`: `"to":<sections>`, the list as it is). Its notes say where
  a clip ran out of material. Check it with `render` `review:"sheet"` (or `"video"`): its `offsets` give each hit's
  distance to the nearest beat in ms. Slow motion right in the cut: `speed` on `place`/`keep` (`{"from":…,"to":…,
  "speed":0.5}` as a range).
- Slow motion of game clips (a kill at 25-50 %): give the slowed clips `interpolate:"flow"` (`{"op":"speed",
  "clips":[…],"interpolate":"flow"}`, also on `speed_ramp`, `place`, `append` and `keep`) - it computes in-between
  pictures, so the slow part is smooth instead of repeating each frame (stutter); the HUD stays sharp and nothing is
  blended across a cut. `"blend"` (cross-fade of neighbouring frames) is cheaper but looks soft on fast camera turns.
- No music file? `{"op":"music_bed","mood":"hype"}` makes background music of schneidi's own in exactly the
  timeline's length (`hype`, `lofi`, `epic` or `funk`; `effects` with kind `music` lists them with what
  each suits; computed, free to use) on a
  music track (a second call replaces the bed), 7 LU under the voice and game sound (measured; `gain` sets it
  yourself) and ducked under them (not under effect sounds): under game sound only at its loud moments (shots,
  explosions), under speech at every word; ending with a final hit; its beat grid is known, so
  `snap_to_beat` puts the cuts on it right away. `seed` (2, 3 …) gives another piece in the same mood (progression,
  patterns, tune), `bpm`/`key` other ones.
- Put the music on its own audio track (`place` with `track` `"A2"` at 0, or a new track), cut it to the video
  length, `fade` out the last 1-2 s. Better than a fade in the middle of the song: `fit_music` cuts the song to the
  length on its phrases and keeps its real end (`{"op":"fit_music","clip":<music clip>,"length":"timeline"}`;
  `climax_at` puts the strongest drop on the big moment, `keep:"drop"` keeps it). Then `snap_to_beat` puts the
  picture cuts on its beats (`grid` `"bar"` for bar ones; `event:"hit"` with the `hit_s` as `events` slips the kills
  onto the beat, their accents go along).
- Keep the game/event sound - it carries the action: shots and kills must stay audible. Measure first: `loudness`
  of the song and of the game clips (a mastered song is often -4 to -8 LUFS, game sound -15 to -20). Then lower the
  music until it sits a few LU under the game sound at the moments, or let the sound lower it (`duck` with the
  music as `track`/`clips` and the game track as `under`; on game recordings its default `threshold_db` 'auto' dips only
  under the loud moments - -35 would count the game's ambience as sound all the time). Never turn the game sound
  down only. `check` warns (`under_music`) when the game sound ends up more than 15 LU under the music, and
  (`music_loud`) when the music is louder than it for 8 s or more.
- Fewer kills than `length_s`? `direct` highlights lets each moment grow (up to 6 s build-up before, 4 s after,
  note `moments_grown`) before it offers the switched-off ends of the recordings.
- A title on the moment the song sings or shouts it: `transcribe` the song with `music` true and `words` true (only
  the part you use, with `from`/`to` on a project, it is slow); whisper may hear it a bit wrong.
- See [audio.md](audio.md) for loudness: master limiter on, about -14 LUFS.

## Check
`frames` sheet of the timeline (one frame per moment) - every moment shows action, no menus or dead time. Then
render and follow [check.md](check.md).
