# Benchmarks

Every benchmark run schneidi has on record, newest at the bottom of each table. Nothing here is a highlight reel: runs
that were disturbed by other load, partial runs and numbers that got worse are listed too. Only runs that were actually
measured appear; versions without a run have no row. Dates are ISO.

## Machines

| Name | Hardware |
|---|---|
| PC | Ryzen 5 5600X, GTX 1070, 16 GB RAM, Linux |
| Server | Ryzen 5 PRO 2400G (4 cores / 8 threads, Vega 11), 16 GB RAM, Linux, measured inside a Docker container, no GPU decoding or encoding |
| Phone | Samsung Galaxy A51 (Exynos 9611: 4 x 2.3 GHz Cortex-A73 + 4 x 1.7 GHz Cortex-A53, 4 GB RAM, 3.5 GB usable), Android 13, Termux, CPU only (no hardware encoder/decoder used yet) |
| Pi | Raspberry Pi Zero 2 W: 4 x 1 GHz Cortex-A53, 512 MB RAM (415 MB usable) + swap on SD card, Debian 13 ARM64, no hardware decoding |

## Method

- **Fixed material and suite.** The server history uses one suite (`tools/bench.py`, suite version 1) and one fixed set of
  files ("material thinkstation-1": a 1080p60 H.264 game recording, a 1080p60 CS2 clip with 5 audio tracks, a browser
  recording, an HEVC copy; one normal project; one large 1080x1920 project with 27 clips and about 60 titles). Only runs
  with the same machine, the same material and the same suite version are compared. If a suite or the material changes,
  it gets a new version/name and old numbers are not mixed in.
- **What a step measures.** *startup*: time until the window is shown (median of the runs), empty and with a clip.
  *probe*: reading file information. *export*: 10 s of video written, frames per second for a plain file and for the
  project, time to the first frame (best run of the runs). *playback*: frames shown per second and the longest gap between
  two shown frames. *render*: command-line render of the project and of the large project with all threads, time and peak
  RAM. *memory*: peak RAM after playback and after memory was given back. *compose*: milliseconds to mix 4 tracks of one frame.
- **Build.** `RelWithDebInfo`, built from the commit named in the row; the server runs use Docker for constant conditions.
- **Load.** The run records the system load before it starts. Rows with a high load are marked; their time numbers are not
  reliable (RAM and compose numbers hold up better).
- **Raspberry Pi, phone and PC tests** are single measurements on real hardware with the tools named in the sections below, not
  runs of the suite.

### Reproduce

```
cmake -S . -B build -G Ninja -DSCHNEIDI_TESTS=ON -DCMAKE_BUILD_TYPE=RelWithDebInfo && cmake --build build
tools/bench.py --build build --material material.json --out results/<name> [--compare older/result.json] [--only startup,export] [--runs 3]
```

`material.json` lists the test files (`media`, `project`, optional `big_project`, `seconds`). The script writes
`result.json`, `summary.md` and logs; with `--compare` a number more than 15 % worse than the older run is marked and the
exit code is 3. The material files themselves are not part of the repository, so a run on your own files is only
comparable with your own earlier runs. Linux only.

## Server (Ryzen 5 PRO 2400G, Docker), suite 1

Columns: window shown, empty / with clip (ms) | probe per file (ms) | export fps, plain file / project | time to first
frame, file / project (ms) | playback shown fps / longest gap (ms) | render of the project, all threads (s) | render of the
large project, all threads: s / peak RAM (MB) | memory peak / after giving back (MB) | compose 1080p RGBA / YUV (ms).

