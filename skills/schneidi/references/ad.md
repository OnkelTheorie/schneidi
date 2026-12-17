# Ad, product or marketing clip

Goal: an exact length, one clear message, brand at the end - often in several formats, often fully automatic.

## Structure (15 s as an example; scale it)
- 0-2 s **hook**: the most striking shot or a short claim.
- 2-11 s **product/benefit**: 3-5 shots of 1.5-3 s, each with at most one short text (`title`, 2-6 words).
- 11-15 s **end card**: logo + call to action (name, website, "available now"), 2.5-4 s, music resolves.

Plan the segment lengths so they add up exactly (15 s at 25 fps = 375 frames) and check `info` length afterwards.
Ads run on fixed slots; 15.4 s is wrong.

**From a template:** `product-15s` (1:1: three product pictures, name, claim, call to action, logo, music) or
the user's own ad template is built already - fill its slots with `templates` `fill` ([templates.md](templates.md));
the same ad for 20 products: one row per product in a CSV, `templates` `fill` with `rows`, one video each.

## Building blocks
- Images (logo, product photo) are media like video: `append`/`place` them; they last 5 s unless you set `in`/`out`.
- Many photos (a product series, a holiday, a "year in pictures"): op `slideshow` with `files` or `folder` (pictures
  it cannot read are left out and named in the notes) places them on a video track in one undo step - each `each`
  long (default `"4s"`), dissolves centred on the cuts (`transition` `"none"` or a length), a slow zoom/pan per
  picture (`motion` `ken_burns` by default, `zoom`, `none`) as ordinary keyframes at the first and last frame each
  picture is seen (dissolves included: it never stands still), `fit` `auto` (fills the frame unless that crops more
  than a quarter - portrait photos in 16:9 come whole on a blurred background; `fill`, `blur`), `order` `name`,
  `time` (EXIF capture time) or `given`.
  Cut it to music afterwards: `snap_to_beat` or `each` = a bar (`beats`).
- B-roll whose sound is not wanted: `place`/`append` with `video_only:true` (picture only; `audio_only:true` the other way round).
- Logo over a background: logo on V2, `transform` `zoom` to size it (an image is fitted to the frame first), a
  short `fade` in. Transparent PNGs keep their transparency. A plain colour background or plate:
  `{"op":"solid","color":"#ffffff","at":"11s","length":"4s","track":"V1"}` (a colour matte over the whole frame).
- The user's brand kit (`brand`: logo, colors, fonts, intro/outro) when they have one: titles with `color`
  `"brand1"` follow it, `brand` `action` `"logo"` places the logo ([brand.md](brand.md)).
- Text: `title` with a clear style - big `size`, `bold`, `outline` or `box` for contrast. Check placement with
  `frames`. A pop-in: `"enter":"pop"` (also `fade`, `slide_up`; `exit` the same at the end; `{type, duration}`),
  not size keyframes.
- A date or caption typed letter by letter (documentary look): `"enter":{"type":"type","duration":"1.5s"}` or
  `"type_speed":14` (characters per second); a blinking cursor comes with it (`"cursor":false` without one), `exit`
  `"type"` deletes it backwards. Sound stays separate (a key-click track if wanted).
- Credits or an end roll: one `title` with `"scroll":"roll"` and the names as lines (`"Director\tAnna"` or
  `"Director - Anna"` makes two columns, an empty line between blocks), `duration` long enough to read (about 1 s per
  line); `{"type":"roll","hold":true}` stops the last block in the middle. A news ticker along the bottom:
  `"scroll":"crawl"` (with `box` for a band). The title's length sets the speed.
- Music from the start, cut to the exact end, `fade` out over the last 0.5-1 s; about -14 LUFS ([audio.md](audio.md)).

## Several formats (16:9 and 9:16 …)
Build one format completely, render and check it. For the next format copy the project file (e.g. `ad-16x9.schneidi`
→ `ad-9x16.schneidi`), change the copy with the `format` op (`width` 1080, `height` 1920), then reframe each clip
(see [social.md](social.md)), move titles and logo into the safe area, look at a `frames` sheet and render. Name the
files by format: `<name>-16x9.mp4`, `<name>-9x16.mp4`, `<name>-1x1.mp4`.

## Fully automatic (nobody watching)
Nobody will answer questions: decide, document the decisions in the final report, render every requested format,
check every render ([check.md](check.md)) and report the paths. Use only the material and texts you were given -
never invent claims, prices or legal text for a product.
