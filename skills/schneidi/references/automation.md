# Automation: watch folders → highlights → render

Goal: material arrives on its own (a screen recorder, a game clip tool, OBS, a ComfyUI output folder, a camera upload)
and every new recording becomes a cut without anyone clicking - e.g. "new clip → highlight short → render".

## Set up (once)
- `watch` with `add` = the folder: its new media files come into the project's media pool on their own. `bin` puts
  them into a bin (`"Recordings"`, created if missing), `types` `video` skips sound files and images, `subfolders`
  takes those too. Only files that arrive from then on; `existing` true also takes the ones already there.
  `picture_aspect` `"4:3"`: the recorder stretches a 4:3 game to 16:9 - the folder's new videos come in at their
  true 4:3 shape (their clips get `picture_aspect`; off by default).
- Nothing is watched unless a folder is added (`list` shows them, `remove` stops one; imported files stay).
- To see what is still waiting to be cut: edit op `smart_bin` (a saved search in the media pool, e.g.
  `{"op":"smart_bin","name":"New recordings","rules":{"kind":["video"],"used":false}}`). It always shows what matches
  now; `info` lists each smart bin with the media it shows, the app shows it below the bins.
- The project comes first, before any recording: `new` with the recorder's frame rate as `fps` (most game clip
  tools record 60). Game recordings with a Mix stream next to the single streams (OBS, clip tools): `template`
  `game` mutes the Mix; for shorts add `width` 1080, `height` 1920. If the first recording has another frame rate
  while the project is still empty, its `watch` line has a `note`: `edit` op `format` with that `fps` (later it
  cannot change).

## Get the new files
- **One pass** (MCP tool or `schneidi-cli watch project.schneidi`): imports what is new and complete and lists it in
  `new` (file, `seconds`, `frames`, `bin`). Files still being written are `pending` - call again in a few seconds;
  a recorder writes for minutes, a file counts as complete once it stays unchanged for `settle_s` (default 3; more
  for copies over a slow network, which can stall longer).
- **Polling**: every answer has `revision` (counts every file a watch folder brought in). Pass it back as `since`
  next time: `new` then lists everything that arrived after it, also what the app imported on its own.
- **Scripts**: `schneidi-cli watch project.schneidi --follow` keeps running and prints one JSON line per new
  complete file (stop it with Ctrl+C). Example:
  `schneidi-cli watch reels.schneidi --follow | while read -r line; do file=$(echo "$line" | jq -r .file); …; done`
- **App open**: it watches the folders itself while the project is open (one undo step per batch, the new clips
  light up in the media pool) and catches up on what came while it was closed. `@app` and the project's file both
  reach it; `--follow` does not keep the app busy between passes.

## Per new file (e.g. a highlight short)
A short per new recording in one call: `short` with `files` = the new file ([social.md](social.md), "One call") -
it finds the moments, reframes, captions, checks and renders. The steps by hand, for more control:
1. `highlights` on the file (with `region` + `color` for a game's kill feed, else loud moments), `project` passed
   ([highlights.md](highlights.md)). Nothing good in it: skip the file, don't force a video out of it (`edit` op
   `remove_media` takes it out of the media pool, not from disk; the watch does not bring it back).
2. A new timeline per clip (`edit` op `new_timeline`, `aspect` `"9:16"` for a short in a 16:9 project) or a new
   project per clip (`new`, 9:16 for a short:
   [social.md](social.md)); `keep` with the best candidates' ranges. A project file keeps opening the timeline the
   user had open: give `check`, `frames`, `loudness` and `render` the new one as `timeline` (id or name from the
   `edit` answer).
3. `check` the project (`for` `shorts`, `reels` or `tiktok` for a short), `render` with a new name per clip
   (preset `"shorts"`, `"reels"` or `"tiktok"`).
4. Look at the result (`check` on the rendered file) before anything is uploaded; report what you made. With music
   or kills a `render` with `review` `"sheet"` before the real render shows hits off the beat and late hooks
   without a person looking ([story.md](story.md)).

**The same video for many inputs** (products, episodes, players): a content template filled from a table -
`templates` `fill` with `rows` (CSV/JSON) and `out_dir` makes one project and video per row, a bad row is reported
and the others are done ([templates.md](templates.md)). Run it with `dry_run:true` first.

Unattended runs add nothing nobody asked for: no effect sounds (`short` keeps `sfx` `off` unless the user set it), no
`hook_variants` (the user picks one), no `broll` (a plan for the user). What the user wants every time belongs in the
script or the request, not in your defaults.

Keep the project small: one project for the watch folder, one timeline (or project) per output. Several files that
belong together (one match in parts) can go into one cut - wait until the last one is no longer `pending`.