| Version | Date | Load | Start (ms) | Probe | Export fps | 1st frame (ms) | Playback | Render (s) | Large project | Memory (MB) | Compose (ms) |
|---|---|---:|---|---:|---|---|---|---:|---|---|---|
| 0.14.1 [a] | 2026-10-30 | 8.7 | 500 / 503 | 0.46 | 31.6 / 33 | 244 / 246 | 59.9 / 21.5 | 2.45 | 58.57 / 4348 | 1238 / 531 | 18.75 / 38.45 |
| 0.15.0-dev (69191ed) [a] | 2026-10-30 | 4.5 | 472 / 400 | 0.31 | 28.1 / 29.5 | 424 / 429 | 57.2 / 44.5 | 2.2 | 37.45 / 1562 | 1198 / 820 | 22.64 / 34.93 |
| 0.15.0 + speed fixes (77591ea) | 2026-10-31 | 0.3 | 403 / 394 | 0.31 | 32.2 / 33.6 | 130 / 219 | 61.6 / 40.2 | 2.14 | 37.43 / 1563 | 1156 / 641 | 19.01 / 30.7 |
| 0.15.0 | 2026-11-01 | 0.6 | 393 / 392 | 0.5 | 32.2 / 33.5 | 131 / 225 | 62.9 / 19.9 | 2.16 | 38.02 / 1533 | 1167 / 653 | 19.31 / 31.43 |
| 0.15.1 | 2026-11-02 | 0.5 | 393 / 407 | 0.3 | 32 / 33.5 | 122 / 210 | 61.7 / 21.3 | 2.16 | 38.02 / 1547 | 1158 / 635 | 18.99 / 31.42 |
| 0.16-dev (3f197ea) [b] | 2026-11-02 | 13.2 | 759 / 693 | 0.98 | 22.6 / 24.3 | 131 / 272 | 51.4 / 506.8 | 4.06 | 70.79 / 1533 | 1178 / 648 | 19.74 / 31.48 |
| 0.16-dev (3e60f00) [b] | 2026-11-03 | 15.3 | 444 / 449 | 0.32 | 32.1 / 33.6 | 109 / 230 | 59.2 / 22.4 | 2.79 | 38.04 / 1537 | 1143 / 631 | 18.98 / 30.61 |
| 0.16.0 (e661a4f) [c] | 2026-11-03 | 0.5 | 444 / 444 | - | - / - | - / - | - / - | 2.22 | 38.06 / 1880 | - / - | - / - |
| 0.16.1 [b] | 2026-11-05 | 16.5 | 412 / 391 | 0.33 | 32 / 33.4 | 126 / 231 | 60.8 / 21.5 | 2.19 | 37.28 / 1550 | 1153 / 633 | 19.13 / 30.62 |
| 0.17.0 (791ddfd) | 2026-11-05 | 4.3 | 391 / 400 | 0.32 | 31.8 / 33.5 | 143 / 212 | 59.7 / 22.8 | 2.17 | 37.88 / 1917 | 1169 / 634 | 18.79 / 30.71 |
| 0.18.0 (13e0e58d) [d] | 2026-11-06 | 0.3 | 418 / 433 | 0.42 | 31.9 / 33.2 | 152 / 214 | 60.7 / 22.9 | 2.17 | 39.23 / 1570 | 1277 / 670 | 19.4 / 31.12 |
| 0.19.0 (b5197a8c) [e] | 2026-11-07 | 0.1 | 453 / 443 | 0.33 | 32 / 33.5 | 113 / 248 | 57.1 / 23.4 | 2.15 | 37.45 / 1554 | 1168 / 651 | 21.84 / 35.48 |
| 0.20.0 (4208f321) [f] | 2026-11-09 | 1.0 | 403 / 385 | 0.43 | 32.3 / 33.6 | 134 / 228 | 60.2 / 23.8 | 1.88 | 37.83 / 1552 | 1167 / 635 | 19.57 / 30.86 |
| 0.21.0 (c83ad1cc) [g] | 2026-11-12 | 0.8 | 399 / 394 | 0.31 | 32.1 / 33.2 | 127 / 218 | 57.1 / 19.0 | 2.16 | 38.45 / 1549 | 1165 / 652 | 19.51 / 31.03 |
| 0.25.0 (2c88f113) [h] | 2026-11-21 | 0.4 | 224 / 223 | 0.32 | 31.7 / 33.1 | 133 / 241 | 56.9 / 23.7 | 1.96 | 39.07 / 1927 | 1166 / 635 | 19.26 / 30.93 |
| 0.26.0 (d61bf445) [i] | 2026-11-25 | 0.5 | 249 / 241 | 0.44 | 31.9 / 33.2 | 115 / 241 | 58 / 20.2 | 2.18 | 38.9 / 1568 | 1177 / 636 | 19.11 / 30.98 |
| 0.27.0 [j] | 2026-12-01 | 3.5 | 237 / 257 | 0.34 | 31.4 / 33.2 | 136 / 229 | 60.5 / 19.6 | 2.08 | 37.94 / 1907 | 1166 / 655 | 19.12 / 31.04 |
| 0.28.0 [k] | 2026-12-08 | 0.4 | 249 / 252 | 0.37 | 32.2 / 32.8 | 131 / 242 | 58.2 / 21.5 | 2.09 | 37.77 / 1540 | 1168 / 657 | 19.33 / 30.99 |
| 0.29.0 [l] | 2026-12-15 | 0.5 | 266 / 251 | 0.34 | 31.6 / 33.3 | 126 / 229 | 57.9 / 22.3 | 2.09 | 38.78 / 1556 | 1171 / 623 | 19.35 / 30.81 |

Notes on rows:

- **[a]** Measured under load (8.7 and 4.5) and before the speed fixes of 0.15.0: the "worse" numbers of the 0.15.0-dev
  row (first frame, export fps, longest playback gap, memory after giving back) were real and were fixed in the next row;
  the 0.14.1 start time was inflated by the load. These two rows measure the first frame on a 200 ms grid; from the
  "0.15.0 + speed fixes" row on it is measured to 2 ms, so first-frame numbers before that row are not comparable.
- **[b]** Load 13 to 16 before the run. The 0.16-dev (3f197ea) row was cut short under heavy load (a Windows VM and
  other builds were running); its time numbers are 20 to 90 % worse because of that, only its RAM and compose numbers
  (stable under load) are usable. The other [b] rows were also started under load; a repeat in quiet conditions of the
  second one gave 2.1 s / 37.0 s (render) and 1659 MB (large project); 0.16.1 shows no sign of the load in its times.
