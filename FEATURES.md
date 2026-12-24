# schneidi features in detail

The [README](README.md) has the short overview and how mature each area is. This page has the details, grouped like
the overview. Everything listed here is also reachable from the command line and MCP unless it is a pure UI matter.

## Editing

- Multiple video and audio tracks: cut, trim, move, snapping, undo/redo
- Timeline zoom and scroll change **only on user input** – nothing jumps when clips get shorter
- Slip and slide tools; ripple and roll trims; a two-up/four-up trim view while dragging an edit
- Compound clips and several timelines per project
- Clip speed / retime and speed ramps; **smooth slow motion** with in-between frames (blended, or computed from the motion with an own optical flow; never across a scene cut) – chosen in the Inspector or the speed dialog (Ctrl+R)
- Copy and paste overwrites nothing: without room at the playhead, clips go to the next free track (sound below, picture above)
- **Multicam:** a multicam clip from several recordings of one event, synced by sound, markers, In points or start; the viewer shows up to 16 angles at once (more on pages) – click or press 1–9 to cut, change angles later, flatten to normal clips
- Text-based editing: the Transcript panel shows what is said – delete words to cut them, remove pauses
- **Overview strip** (Timeline › Timeline View Options › Overview Timeline): the whole timeline at a glance above the detail view – clips in track colors, markers, sections, the playhead and the visible part as a rectangle; click to jump, drag to scroll, drag an edge to zoom
- Markers, notes and story sections follow ripple edits: what comes after a ripple delete or trim moves with the content, markers in the removed part go with it, closing a gap moves them to the cut
- **Timeline exchange:** import and export FCP7 XML, OpenTimelineIO and EDL – bring a cut over from Premiere Pro or DaVinci Resolve, or hand one over for finishing
- `schneidi <file>` while the app runs hands the file over: a project opens, a video lands in the open project's Media Pool; File › Open Video as Project starts a project in the video's own format
- Contact sheet: stills of the timeline with timecodes as one picture (File › Save Contact Sheet)
- **Sound while scrubbing:** dragging the paused playhead and stepping frame by frame plays short, faded slices of the mix, so you find a word or a hit by ear (on by default, Shift+S)
- An empty start of the timeline is shown hatched; the export leaves it out by default (the file starts at the first clip, sound, subtitles and chapters move along; "Leave out the empty start" on the Deliver page keeps it, an In/Out range is exported as set)
- **Close gaps automatically on track 1** (Shift+N, off by default on the desktop): clips on V1 stay back to back – deleting closes the gap, dropping inserts, dragging reorders; track automation moves along; only gaps an edit opens are closed, subtitles are never deleted by it
- **Settings › Timeline:** zoom at the mouse or the playhead; what happens after moving the playhead; the mouse wheel per modifier key with presets for people used to Premiere Pro, Vegas, Kdenlive, Shotcut or CapCut; follow during playback (off, page by page, centred); times as timecode, seconds or frames; snapping targets and distance; what Space does when stopping; default lengths of stills and transitions; step sizes; track height; loop without In/Out; the default transition for Ctrl+T; K+J/L steps a frame or plays at half speed; pinch on the touchpad zooms; a backup copy every 30 s to 10 min. The defaults keep the earlier behaviour; dragging with the middle mouse button pans the timeline

## Touch and phone layouts (experimental)

- **Touch input** on touch screens and tablets: larger grab zones for a finger, pinch to zoom the timeline, kinetic scrolling, long press for the context menu, drag and drop by finger, the on-screen keyboard where you tap (Settings › General › Touch mode: Automatic, Always, Never)
- **Layouts Phone, Tablet, Desktop** (setting "Layout"; on Android it follows the screen and switches live when the device turns): the phone timeline keeps the playhead in the middle and scrubs with a swipe, a tap selects a clip with trim handles, hold and drag moves it, the main track is magnetic
- **Phone bars with at most five large buttons:** four tools at the bottom that follow the selection (nothing selected: media, text, voice-over, export; a clip: split, delete, volume, speed) and "More" with the rest as a sheet of tiles; five controls above the timeline (select/blade, snapping, magnetic track 1, linked selection, timeline list); nothing scrolls sideways
- **Android app (prototype):** no download yet; an own gallery to add videos in order, import from the phone's storage without a copy, export into fixed folders by kind (`Movies/schneidi`, `Music/schneidi`, …) that show up in the phone's media library; the picture engine runs on the phone's graphics chip (OpenGL ES) and decodes with MediaCodec (on a Galaxy A51 1080p60 plays at 31–34 frames/s); playback pauses in the background and the sound device stops while paused. It contains no GPL encoders and offers no extensions
- Limits: touch was tried on one Android phone and in automated tests, not yet on a touch laptop or a Windows tablet; the Android app has no audio focus, and the first picture after Play takes up to about a second

