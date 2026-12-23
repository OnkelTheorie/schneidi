---
name: Drawn scenes
description: Design rules for pictures drawn by a script (op `code`)
author: schneidi
---

For clips made with op `code`:

1. **Show the thing the sentence is about.** Ask: with the sound off, would somebody guess the sentence? A turning pyramid, a
   pulsing circle or floating particles say nothing. "It removes the pauses" = a recording whose gaps close.
2. **One event every 0.5 to 1 s**, each a consequence of the one before: appears → marked → cut → closes → result. Write the
   list of events with their seconds first, then the code. The op answers `still` where nothing changes for over a second.
3. **Tie the events to the words** with `since("word")`; a word heard wrong: `since(4)`, its place in `input.words`.
4. **Fill the frame, the first picture too** (it is the thumbnail and the hook: never start empty). The main thing takes 70 to 85 % of the width; in 9:16 leave the bottom fifth and the right edge free
   (app buttons, captions).
5. **Few words, large.** At most 4 on screen, 60 px or more at 1080 wide. The captions say the rest.
6. **One background, one ink, one accent**, a warning color only for what goes away. Take the colors from the video or
   the brand kit; pass them as params.
7. **Real detail instead of decoration**: a waveform with loud and quiet parts, a clock that counts, a cursor that clicks.
8. **Movement has a cause**: arrive with `spring` or `ease.out` in 0.2 to 0.5 s, leave faster than you came, let the rest stand
   still. Not everything at once: 0.08 to 0.15 s between neighbors.
9. **End on the result** and hold it 0.5 to 1 s.

Then look: `frames` at every event and halfway between two. Text cut off? Things on top of each other? Empty half? Fix, look again.