- **[c]** Partial run (startup and render only), in quiet conditions.
- **[i]** Probe (0.44 ms) and the small project's render (2.18 s, peak 1034 MB instead of 698 MB) came out worse than
  0.25.0 in this run; a second run of only these two steps right after gave 0.36 ms, 1.99 s and 703 MB, so run-to-run
  noise, not a slowdown.
- The longest playback gap of 40.2 ms in the "0.15.0 + speed fixes" row was one gap at a cut (frame 450); it was 19.9 ms
  in the 0.15.0 release run.
- Peak RAM of the large project jumps between about 1550 MB and about 1900 MB from run to run on both 0.15.1 and 0.16.0
  (five repeats each: 1540 / 1939 / 1567 / 1558 / 1907 MB on 0.15.1 and 1547 / 1580 / 1558 / 1913 / 1570 MB on 0.16.0). It is
  noise, not a difference between versions (0.16.0: 1880 MB in the release run above, 0.17.0: 1917 MB).
- Start time of 0.16.0 was about 50 ms slower than 0.15.1 (every run: 442 to 449 ms against 390 to 394 ms); the cause was
  the layout of the inspector panel while it was built. The fix (5 runs, two rounds) brought it back to 384 to 394 ms.
  0.16.1 and 0.17.0 start in 387 to 391 ms in the separate start-only repeats.
- Reading the large project numbers: 0.14.1 needed 58.6 s and 4348 MB, from 0.15.0 on about 37 to 38 s and about
  1550 MB. With 2 threads the large project took about 57 to 59 s
  in every run measured with them.
- Export is 1.03 to 1.07 times the time of plain FFmpeg on the same file in the quiet runs.
- **[k]** Same speed as 0.27.0. The small project's render peak with all threads came out as 1045 MB (median of three
  runs); two repeats of only that step gave 713 / 715 / 1051 and 713 / 1049 / 1055 MB. This peak has two levels, about
  710 and about 1050 MB, and lands on either – 0.26.0's main run also gave 1034 MB – so it is no regression.
- **[l]** Same speed as 0.28.0. Compositing is the median of three runs right after the full one (22.92, 19.35 and 19.16 ms for
  RGBA): the full run had ended with 22.25 / 33.81 ms, as 0.19.0 once did.
- **[j]** The large project's render peak (1907 MB) is the median of 1540, 1907 and 1918 MB; 0.26.0 gave 2318, 1563 and
  1568 MB, then 1566, 1561 and 1933 MB on a repeat – with all threads this peak swings by about 350 MB from run to run,
  so it is no regression. Load 3.5 before the run (the bench build had just ended); the times show no sign of it.
- **[d]** The 0.18.0 row combines two runs of the same suite on the same machine. Start and export numbers (including first
  frame) come from the rerun on the final code (13e0e58d); probe, playback, render, memory and compose come from the main
  run on 152bf44e (load 0.3). The main run had a first frame of 200 / 275 ms, caused by the automatic thread memory model
  opening every source; a later commit (a181a09b, "estimate the sources without opening decoders") removed it. The probe
  value of 0.42 ms is noise (a repeat gave 0.32 ms).
- **[e]** 0.19.0: the comparison script flagged the project export peak (1112 MB) and compose (+13 %). Two A/B runs each
  of 0.18.1 and 0.19.0, one after the other, gave 1109 / 835 MB and 844 / 834 MB for the export peak and 19.3 / 19.5 ms
  and 18.8 / 19.0 ms for compose (RGBA 1080p) – the same in both versions, so both are noise.
- **[f]** 0.20.0: the window comes up without waiting for the splash any more – measured offscreen (no splash there), so the gain on a desktop is larger than these numbers show. With one core and 1 GB (`--cpuset-cpus=0 --memory 1g`): 388 / 390 ms. The first run had the project render at 2.8 s / 1037 MB with the container daemon busy in the background; a rerun in calm gave 1.88 s / 701 MB (the number in the table).

- **[g]** 0.21.0: no number more than 8 % worse than 0.20.0. Playback showed 57.1 instead of 60.2 fps (−5 %, under the
  15 % threshold; 0.19.0 also had 57.1) with a shorter longest gap (19 ms); the CLI render of the project with all threads
  used 704 instead of 1037 MB at its peak.
- **[h]** 0.22 to 0.24 were not measured on the server. Start time dropped by 44 % against 0.21. The large project's 1927 MB is the known run-to-run jump (see the note on 0.15.1 / 0.16.0 above): three repeats on the same build gave 1536 / 1561 / 1565 MB. The project export's peak RAM behaves the same way (about one run in four peaks at ~1110 MB instead of ~835 MB, back to 0.15); from this row on the bench reports peak RAM as the median of all runs.

## Raspberry Pi Zero 2 W

