# Export: formats, presets, exchange

## Presets (`render` `preset`)
By id or name: `youtube-1080p`, `youtube-4k`, `phone` (Phone / Vertical 9:16), `youtube-shorts` / `shorts`,
`instagram-reels` / `reels`, `tiktok` (1080x1920, up to 60 fps, AAC 48 kHz; `check` with the same `for` first),
`small`, `h265`, `av1`, `prores`, `dnxhr`, `gif`, audio only `wav`, `flac`, `aac`, `mp3`. Other parameters override
the preset. `help` `render` lists the current set with the user's own presets.

## Choosing
- Upload anywhere / play anywhere: H.264 MP4 (default), `quality` `web` (bit rate like YouTube recommends).
- Keep the recordings' quality (archive, re-upload, a master): `quality` `source` - the bit rate of the clips used,
  so the file is about as big as the source; the answer's `video_bitrate_k` says the rate aimed at.
- A file that must fit a size (Discord 9-10 MB, WhatsApp 16 MB, mail 25 MB): `max_mb` `9` (h264/h265/av1/vp9/s264).
  The video rate comes from the length and the sound (128 kbit/s or less unless `audio_bitrate`), the picture steps
  down to 720/540/360 when that rate is too low for it (not with `height`/`size`), and a file over the limit is
  rendered once more lower. Read `size_mb`, `fits`, `height` and the notes ("quality will be poor": shorten the range
  or use h265/av1 rather than sending mush). Not with `quality`; too small for the length is BAD_ARGUMENT naming the
  MB a 360p would need.
- Smaller at the same quality: H.265 (Apple and modern players), AV1 (smallest, slower).
- `format` `s264`: schneidi's own H.264 encoder, experimental (8-bit 4:2:0 only; in two passes faster than x264
  medium on game, calm and animated footage, slower on camera footage and in one pass) - only when the user asks for
  it, never as a default. `speed` `fast` (s264 only) is its faster stage: camera footage ~14 % less work for ~1 %
  larger files at the same quality.
- More editing elsewhere: ProRes or DNxHR (big files).
- `encoder` `auto` uses the graphics card when it works and falls back to software - leave it unless asked.
- `height` scales (e.g. 720), `fps` changes the frame rate, `from`/`to` renders a part, `size` forces a size
  (letterboxed - for a real vertical edit see [social.md](social.md)).
- Without `from`/`to` the file starts at the first clip: an empty start (black, silent) is left out, subtitles and chapters
  shifted along; the answer's `skipped_start_s` says how much. `keep_empty_start` true keeps it (`check` follows the same rule).
- Surround (a 5.1/7.1 project): the file gets the project's channels (`channels` `stereo` for a downmix). For TVs,
  AV receivers and Blu-ray tools `audio_codec` `ac3` (H.264/H.265/AV1 MP4, 640 kbit/s, 7.1 becomes 5.1) - only when
  the FFmpeg has the AC-3 encoder; AAC 5.1 suits upload sites.
- Subtitles: `subtitles` `burn`, `srt` or `vtt`; `embed_subtitles` true puts them into the file as switchable text
  streams ([subtitles.md](subtitles.md)).
- Chapters (YouTube, players): name markers in the timeline (`edit` `{op:'marker', at:'1:05', name:'Gameplay'}`);
  every named marker becomes a chapter of MP4/MOV/MKV/WebM by default (plain markers stay out). The first chapter
  starts at 0 - "Intro" is added when the first marker is later; `from`/`to` shifts them. The answer's
  `chapters_text` is YouTube's list ("0:00 Intro") for the video description, `chapters` `"txt"` also writes it as
  `<name>.chapters.txt`, `chapters` false leaves them out. YouTube shows chapters only with at least 3, each at least
  10 s: `chapters_youtube` (and `check`) say which rule fails.
- Sound to mix again later (or for someone doing the sound): `audio_tracks` `"separate"` writes the mix first (what
  players play), then every audio track with clips as its own stream, named like the track, without master
  fader/limiter (MP4/MOV/MKV/WebM, two or more audio tracks).
- A version without a track (no voice-over, no music, no facecam): `mute_tracks` `["A2"]` (video tracks like `"V3"`
  are hidden) leaves it out of this render only; the project's mixer stays as it is - no mute, render, unmute.
- Machine busy (the user plays a game, records, edits): `threads` 2. A render takes all processors by default and
  holds a frame per thread in memory; a long render beside a game froze a PC.

## Files
New, clear names; never the name of an input file. `overwrite` true only for your own earlier render of the same
job. Several timelines in one project: `timeline` picks which one.

## Exchange with other editors
`export_timeline` writes FCP7 XML (Premiere, DaVinci), OTIO (DaVinci 18.5+) or EDL; `warnings` lists what does not
carry over (titles, effects, color). `import` with a timeline file brings a cut from those editors into schneidi.

## Hand the project to someone / move it
`collect` copies the project with every file it uses (media, LUTs, title pictures, brand kit) into a new folder
(`out`; `zip:true` or a `.zip` name: one ZIP, at most 4 GiB and 65533 files, holding one folder named like the ZIP)
that opens on another computer, Windows too. It never
overwrites (the answer's `out` is where it went), `dry_run` tells the size first; `unreadable` lists files it left
out, `fonts` the fonts to install there. `all:true` takes unused Media Pool items along.

## Weak computers
Editing in the app: proxies (`app` `proxies`) make playback smooth; renders always use the original files.
`app` `clean_proxies` lists proxy files no open or recent project needs and the space they take; with `delete: true`
it deletes them (ask the user first).

## Afterwards
[check.md](check.md).
