---
name: Edit recipes
description: Three recipes for an open wish - ink look, poses on beats, motion montage
author: schneidi
---

When the user asks for an edit without naming a style ("make a sick edit", "make it cool"):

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