The Pi is not a target for comfortable editing; the tests show that schneidi starts, plays and renders on a computer with
415 MB of RAM. All services on the Pi were stopped during the runs. Pi timings fluctuate from hour to hour (the swap state
of the SD card changes them): the same task was 129 s at noon and 152 to 189 s in the evening.

### 0.25 development build on the Pi (main 3679a4f2, 2026-11-19)

Same Pi, files and tasks as the 0.21.0 run below (services stopped, offscreen, null audio). Because many numbers moved
a lot, 0.21.0 and main were also run alternately on the same day: only that tells version from the Pi's state of the day.

| Task | 0.21.0 (2026-11-12) | main 3679a4f2 | Alternating run, same day |
|---|---|---|---|
| Window visible, empty | 3.7 s | **1.73 s** (first start after copying 2.6 s) | 0.21.0 3.5 to 3.9 s, main 1.72 s – about twice as fast |
| Window visible, with a 720p clip | 3.8 to 3.9 s | **1.88 s** | 0.21.0 3.5 / 4.0 s, main 1.9 / 2.4 s |
| Peak RAM, empty / with a 720p clip | 108 / 222 MB | **102 / 198 to 259 MB** (median 232) | 0.21.0 219 / 229, main 216 / 230 – the same |
| Playback 720p30 original | 30.5 frames/s | **28.4 frames/s** | main 29.5 / 28.6, 0.21.0 29.8 / 30.2 |
| Playback 720p30 with a grade | 24.7 frames/s | **17.8 to 29.1** (median of 6: 26.0) | 0.21.0 17.2 to 28.1 (median of 6: 19.9) |
| Playback 1080p30 / 1080p60 original | 1.8 / 1.2 frames/s | **3.8 / 3.1 frames/s** | 0.21.0 4.0 to 4.8 on 1080p30 – the Pi was faster that day, not the version |
| Playback 1080p60 from proxies | 56.1 frames/s | **59.0 frames/s**, a steady 60 from the second second on | – |
| Jump in the timeline, original → proxies | 2.4 s → 0.05 s | **2.63 s → 0.045 s** (median of 30) | – |
| Export 5 s of 720p (x264, 4 threads) / 1080p | 55.5 s / 270.7 s, peak 206 / 255 MB | **55.8 s / 276.8 s**, peak 223 / 261 MB | – |
| Export 5 s of 720p with the own s264 | – | **74.1 s** (1.33 times x264's time), peak 286 MB | – |

With a grade the playback rate depends only on swapping, in both versions: without reading pages back from swap
28 to 29 frames/s, with 7,000 to 10,000 pages read back 17 to 19. A graded 720p run needs about 215 MB, close to what
the Pi has free next to the system, so whether a run swaps depends on the Pi's state, not on the version (in 6
alternating rounds 0.21.0 dropped 4 times, main 2 times).

### 0.21.0 on the Pi (2026-11-12)

Same Pi, files and script as above (services stopped during the runs). Window: median of 3 starts after the first
(the very first start after copying the program took 6.0 s).

| Task | 0.21.0 |
|---|---|
| Window visible, empty / with a 720p clip | 3.7 s / 3.8 to 3.9 s |
| Peak RAM, empty / with a 720p clip | 108 / 222 MB |
| Playback 720p30 original | 30.5 frames/s over 10 s (one gap of 172 ms in the first second) |
| Playback 720p30 with a grade | 24.7 frames/s (stutters in seconds 2 to 5, then steady 30) |
| Playback 1080p30 / 1080p60 original | 1.8 / 1.2 frames/s – the Pi cannot decode them in real time |
| Playback 1080p60 from proxies | 56.1 frames/s over 10 s, a steady 60 from the third second on |
| Jump in the timeline, original → proxies | 2.4 s → 0.05 s (median of 30) |
| Export 5 s of 720p (x264, 4 threads) / 1080p | 55.5 s / 270.7 s, peak 206 / 255 MB |

### Same task in two versions (A/B, 2026-11-06)

0.11.0 and 0.18 run one after the other on the same Pi, with the same files (720p30 and 1080p test clips made from the
CS2 clip), all services stopped.

| Test | 0.11.0 | 0.18 | Change |
|---|---|---|---|
| Export 5 s of 720p30, x264 | 124.5 s (1.2 frames/s), 272 MiB | 77.6 s (1.95 frames/s), 234 MiB | 1.6 times faster |
| Export 5 s of 720p30 with a grade | 220.7 s (0.65 frames/s), 260 MiB | 87.1 s (1.7 frames/s), 238 MiB | 2.5 times faster |
| Export 5 s of 1080p30 (limit 600 s) | aborted (over 600 s), 283 to 288 MiB | aborted (over 600 s, 1 run), 289 MiB | both page memory heavily |
| Playback 720p30, 10 s | 28.4 frames/s, smooth, 161 MiB | 7.3 frames/s: the picture stops after about 2.5 s, 282 MiB | **regression, known 0.18 bug on low RAM** |
| Jump in the timeline, 1080p60 original (30 jumps) | median 2.00 s (90 %: 4.4 s), 189 MiB | median 2.34 s (90 %: 5.5 s), 238 MiB | 17 % slower |
| App start, window visible (offscreen) | 9.6 s, 173 MiB | 4.0 s, 100 MiB | 2.4 times faster |
| Load a 1080p60 file (probe) | 6.65 s, 130 MiB | 2.45 s, 79 MiB | 2.7 times faster |

