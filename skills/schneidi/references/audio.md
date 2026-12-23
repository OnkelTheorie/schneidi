# Sound: loudness, music under speech, cleanup

## Targets
- Web / streaming (YouTube, TikTok, Instagram, Spotify): about **-14 LUFS** integrated, true peak ≤ **-1 dBTP**.
- Podcasts often -16 LUFS; broadcast (EBU R128) -23 LUFS.
`loudness` measures a file, a project's mix (as exported) or single clips.

## Order of work
1. **Even out the clips**: `normalize` (`mode` `"lufs"`) on the speech clips so every part sounds equally loud. It
   changes only the clips you list (one id = that clip, not its track); for the whole mix use step 4.
2. **Clean the voice** if needed: `clean_voice` on the voice track (`{"op":"clean_voice","track":"A2"}`) or on clips
   - neural noise suppression, pauses lowered, bumps/clicks dampened, voice evened out (compressor, limiter) in one
   call; use it for voice-overs, TTS and voice chat. `gate:false` where game sound or music on the same clip should
   stay between the words, `amount` (0-100) for less suppression, `shape:false` to keep the level as it is, `room` (dBFS, default -60) for
   how much room sound stays under the voice (pauses never go dead silent). Speech only - it removes ambience and
   music without a voice as noise. Lighter
   tools: `denoise` effect (steady hiss/fans only), `mixer` EQ (band 1 high pass ~80 Hz against rumble), `mixer`
   `compressor` for uneven speakers or shouting in games.
3. **Music under speech**: music on its own track, then `duck` (music = `track`/`clips`, `under` = the voice
   track) so it dips while someone talks. Without a music file:
   `{"op":"music_bed","mood":"lofi"}` makes one in the timeline's length, set 7 LU under the
   voice and recorded sound of the other tracks (measured; alone about -16 LUFS; `gain` = your own clip volume) and
   already ducked under them (`duck` false to leave it; game sound ducks it only at its loud moments). Pick the
   mood by the video: `lofi` (electric piano, swung beat, vinyl: vlog, tutorial, podcast, study, chill,
   cooking), `funk` (slap bass, clavinet: fashion, food, dance, playful product), `hype`
   (EDM drops: gaming highlights, shorts, sport), `epic` (strings, taiko, horns: trailer, intro, reveal). `effects`
   kind `music` lists them; `seed` 2, 3 … gives another piece in the same mood.
   Its note has the times to cut on: `bpm`, `beat_s`, `bar_s`, `sections`, `final_hit_s`.
4. **Master**: `mixer` on `"master"` with `limiter` true first, then `target_lufs` -14 - it measures the mix and
   sets the fader. The limiter keeps the peaks below -1 dBTP. With the limiter on it measures after it and steps
   until the target is reached (also on peaky game sound: shots at 0 dBFS over quiet ambience), no compressor loop
   by hand needed; when it cannot get there, the notes say how far it got.
5. Short `fade`s at the very start and end avoid clicks.

## Spoken text (text to speech)
`edit` op `speak` makes a voice clip from text (Piper, offline; `extensions` `install` `"piper,de_DE-ramona"` or
`"piper,en_US-ljspeech"` once, ask the user first): `{"op":"speak","text":"…","at":"2s"}` lands on a free audio
track (or `track`), `speed` 0.5-2, `pause` = seconds after each sentence, `voice` picks an installed voice. The same
text and settings again reuse the file (in `<project name>-tts/` beside the project). `captions` `true` (or a style)
adds word captions; with whisper installed their times are measured, else estimated (the notes say which). Piper
is a stand-in: a good voice is a recording (in a `storyboard`: `lines[].audio`). Its voices are
already loud and clean: `normalize` them with the other speech, then `duck` the music under them.

## Recordings with several audio streams
OBS and similar recorders store e.g. "System" and "Mikrofon" separately. `probe` lists the streams; the user's import
presets decide which ones land on the timeline (by default every stream, one track each). `audio_stream` changes what
a clip plays; `tracks` in `silence`, `transcribe` and `loudness` picks what is analysed.

A recording with a **Mix stream plus its single streams** then plays everything twice (too loud, clipping). A project
made with `new` `template` "game" mutes the Mix by itself (its own import presets, `info` shows `import_presets`). Else
look at `info` after placing such a file: if "Mix" and its parts are all enabled, switch off one side with `enable`
(usually the Mix, so the voice and game stay separately adjustable) and confirm with `loudness`. Only some streams of
a recording: `keep`/`append`/`place` with `audio_streams` (numbers or names, e.g. `["System Output"]` for the game
sound without Discord, microphone and music). Track names work wherever a track is named (`mixer`, `track`,
`remove_track`: `"Mix"`). A file with a single audio stream placed without `track` into empty space skips a template's muted (Mix) track (a note says so). If the whole mix is silent
(everything on muted tracks or disabled), `info` notes it and `check` reports `mix_silent`; `transcribe` then says the
audio is silent instead of suggesting `music:true`.

## Voice-over
You cannot speak: a voice-over comes from a file the user gives (`{"op":"voiceover","file":"…","at":"2s"}`; with
`track` it goes there and replaces what lies in its range, like an armed track; a silent tail past the picture's end is
cut off, words past it are kept and the notes say so - then lengthen the last picture) or the user records it in the app - the
mic in an audio track's header arms it, Shift+R (or the mic in the timeline toolbar) plays the timeline from the
playhead and records, the take grows live in the timeline. It lands on the armed track (punch-in), else the selected
clips' free track, else the track named Voiceover, else a free track without a name, else one new "Voiceover" track -
never on a track the user named (Discord, Mix …) unless armed. Takes in a row butt against each other. Takes are WAV files named
`voiceover-<date>-<time>.wav` in the folder `<project name>-voiceover` next to the project; in `info` they are plain
audio clips. Treat them like speech: `clean_voice` on that track (the Mixer's "Stimme säubern" button does the same for the
armed track), `normalize`, `duck` the music under that track.

## Check
The answer of `render` has both, measured on the finished file: `integrated_lufs` within ±1 LU of the target,
`true_peak_db` ≤ -1 dBTP (`loudness` on the file gives the rest). AAC, MP3 and Opus go over the peaks of the mix, so
a mix that passed `check` can end above -1: `true_peak_hint` then has the `edit` ops (a lower `limiter_db`) - apply them
and render again. If the music drowns
speech, lower it or duck harder (`amount_db` -15 to -20).
