# Color: correct, match, looks

## Look with numbers, not only with eyes
`scopes` on a frame (`at`) returns an image plus numbers: luma spread, clipped black/white in %, RGB means, color
cast in % (+ = too much of that channel), saturation. Measure a typical frame of every shot you will touch.

## Correct (first)
The `color` op (Color page grade) per clip, small steps:
- too dark/bright → `exposure` (stops) or `gain`; crushed/flat → `contrast` (1 = neutral) around `pivot`;
- color cast → `temperature` (+ warmer) / `tint` (+ magenta) until the cast in `scopes` is near 0;
- dull → `saturation` (50 = neutral; above 60-65 footage stops looking natural).
Neutral values: lift 0, gamma 0, gain 1, offset 25. `reset` true removes the grade.

## Match shots
Grade one shot, then `copy_attributes` from it to the others (or the same `color` values on all clips), then
check each with `scopes` and adjust the outliers - same scene, same look.

## Grade the whole edit at once: an adjustment clip
One look over many clips (or over everything) without touching each clip: `{"op":"adjustment","at":"0s",
"duration":"<timeline length>"}` puts an adjustment clip on a free video track above everything (the notes give its
id as `{adjustment: id}`); then `{"op":"color","clips":[<id>],"saturation":60,"contrast":1.1,"lut":"edit"}` grades
the picture of every track below it. Effect `clip_shape` on it limits its look to the shape (outside: the picture below as it is). Tracks above it (titles, a logo) stay untouched - put text on a track above.
Correct each shot first (per clip, `Match shots`), the shared look goes on the adjustment clip. `transform` opacity
50 on it = half the look; `fade` in/out blends it in. A `transition` on it (or a dissolve between two adjustment
clips: look A to look B) fades its strength; wipes, luma wipes and dips act as that plain fade there. Effects work the same way (`effect` with `blur`, `glow`,
`ffmpeg_filter`, `shader`): a blur behind a title = an adjustment clip with `blur` on the track between the
picture and the title, as long as the title.

## Looks (second)
`effects` lists the built-in LUTs (`lut` in the `color` op; also `.cube`/`.3dl` files). Log footage needs its
conversion LUT first. A look on top of a bad correction stays bad.
Bundled looks are presets (`presets` in `effects`): `{"op":"effect","clips":[…],"preset":"edit"}` gives the
social-media "Edit" look in one step (LUT `edit`: saturation up, teal shadows, orange highlights, skin kept; plus a
light `frei0r.glow`: `strength` 0.3, `threshold` 0.6 = only bright parts glow). Milder: a lower glow `strength`;
only the color: `lut:"edit"` in `color`.
Effects (`effect` op: blur, glow, halftone, noise, scan lines, gradient …; ids in `effects`) render after the grade,
in the clip's order as `info` lists them; the order changes the picture (blur then pixelate ≠ pixelate then blur).
`effect` with `move` ('up', 'down', 'first', 'last' or a place) reorders them.

## Green screen and hiding things
`chromakey` (Green Screen) keys the graded picture: `color` = the screen's color (pick it from a `frames` image of
the background, not pure green), `distance` = tolerance (raise it until shaded parts of the screen go, ~0.3–0.45),
`softness` = soft edge, `spill` = takes the green fringe off the subject (default full), `spill_range` = chroma range
for spill removal (1 = all greenish tones), `spill_edge` = limit spill removal to a band around the keyed edge (0 =
everywhere, e.g. 0.3 keeps green objects away from the edge). Check with `frames`
over a contrasting clip below. Blurring a face or a plate: a `window` with fill 'blur' (or 'pixelate') on the
clip, then `track_window` so it follows the face – there is no automatic face detection. Pixelate `amount` is the
block size: 100 = 1/50 of the picture height (22 px in 1080p, enough to hide a player name), 50 = half that.
Player names in game clips (kill feed, chat, name tags above heads): `{"op":"blur_names","template":"cs2"}` (or
`valorant`, or `all` = any text, also ammo and timers) finds text-like regions over time (no OCR) and adds rectangle
windows (blur, or `style:'pixelate'`) that grow, shrink and follow moving tags; up to 8 windows per clip. 4:3 game
footage works too (black bars or a clip set to `picture_aspect` 4:3: the HUD zones move with the game's screen). It cannot
read the names, so check with `frames` (a sheet over the clip) and remove false windows (a sign on a wall, a HUD
number) with `{"op":"window","window":n,"remove":true}`; small or low-contrast tags can be missed.

## Limits
Phone footage in HDR (iPhone HLG/Dolby Vision, many Android phones) is shown as SDR by default (`hdr` to_sdr true).
For an HDR video out (only when asked): `hdr` to_sdr false on every clip (all HLG or all PQ) and `render` format
`h265-10` (or `av1-10`, `prores`) - the file keeps PQ/HLG, BT.2020 and the source's HDR metadata. Titles over it stay
SDR-bright (white = the HDR peak), so keep them grey-ish or leave them out.

## Check
`frames` sheet before/after (render a few frames or compare the source with the timeline) and `scopes` once more:
no clipped whites/blacks you did not intend, no color cast left.