Why: 0.18 exports with its own picture engine instead of the MLT library (2.3 to 2.6 cores busy instead of 1.0 to 1.6), a
grade is no longer computed in MLT filters (the largest jump), and the start has no MLT initialization (5.4 to 6.0 s alone
in 0.11). 1080p with 4 threads and look-ahead 40 does not fit in 415 MB in either version; that is the case where 0.18
picks 2 threads and look-ahead 10 on its own. The playback bug: in both 0.18 runs the picture stopped after 2 to 2.5 s
while the audio watchdog reopened the null device; memory pressure is the suspected cause, a fix is open.

For reference, the earlier 0.11.0 measurement of 2026-10-25 (different, shorter material: 15 s of the CS2 clip, after
the preview conversion fix): window visible 6.5 s / 180 MiB empty and 6.6 s / 262 MiB with a 720p clip; playback 720p30
29.1 frames/s, 720p30 with a grade 28.2, 1080p30 original 4.0, 1080p60 original 1.1, 1080p60 from proxies 59.4 frames/s;
jump 2.1 s median from the original and 68 ms from the proxy; export of 5 s 720p30 82 s (1.8 frames/s, 303 MiB). These
are not comparable with the 0.18 numbers above (different clip), and the A/B re-measurement of 0.11.0 was slower.

### New on the Pi in 0.18 (development builds of 2026-11-06)

Synthetic material (test pattern, 10 s, 720p30 and 1080p30) unless noted. These are single runs.

| Task | Time | Peak RAM |
|---|---|---|
| `--version`, `probe`, `new`, `info`, `templates` | 0.6 to 1.2 s each | 51 to 66 MiB |
| `check`, 10 s 720p | 3.9 s | 68 MiB |
| `highlights`, 10 s 720p | 1.0 s | 65 MiB |
| Render 10 s 720p, Smart Render (stream copy) | 22 s | 74 MiB |
| Render 10 s 720p, re-encoded (x264 medium) | 46.6 s (6.4 frames/s) | 264 MiB |
| Fill template `short-hook` and render 12 s 1080x1920, 4 threads (before the low-memory rule) | 797 s (0.45 frames/s), paging heavily | 296 MiB |
| same, automatic threads with the low-memory rule (2 threads, shorter encoder look-ahead) | 129 s | - |
| same, `--threads 2` in the older build / without the rule: 4 threads, look-ahead 40 | 383 s / 925 s | - |
| Window shown with a 720p project (offscreen) | 3.6 s | 199 MiB |

Real CS2 clip (30 s, 1080p60, 5 audio tracks, 39 Mbit/s):

| Task | Time | Peak RAM |
|---|---|---|
| `probe` | 3.6 s | 67 MiB |
| `highlights` (2 candidates, 2 + 1 kills found) | 100 s | 121 MiB |
| `check` | 13 s | - |
| Render 15 s of it as 1080p | 392 s (3 threads, low memory) | 251 MiB |
| same, `--quality 1` | 538 s (2 threads) | - |
| Window shown with the project (offscreen) | 5.0 s | 204 MiB |
| `short --game cs2 --reframe center`, 10.8 s, 1080x1920 at 60 fps | 1494 s to 1620 s (render alone 987 s at noon, 1347 s in the evening) | about 330 MB (191 MB in RAM, 144 MB swap) |

### 4K on the Pi (2026-11-06, evening)

Clip: 3840x2160, 30 fps, H.264, 10 s; fresh settings, offscreen, no sound device, services stopped. Result: 4K on a
Pi Zero 2 W is not practical.

| Step | Result |
|---|---|
| `new` + `edit append` | 1.6 s (75 MiB) + 0.8 s |
| Playback without proxy (2 runs, 10 s) | 0.5 and 0.9 frames/s; the picture stops after 5 to 9 frames while the audio clock runs on; 289 to 291 MiB |
| Proxy creation through the app | not possible: the app with a 4K project only answered "busy" for over 7 minutes (134 to 175 MiB RAM plus 540 to 570 MiB swap, 74 to 92 % I/O wait); ended by hand after about 8 min |
| Proxy with the same ffmpeg arguments the app uses (niced) | 137 s (0.077 times real time), 274 MiB, 960x540, 6.0 MB |
| Playback with the proxy | 13.7 frames/s, choppy (gaps of 1.6 s and 3.0 s), full 30 in the last two seconds; 227 MiB |
| `check` | 10.7 s, 77 MiB |
| `render --height 1080`, default threads (limit 20 min) | aborted after 1200 s at 55 % (about 7 s per frame), 270 MiB, 300 to 400 MB swap; a 5-frame render picked 1 thread ("low memory"), 48 s |

