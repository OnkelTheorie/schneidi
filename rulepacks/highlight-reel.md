---
name: Highlight reel
description: Moment lengths, arc, effects and sounds for game, sports and event reels
author: schneidi
---

- Each moment at least 1.5 s, lead-in at most 2 s before the action (a kill: 1.5 s before the hit), lead-out 0.5-1 s; a kill's moment ends before the death screen.
- Open with a good moment, keep the best for the end.
- Multi-kills and clutches before single kills; vary the moments; drop near-duplicates and moments that are only loud.
- A multi-kill or clutch in one piece: `speed_ramp` fast between the kills, normal on them, `interpolate:"flow"` below 100 %.
- 30 s = 5 to 8 moments. The requested length within about a second.
- Hard cuts on the beat, or a cross dissolve of 0.2-0.3 s.
- With music: the strongest moments on its accents (the drop, the first beat after a break), scene changes on bar ones or phrase starts, a change of pace where the song changes, the end on a phrase end. Not the same length for every moment.
- Effects (punch, flash, shake) only when asked for ("sick", "krass", "epic" counts as asking): `hit` on the kills, at most one `big` on the best moment, `flash` and `shake` only when named. Else offer them in one line at the end.
- No effect sounds unasked; no kill accent on a teamkill.
- Shots and kills stay audible: music a few LU under the game sound at the moments; never only turn the game sound down.
- Intro or outro title 1.5-2 s. A title that names a moment ("ACE") appears on it, not before.