## Direct page

- **Edit by recipe** (the Direct page, Shift+1): drop clips from the Media Pool or a file manager, or take the current timeline, and pick a recipe – schneidi analyses the material on your computer and lists suggestions, each with its reason. Click one to play it in the viewer, the checkbox takes it in, drag to reorder, From/To move its edges, Delete takes it out; the strip at the bottom shows the timeline they give. **Accept** builds it as one undo step; then "Open in Edit" or "Export…". Works without any chat AI
- **Short:** the best moments as a 9:16, 1:1 or 4:5 short for YouTube Shorts, Reels or TikTok, up to three variants without shared moments (each its own timeline), the hook first and starting on the action – at most 1.5 s before the first hit and ending where the player dies, rather shorter than padded with dead footage, a mild zoom punch on each hit; a replay clip without a kill gives its end; after Accept one more button adds word captions and mild effect sounds
- **Voices in game clips:** laughter and voices that get loud in a microphone or voice-chat stream are moments too; the voices heard in a moment are mixed in over the game sound (ducked by 6 dB), quiet voices raised to the loudest of the same recording. The desktop a recorder leaves at a clip's end is cut off, and CS2 is recognised from the picture when the file name does not say it
- **Highlights:** a highlight video of any material – kills from a CS2 or Valorant kill feed, loud moments, laughter, applause, cheering, screams, lots of movement or scene changes; best first or in time order, a target length or all, never the same scene twice; music of your own or the music bed, fitted to the length with the cuts on its beat
- **Talk without pauses** (interviews, podcasts, vlogs, tutorials): every pause where all voices are quiet, and filler words as far as the transcript has them, as suggestions; Accept makes a copy of the timeline without the chosen ones
- **Fill a template:** the best shot of the material for each clip field of a template (long enough, sharp, well exposed, matching the field's label)
- **From a script:** the takes of each sentence of a script; the best one is on, the others ready to swap in
- **Own wish:** with an AI provider set up, a line on the page sends a wish ("only rounds with the AWP") to the AI chat, which answers with new suggestions on the page
- The same for an AI: the `direct` command (suggest, then apply all, some, with moved edges or in another order); analyses run in the background, can be canceled and are cached per file

## Shorts, templates and brand

- **A format per timeline:** a 9:16 short (or 1:1, 4:5) next to the 16:9 edit in one project; copy a timeline into another shape in one step; pasting between timelines of different shapes converts positions
- **Auto reframe:** footage fills a frame of another shape and follows its subject – the view holds still, moves smoothly and jumps only at scene cuts; in game footage the kill feed stays readable as a cropped copy at the top. Or fit the whole picture in with a blurred copy around it, on one track
- **Accents** on hits and drops in one click: zoom punches (flash and shake only when asked for)
- **4:3 game footage:** black bars are found and cropped; a 4:3 game that the recorder stretched to 16:9 is unstretched (per clip, per file or as a watch folder preset) and shown with black bars or blurred sides
- **Blur names:** finds player names in CS2 recordings (team list, kill feed, chat, the name bar) and covers them with blur windows that you check on the Color page – own text detection on your computer, no OCR service. A Valorant template exists but is less tested; small name tags in the 3D picture are often missed
- **Start templates:** begin a project as a game recording, a podcast/interview or a vertical 9:16 video – or save your own setup (tracks, names, muted mix) as the start of every new project
- **Templates:** a finished video from a template in one step – mark clips, titles, the song and the logo of any project as placeholders, then fill them by dragging files from the Media Pool onto them (File › New from Template… shows every template as a tile with preview, format, length and fields). A clip that is too short is trimmed, slowed, frozen or looped as the placeholder says, other shapes are reframed, long text gets smaller, the song is cut to length on its phrases. Five built in (a short with a hook, a gaming highlight on music, a 15 s product clip, a podcast clip, an intro/outro with logo); save your own and pass them on as a ZIP
- **Many videos from a table:** one template, a CSV from Excel or a JSON list – one project and one video per row (`schneidi-cli template fill product-15s --rows products.csv --out_dir out`), e.g. a clip for every product
- **Brand kit** (Workspace › Brand Kit): your logo with its corner and size, up to four colors, two fonts and an intro/outro clip – set once for all projects, changeable per project; titles take "brand color 1" instead of a fixed value and follow when the kit changes; logo and intro/outro go into the timeline only when you ask

## Media and import

- **Media Storage and Media Pool:** look at a file and skim through it before importing, set In/Out and insert; filter the pool by flag, clip color and type; remove clips together with their uses in the timeline in one undo step
- **Watch folders:** new files in a folder (your screen recorder's, for example) come into the Media Pool by themselves – only once they are finished; `schneidi-cli watch` for automatic workflows
- Files with several audio streams (OBS): import presets per stream title – mute the mix, leave out streams, name the tracks, pick a stream's channels
- **Search** in Media Storage (sub-folders in the background, sort, filter by kind) and across the whole project in the Media Pool, including format words; several words, one typo allowed
- **Find Missing Media…** at any time (File menu, Media Pool context menu): looks near the old location and checks size and kind of what it finds
- **Interlaced footage** (camcorders, TV recordings) is deinterlaced when it is read – the same filter (bwdif) in the preview, the proxy and the export
- **HDR phone footage** (HLG, PQ) looks right without a setting: shown and exported as SDR (switchable per clip). Limits: PQ above 1000 nits is pressed into white (mastering metadata is not read yet), Dolby Vision only through its HLG/HDR10 base layer, and HDR clips sit a little darker than SDR clips in a mixed timeline
- Own video decoding, also on the graphics card (NVIDIA, AMD/Intel via VA-API); proxy media and a render cache for smooth playback – schneidi offers proxies when playback cannot keep up; proxies are made by the graphics card's encoder when there is one (Settings › Proxy encoder)

## Compositing and effects

- **Compositing page:** a node graph on any clip, shown as layers (blend mode, mask, opacity per layer) or as nodes with links; nodes for clips, files, colors, gradients, text, merge, transform, crop, blur, grade and any effect; handles in the viewer; "Comp from Selection" turns stacked clips into one graph with the same picture
- **Masks and keying:** rectangle, ellipse, polygon, bezier and gradient masks (soft edge, invert, combined), mattes from luma or alpha; a chroma and luma keyer with spill removal and a matte refiner (grow/shrink, soften, clip black and white)
- **Adjustment clips:** a clip without a picture of its own; its effects, color, zoom and opacity work on every video track below it
- **Around a cut-out:** `aura` (a glow that hugs the person, with a bright core or rising flames), `sparkle` (glowing dots and star twinkles) and `echo` (delayed copies)
- **Code clips:** a small script draws the picture – charts, explainer cards, animated graphics – and knows the words spoken and the beats under the clip; its values are in the Inspector. The script sees no files (except pictures you name) and no network, and one that came with someone else's project runs only after you allow it
- **Tracking:** one point, two points (position, scale and rotation – for a sticker on a surface), four corners with a corner pin, or a face; masks and transforms follow the tracker, and a lost point fades out or holds
- **Text behind an object:** click "Pick surface in picture" and then the wall, pillar or car – schneidi outlines it and a title passes behind it
- **Shapes and drawing:** circles, arrows, stars and more right on the video, a shape that blurs or pixelates what is below it, strokes painted in the viewer (P); every shape is a clip
- **AI cutout** (an optional extension): cuts out a person without a green screen, for text behind them or a new background
- **Recipes:** green screen, text behind the subject, a blurred face that follows, picture-in-picture with a frame, a title with a mild glitch, a tracked sticker – one click in the Effects Library; save your own graph as a recipe and share it as a ZIP
- **Write your own effects:** an FFmpeg filter chain or your own GLSL shader as an effect – written by you or an AI; code that comes with someone else's project or recipe runs only after you say you trust it
- Own effects (green screen with spill removal, glow, halftone …), effects with keyframes in any order; import effect presets from Kdenlive and Shotcut
- Video stabilization (own implementation)

## Titles and text

- Titles (also an animated counter and a progress bar) with **title looks** – gradient or texture fill, a 2.5D edge, drop shadow, glow – and **real 3D text** (extruded, beveled, lit, turned in space)
- **Typewriter** as a title's entrance or exit, letter by letter with a cursor
- Fades and transitions (dissolves, dips, wipes, push and whip; negative hit, zoom, spin and glitch for cuts on the beat)
- Subtitles from speech (whisper.cpp, offline) – pick the voice tracks, one subtitle track each; in game recordings with a separate microphone stream it listens to the microphone, so song lyrics stay out of the subtitles; an optional download under Workspace → Extensions
- **Captions per speaker:** for a short, each voice stream (microphone, voice chat) is transcribed on its own; every speaker gets a caption track with its own colour, at the time the words were spoken, edges snapped to the sound; automatic captions keep a line only when both installed Whisper models hear the same words (`captions_check`, a setting; the lines left out are listed)
- **Word list** for names and slang that speech recognition should know (Settings › General › Transcription, `transcribe vocabulary`), common game terms as a switch (off by default)
- **Speech recognition levels:** "Accurate" (Whisper large-v3) and "Fast" (large-v3-turbo), downloadable from the transcription dialog, and an optional "Very fast" (Parakeet v3) for long recordings and weak computers in the 25 European languages it knows; or a whisper.cpp model file of your own (`transcribe quality accurate|fast|very_fast`)
- **Subtitle length** Automatic, Normal, Short or Very short (Automatic picks Short for 9:16) and "Re-split subtitles" for an existing track; subtitles and captions never run over a cut
- **Word captions:** karaoke (the spoken word lights up), one word at a time, or one word per beat of the music, from the transcript's word times; export as SRT or WebVTT, or as a subtitle stream inside the MP4/MKV/WebM
- Copy, cut and paste subtitles (also together with clips, and as plain text); a single subtitle can have its own style – colour, size, font – while the rest follows the track

## Color

- **Color page:** color wheels with a master wheel below each, contrast, saturation, temperature, tint and exposure, LUTs (.cube, .3dl, .csp, Hald)
- **Curves** (master, R, G, B, hue vs hue, hue vs saturation, luma vs saturation) over a histogram of the picture, with keyframes (the whole curve per key)
- **Qualifier:** picks a color – sky, skin – by hue, saturation and brightness with soft edges, a mask view and its own correction. Can be limited to a shape window; with a qualifier or hue curves active, a fine 65-point user LUT is resampled to 33 points
- **Stills gallery:** keep a still of a grade, compare it with a wipe or side by side in the viewer and apply that grade to other clips; also from the command line (op `still`, `frames still:`)
- **Windows** (rectangle, ellipse, soft edge, invert): grade only part of the picture, or blur, pixelate or cover a region (a face, a name, an overlay); **tracking** makes a window follow a moving object
- A built-in **Edit look** preset (teal shadows, warm highlights, skin kept, a soft glow) in one click; copy and paste grades (`=`/`-`); the timeline filmstrip and the Media Pool show the grade; green screen with an eyedropper on a large picture of the clip
- Video scopes: waveform, RGB parade, vectorscope, histogram – also in a window of their own, with a wheel zoom of 1–8× that the scale follows
- **Input color space per clip:** Rec.709, sRGB, Rec.601, Display P3, Rec.2020, HLG, PQ and camera log (Apple Log, S-Log3, V-Log, LogC3) are converted into the Rec.709 picture, on the graphics card; "Automatic" leaves normal video alone and maps HDR to SDR
- **Photos by their color profile:** Display P3 (phones), Adobe RGB and CMYK photos show their real colors
- **Camera raw photos (DNG)** with schneidi's own developer, also lossless-compressed and linear ones (ProRAW, Expert RAW). Photos only, no raw controls yet
- **Color matrix:** an effect with a 3×3 matrix and offsets in linear light, every value with keyframes – mix or swap channels, rebuild a camera profile

## Sound

- **Own audio engine (SMT):** sound is read, mixed and played sample-exact – lips in sync within about 1 ms in the viewer, no clicks when stopping, jumping or moving faders, real 24-bit export; choose the output device, survives an unplugged headset
- **Studio page:** the audio tracks fill the page with large waveforms; a mixer column on the right with a narrow strip per track (EQ and compressor curves to drag, pan, mute/solo, fader) and the master with its limiter and a large loudness readout (integrated, short-term, momentary, LRA, true peak); a tools drawer below the tracks cleans a voice, ducks the music under speech, brings the whole mix to a target loudness (YouTube −14, podcast −16, broadcast −23 LUFS) in one click, records a voice-over and browses the effect sounds
- **Track automation:** a track's volume and pan as a curve – set points on the line (rubber band) or draw with the pen, smoothed; in **write mode** ride the fader or the pan knob while it plays and the moves are recorded – Touch glides back to the curve on release, Latch holds the last value until stop or a jump; the curves follow ripple edits and show in the Edit timeline (CLI/MCP: ops `track_volume`, `track_pan`)
- **Multichannel sound:** stereo, 5.1 or 7.1 projects; route single channels of a source to their own track (a wireless mic on channels 3/4 of a camera file), and each clip's waveform shows exactly the stream and channels it plays; a surround panner per track (depth, center, LFE send), meters per speaker, a stereo downmix to listen on headphones, loudness (EBU R128) over all channels; export 5.1/7.1 as AAC, FLAC or WAV, and 5.1 as AC-3 (Dolby Digital) in MP4
- Per-track EQ (6 bands) and compressor, ducking (music goes down while someone speaks; game sound only under its loud moments)
- **Music bed:** background music of its own, computed on your computer (no samples, no license questions) – hype, lo-fi, epic or funk, any length, ending on the last frame; its beat grid is known, so cuts snap to the beat without analysing; it sits under the program sound and ducks under speech (Direct page › Highlights, op `music_bed`)
- **Cut pauses** (op `cut_pauses`): a pause counts only where every chosen track is quiet, each with its own threshold (a noisy mic does not block the rest), optional filler words (äh, um, euh … from the transcript), markers move to the cut
- Loudness and true-peak meters, a master limiter that holds a true-peak ceiling, volume and loudness normalization
- **Clean Voice:** removes background noise (RNNoise) and evens out the level of speech in one step; pauses keep a quiet room tone instead of going silent; audio noise reduction (own implementation)
- **Voice-over recording:** arm a track and record from the microphone while the timeline plays; the take lands exactly where you heard it (input latency compensated)
- **Text to speech** (Piper, offline, an optional download): type a narration and get a voice clip with word captions; English and German voices
- **Effect sounds** (Effects › Sounds, or op `sfx`): CC0 recordings and computed risers for whooshes, hits, impacts and clicks, set as loud as the sound where they land – only where you put them or ask for them, never by themselves; your own sounds from the effects folder too
- **Sound-aware cutting:** J/L cuts and room tone, a song cut to the video's length on its phrases with its real ending, events snapped to the beat, a rough cut from a script with the best take of each line, jump cuts hidden by a zoom, B-roll that matches what is said

## Export

- Export and render queue: H.264, H.265, AV1, VP9 (WebM), ProRes and DNxHR, animated GIF, PNG/TIFF/JPEG image sequences and audio only (AAC, MP3, Opus, WAV, AIFF, FLAC, Apple Lossless); a timeline with only sound is offered as MP3
- Hardware encoders (NVENC, VAAPI, Quick Sync) when available, else x264/x265 (included in the downloads; a GPL-free build uses OpenH264/kvazaar)
- **10-bit export** for H.265 and AV1 (software encoders and NVENC; VAAPI and Quick Sync 10-bit are not yet checked on real hardware)
- **s264** (experimental): schneidi's own H.264 encoder as an extra choice on the Deliver page – in two-pass faster than x264 medium on game, calm and animation footage, slower on camera footage and in CRF mode; a second build for CPUs with AVX2 picked at run time (same streams); constant-quality (CRF) export and a size prediction that keeps capped exports (the "Web" preset) near their bit-rate cap; with a buffer limit (VBV) the same stream on any thread count; a fast speed stage (`render` `speed: "fast"`); never the default, x264 stays the encoder to use
- **Separate audio tracks** (Deliver switch, `render audio_tracks:"separate"`): the mix first, then every audio track as a stream of its own, named after the track, with its fader, pan, EQ, compressor and clip effects – for a remix later (MP4, MOV, MKV, MKA, WebM, MXF, NUT)
- **HDR pass-through:** HDR footage shown as it is (all HLG or all PQ) exported to a 10-bit format stays HDR, with the source's mastering display and light levels; titles and graphics keep SDR values
- **Export color space:** a video file in Rec.2020 (8 or 10 bit), HLG or PQ (10 bit) instead of Rec.709, converted on the graphics card and tagged correctly. It is the same SDR picture in another container, with white at 203 nits: no extra brightness or colors are made up
- Presets for YouTube, YouTube Shorts, Instagram Reels and TikTok cap the bit rate; an export quality "Like source"
- **Render to a file size** (Deliver "Max. file size", `render max_mb`): the bit rate from the length and the sound, the picture scaled down in steps when it would get too few bits, one more try when the file came out too large – for Discord, WhatsApp or mail. Fits on the first try with x264, NVENC and OpenH264; VAAPI and Quick Sync are untested with it
- **Smart Render** copies unchanged parts of H.264/H.265 recordings instead of encoding them again
- **Check before export:** one click on the Deliver page (or `check` for an AI) finds what often goes wrong in finished videos – a forgotten frame between two clips, missing files, subtitles too short or too fast to read, clipping, loudness off the target, silence at the end, game sound buried under the music, text that TikTok/Reels/Shorts cover, black bars, stutter in recordings, and for an AI also the platform's length limit (`check --for tiktok`); one click fixes peaks and loudness (master limiter and fader), closes gaps (ripple, or extends a still), removes or shortens subtitles past the end and lowers music that is too loud under speech – one undo step, then the check runs again

## AI, command line and automation

- **AI chat in the app:** tell an AI what to do in the open project – Claude, OpenAI-compatible services (OpenAI, OpenRouter, LM Studio, your company's proxy …) or a local model with Ollama; automatic or review mode, and a microphone button to speak instead of typing (recognised locally with whisper) ([details](README.md#ai-chat-in-the-app))
- **See what an AI does:** clips it adds or changes light up in the timeline, the AI log lists every step (a click jumps there), its analyses and renders show with progress
- **AI director:** a searchable index of your footage (every shot with its quality, what is said and heard; search "where does he laugh"), the edit laid out as a story with a hook and a payoff and checked for pace, the AI's cut plan shown with a reason per step before anything changes, and a review render with cuts, beats and hits burned in for checking its own work
- **Your rules and notes for every AI:** rules for all projects or one, notes an AI saves and you can edit or delete, and, if you switch it on, preferences it learns from you. Your general rules and notes stay on your computer until an AI you use reads them; a project's rules are saved in the project
- **Rule packs:** editing preferences as a text file, to switch on, import and pass on. Eight come with schneidi, all off; a pack from someone else is shown in full (hidden characters too) before you take it, and no AI can switch one on
- **Picture story from a script:** each line gets its voice (offline text to speech or your recording) and its picture, sounds and action land on words, music sections with stops
- **Command line and MCP server** (`schneidi-cli`, locally or over HTTP on a server): scripts or an AI assistant can edit almost everything the app can – find pauses, scene changes, loud moments and events in a part of the picture (kill feed, score), pick highlights (your own kills, loud fights), make a finished short of game recordings in one call, build compositing graphs (recipes, keys, masks, trackers, cutouts), fill templates (also one video per row of a table) and apply a brand kit, sync recordings by their sound, build multicam clips, transcribe, cut and trim, grade, animate, mix, duck music and normalize, measure loudness, look at frames (or a detail of them) and scopes, render ([details](README.md#command-line-and-ai-editing-mcp))
- **A small tool list for AI clients:** the MCP tools describe themselves in about 4,000 tokens (one or two sentences, the common parameters); the details come through `help` when needed, and a wrong parameter, op or tool name is answered with the nearest valid one

## Interface

- Seven pages – Media, Edit, Compositing, Color, Studio, Direct, Deliver – pages you don't use can be hidden, and the start page is a setting (File › Settings › General)
- Background work (analyses, proxies, the render cache) shows small at the bottom right with progress and a ✕ that cancels
- Guided tours on a built-in practice project (first steps, editing, color, compositing, task guides)
- The mouse side buttons go back and forward (bins and folders in the Media Pool, the file browser, out of a nested timeline)
- Fully customizable keyboard shortcuts and mouse side buttons, two per function – presets (standard, beginner, Premiere, Final Cut; `.kys` import) and whole sets to save and load, a key trainer; panel sets for the Edit page, panel sizes remembered per page
- Large viewer (one click hides the panels beside it), full-screen viewer and the preview on a second monitor
- Language and design change without a restart (project, undo history, playhead and running jobs stay); a change of the interface size still restarts
- Themes, an interface size setting, 16 UI languages (English, German, Spanish, French, Polish, Russian, Ukrainian, Japanese, Portuguese (Brazil), Chinese (Simplified), Italian, Hindi, Dutch, Turkish, Korean, Indonesian – the newer ones translated by AI, improvements by native speakers welcome as issues)