Findings: with a 4K project open, two H.264 decoders with five frame threads each fill the 415 MB and block the app's live
interface; playback without proxy and the 720p playback bug above look alike; an aborted render leaves a `.part` file
behind. Conclusion: 4K on the Pi works only with a proxy, and the proxy only while no app is open.

The CS2 short is CPU-bound on the Pi (decoding 39 Mbit/s 1080p60 and scaling up 3.2 times, about 3 s of CPU per frame for
646 frames) and still pages memory out; the project's goal for the Pi is "runs stably", not speed on long shorts. The
low-memory rule (limits threads by available RAM) was built and measured in this series on development branches.

## Android phone (Galaxy A51, 0.21.0, 2026-11-12)

0.20.0 (runs of 2026-11-09 and repeats today) and 0.21.0 on the same phone, same clip and jobs, single runs.

| Job | 0.20.0 | 0.21.0 |
|---|---|---|
| `probe` | 0.62 s / 69 MB | 0.60 s / 69 MB |
| `render` 10 s 1080p, Smart Render | 24.1 s / 1084 MB | 22.2 s / **696 MB** |
| `render` 10 s 1080p, full re-encode | 110.1 s / 826 MB | 103.3 s / 826 MB |
| `highlights` 30 s cs2 (not cached) | – | 14.8 s / 196 MB |
| `short` 9:16, 15 s, no captions | 168.9 s / 1303 MB | 165.9 s / 1301 MB |

Smart Render needs about a third less memory. The peak of `short` jumps between about 900 MB and about 1300 MB from run
to run in both versions (0.20.0 had 903 MB on 2026-11-09 and 1303 MB today); its time is the same. The 0.20.0 row of
2026-11-09 shows `highlights` at 0.5 s because its result came from the analysis cache of an earlier run. The full
re-encode gives a file of the same size to the byte as 0.20.0.

## Android phone (Galaxy A51, 0.20.0, 2026-11-09)

0.19.0 and 0.20.0 one after the other on the same phone (battery 26 °C), same clip and jobs, single runs.

| Job | 0.19.0 | 0.20.0 |
|---|---|---|
| `probe` | 0.62 s / 69 MB | 0.62 s / 69 MB |
| `render` 10 s 1080p, Smart Render | 23.5 s / 1080 MB | 24.1 s / 1084 MB |
| `render` 10 s 1080p, full re-encode | 108.7 s / 1214 MB | 110.1 s / **826 MB** |
| `short` 9:16, 15 s, no captions | 173.8 s / 1278 MB | 171.9 s / **903 MB** |

Same speed (±2 %), about 30 % less peak memory for full renders and shorts. The output files are the same size to the byte.

## Android phone (Galaxy A51, 0.19.0, 2026-11-08)

First run on a phone: the same code as on the PC, built with the Android NDK and run in Termux (no Android app yet).
Everything runs on the CPU; the phone's hardware encoder and decoder are not used yet. Material: the 1080p60 CS2 clip
(30 s, 5 audio tracks, 133 MB). Single runs, wall time and peak RAM.

| Job | Time | Peak RAM |
|---|---|---|
| `schneidi-cli --version` | 0.21 s | 34 MB |
| `probe` | 0.62 s | 69 MB |
| `new` / `info` / `edit` | 0.2–0.5 s each | 35–69 MB |
| `render` 10 s 1080p H.264, Smart Render (80 % copied) | 21.9 s | 694 MB |
| `render` 10 s 1080p H.264, full re-encode (grade, x264) | 101.8 s | 826 MB |
| `highlights` (30 s clip) | 13.7 s | 183 MB |
| `short` 9:16, 15 s output, no captions | 186.5 s | 906 MB |

The desktop interface also runs on the phone as a quick test (Termux:X11, CPU viewer without GPU): window after 2.4–3.3 s,
190–260 MB idle, about 590 MB while playing the 1080p60 clip, playback in real time without a proxy (with occasional
stutters). A touch app of its own is planned; with the hardware encoder the full re-encode should get several times faster.

## 4K and 8K on the PC (Ryzen 5 5600X, GTX 1070, 16 GB), 2026-11-06

Synthetic material (test pattern with noise, 10 s each) plus a CS2 excerpt scaled up; every run inside a 5 GB memory
limit; the preview ran offscreen with the GPU picture engine (the real on-screen viewer was not measured). Reading a file
took under 1 ms everywhere (`probe` as a command: 0.1 to 0.3 s). The hardware decoder (NVDEC) does at most 4096 pixels
wide, so 8K is decoded by software. "2 clips" means two clips with a dissolve, a grade and a title. Run on a development
branch of 0.18 (not part of a release at the time of the measurement).

