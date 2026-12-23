# The project open in the app (`@app`)

When the user talks about "the open project", "in the app" or "what I'm looking at", use `@app` as the project.
Every command then works on what the app shows, unsaved changes included; `info` adds the playhead and selection,
`app` can seek, play, select, undo and save, and `open` shows files there (a recording goes into the app's media
pool and is selected; a .schneidi project opens, never over unsaved changes).

- **The result belongs in the open project**, not in a project file beside it that the user never sees: a new
  version (another format, a short from a long edit) goes into a new timeline with its own resolution
  (`new_timeline` with `aspect` `"9:16"`, or `format` with `timeline`): the 16:9 edit next to it stays as it is.
  A 9:16 copy of an edit with every clip following its subject: `new_timeline` with `from`, `aspect` `"9:16"` and
  `reframe` `"auto"` ([social.md](social.md); 4:3 game footage with black bars or stretched to 16:9:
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