| Material | Playback without proxy (1 clip / 2 clips) | Proxy creation for 10 s | Playback with proxy | Render |
|---|---|---|---|---|
| 1080p60 H.264 | 60 / 55 fps | 2 s | 60 / 56 fps | 16.5 s, 1.0 GB (16.8 s before) |
| 4K60 H.264 | 60 / 50 fps (gap 0.5 s) | 6 s | 55 to 57 fps | to 4K: 82 s (7 frames/s), 3.6 GB; to 1080p: 18 s |
| 4K30 H.264 320 Mbit/s, HEVC 10-bit, AV1, ProRes | 28 to 30 / 17 to 30 fps (H.264, 2 clips: gaps of 1.9 s, NVDEC at 100 %) | 4 to 9 s | 29 to 55 fps | - |
| 8K30 H.264 / AV1 / ProRes | 27 to 29 fps; 2 clips: AV1 17 fps (gap 2.7 s), ProRes with dissolve above 5 GB (stopped) | 7 to 9 s | 29 to 30 fps | 8K H.264 to 1080p: above 5 GB (stopped) with 10 threads, 3.5 GB with 6 |
| 8K30 HEVC | 26 fps (gap 0.6 s) / 17 fps (gap 3.2 s) | 9 s | 29 fps | - |
| 8K60 HEVC | 1.8 to 6 fps, gaps of 4 to 5 s (software decoder: 0.8 to 1.4 fps) | 19 to 23 s | 60 fps | to 8K: above 5 GB, stopped at 40 %; to 1080p: 30 s (20 frames/s), 3.1 GB; H.265 NVENC at 8K: 12.5 frames/s |

- 8K60 HEVC: jump in the timeline 1.8 s median (max 4.2 s), scrubbing at rest 3.5 s (1080p: 0.3 s and 5 ms). Memory:
  peak 3.0 GB, 2.5 GB after idle release.
- 12K and 16K: `probe`, a clip in an 8K timeline, playback (2 to 3 fps), render to 1080p and a 16K PNG work; a timeline wider
  than 8192 is refused with a clear error.
- Result: 8K is editable with proxies (smooth everywhere; creating them takes 0.7 to 2.3 times real time); without proxies
  8K30 mostly works, 8K60 does not.
- Fixes that came out of this test: the thread model now reads the cgroup memory limit (8K inside 5 GB: 4 threads instead
  of 9) and the encoder look-ahead is shortened when 40 frames would exceed a third of the free RAM (8K with
  `--threads 2` was killed after 6 s before, finished with 4.1 GB after).

## Earlier hardware-limit tests (PC, 0.10 and 0.11, 2026-10-24 and 2026-10-25)

CPU and RAM limited with Linux cgroups and `taskset` on the Ryzen 5 5600X. Single measurements, not suite runs. The
2400G equivalents of these tables are in the [README](README.md#how-light-is-it).

| Test (0.11) | Result |
|---|---|
| Least RAM, empty project / with 1080p clip | 128 MB works, 112 MB does not / 288 MB works, 272 MB does not |
| Window visible, empty / with clip: one full core | 0.6 s / 0.5 s |
| Window visible, 10 % of one core | 6.0 s / 6.3 s |
| Window visible, 5 % of one core | 11.4 s / 15.3 s |

Playback of 12 gaming clips at 1080p60 (140 Mbit/s) with a grade on every clip, 15 s, frames/s out of 60:

| Cores | Before 0.11 (originals) | 0.11 (originals) | 0.11 (graphics-card decoding) | 0.11 (proxies) |
|---|---|---|---|---|
| 1 | 3.6 | 8.7 to 14.1 | 53.3 to 55.7 | 55.3 to 56.9 |
| 2 | 8.9 | 42.5 to 46.6 | 58.9 to 59.5 | 57.2 |
| 4 | 38 | 56.9 to 57.5 | - | - |
| 6 | 48.5 | 56.9 to 58.5 | - | - |
| 12 threads | 44.8 | 58.1 to 58.5 | - | - |

(The "before 0.11" column is from 2026-10-24; the last row means all 12 threads of the 5600X.)

Decoding and export, 0.11 against the previous media-library engine (same PC, 1080p60 at 138 Mbit/s). Decoding alone:
previous engine 274 frames/s, own decoder 333 in software and 253 on the graphics card (the latter with 1.5 instead of 25 ms
CPU per frame). NVENC export of 10 s: 190 frames/s using 6.1 cores before, 209 frames/s using 0.9 cores now.

## s264 against x264 medium (PC, 2026-11-18)

s264 is schneidi's own H.264 encoder, in 0.24 an **experimental** export format (`format s264`, never the default). This
is a first, small comparison, not a verdict: one run per point, two bit rates per clip, and the PC was shared with other
jobs (load average 11-19 on 12 threads during the run), so the **speed numbers are indicative only** - the same s264
encode ran at 35 and at 12 frames/s on similar material minutes apart. The VMAF numbers do not depend on the load.

- **Setup.** Both encoders get the same raw yuv420p 1080p frames. s264: `h264-proto` built from `s264-release` (37a39fb8),
  two-pass at the target bit rate, GOP 120, 8 threads. x264: FFmpeg 7.1.5's libx264, `-preset medium`, two-pass at the same
  `-b:v`, GOP 120, 8 threads (default tune: psy and B-frames on, what users get). Both under `taskset -c 1-5,7-11 nice 19`.
  fps = frames / wall time of both passes. VMAF `vmaf_v0.6.1` (libvmaf 3.2 via PyAV), mean over all frames.
- **Material.** CS2: a 1080p60 Counter-Strike 2 game recording (own screen capture, 2026-11-12), 600 frames. Phone: Galaxy S21 Ultra 4K30 sample
  (hand-held, much fine detail) scaled to 1080p30, 300 frames. Animation: synthetic, FFmpeg `mandelbrot` with a moving
  `testsrc2` overlay (hard edges, flat colours, fractal detail), 1080p30, 300 frames.

| Clip | Target | Encoder | Real kbit/s | File (bytes) | fps | Load | VMAF | VMAF min |
|---|---|---|---|---|---|---|---|---|
| CS2 | 6 Mbit/s | s264 | 6019 | 7,523,918 | 26.7 | 15.4 | 81.69 | 66.1 |
| CS2 | 6 Mbit/s | x264 medium | 6267 | 7,833,820 | 40.0 | 13.8 | 84.32 | 73.5 |
| CS2 | 12 Mbit/s | s264 | 12036 | 15,045,482 | 37.0 | 12.2 | 91.26 | 84.8 |
| CS2 | 12 Mbit/s | x264 medium | 12360 | 15,450,942 | 32.4 | 11.5 | 92.51 | 86.0 |
| Phone | 4 Mbit/s | s264 | 4007 | 5,009,787 | 12.2 | 13.9 | 48.80 | 42.4 |
| Phone | 4 Mbit/s | x264 medium | 3998 | 4,998,550 | 9.6 | 15.5 | 49.04 | 38.7 |
| Phone | 8 Mbit/s | s264 | 8032 | 10,040,187 | 18.8 | 16.8 | 64.62 | 56.8 |
| Phone | 8 Mbit/s | x264 medium | 7896 | 9,870,194 | 21.0 | 17.1 | 64.40 | 51.9 |
| Animation | 2 Mbit/s | s264 | 1997 | 2,496,750 | 35.1 | 16.6 | 74.30 | 66.3 |
| Animation | 2 Mbit/s | x264 medium | 1996 | 2,495,150 | 22.4 | 16.6 | 74.96 | 68.0 |
| Animation | 4 Mbit/s | s264 | 3996 | 4,995,141 | 12.2 | 18.1 | 83.17 | 76.2 |
| Animation | 4 Mbit/s | x264 medium | 4042 | 5,053,616 | 23.2 | 18.5 | 83.60 | 77.5 |

What it says, honestly:
- **Where s264 loses:** the CS2 recording - 2.6 VMAF behind at 6 Mbit/s and 1.2 at 12 Mbit/s (x264 also spent 3-4 % more
  bits there; it overshoots, s264 hits the target within 0.3 %). Its worst frames are clearly worse (min 66 vs 74 at
  6 Mbit/s). On the animation it is slightly behind (0.4-0.7 VMAF).
- **About even:** the phone clip (-0.2 / +0.2 VMAF), with better worst frames than x264.
- **Speed:** not decidable from this run; under this load the two were within the run-to-run noise of each other. Earlier
  quiet measurements had s264 a little faster than x264 medium on 1080p60 two-pass; until a clean rerun, treat it as
  "about as fast, sometimes slower".
- Not covered here: 10-bit, 4:2:2/4:4:4 and alpha (s264 writes 8-bit 4:2:0 only and refuses the rest), single-pass
  constant-quality export (the app's default quality levels), long clips, other machines.

Reproduce: the script `run.sh` (raw frames in `data/<clip>.yuv`, `h264-proto` from `cmake --build build --target
h264-proto`, VMAF through PyAV's libvmaf) is kept outside the repository with the material.

### s264 speed after the 18.11. round (quiet server)

Measured on the quiet server (Ryzen 5 2400G, 6 threads, nothing else running) before and after the speed round of
2026-11-18 (byte-wise arithmetic coder output, cheaper skip test, fewer B searches, lookahead early stop). These
numbers replace the indicative fps of the table above. Frames per second, 1080p, x264 medium on the same machine for
reference. The round changed the BD-rate by at most +0.44 % on any class.

| Material | Mode | s264 before | s264 after | x264 medium |
|---|---|---|---|---|
| CS2 game recording | two-pass 8 Mbit/s | 24.9 | 26.6 | 23.0 |
| Camera (phone) | two-pass 8 Mbit/s | 14.8 | 17.5 | 18.7 |
| Camera (phone) | crf 23 | 8.7 | 9.8 | 15.9 |
| Calm footage | two-pass 2 Mbit/s | 32.2 | 37.1 | 30.5 |
| Animation | two-pass 2 Mbit/s | 41.0 | 57.3 | 49.8 |
