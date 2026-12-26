#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-only
"""Renders a short video before a push and compares the time with the last pushes: slower = the push stops.

    tools/push_render.py --cli build/schneidi-cli --data <folder>   [--commit <sha>] [--accept]
    tools/push_render.py --install --data <folder>                  (as this repository's pre-push hook)

The video is a cut of eight made-up game recordings (1080p60, about 170 Mbit/s: made once in the data folder), written
with the YouTube preset - once with the encoder an export takes here (graphics card if there is one), once with a range
in software. Takes well under a minute. history.json in the data folder keeps the times of each computer, those of a
software encoder for each number of threads (a computer that gives schneidi fewer cores is no slower schneidi).

Exit code 0 = as fast as before (the times are kept), 3 = slower by more than LIMIT, also when measured again,
1 = no answer (build of another commit, render failed). --accept takes a slower time as the new measure, for a change
that is worth it. A busy computer makes both slower: then push again later.
"""
import argparse
import json
import os
import platform
import shlex
import statistics
import subprocess
import sys
import time
from pathlib import Path

LIMIT = 0.20   # slower than the median of the last KEEP times by this much
KEEP = 5
CLIPS = 8
MATERIAL = 1   # raise when the material or the renders change: times before do not compare
RENDERS = {"export": ["--preset", "youtube-1080p"],
           "software": ["--preset", "youtube-1080p", "--encoder", "software", "--to", "4s"]}


def make_material(folder):
    """Eight recordings with noise (a high bit rate like a game's instant replay) and a project that cuts them."""
    media = []
    for i in range(CLIPS):
        f = folder / f"rec{i}.mp4"
        media.append(f)
        if f.exists():
            continue
        part = folder / f"part{i}.mp4"
        subprocess.run(["ffmpeg", "-v", "error", "-y", "-f", "lavfi", "-i",
                        f"testsrc2=size=1920x1080:rate=60:duration=5,noise=alls=22:allf=t:all_seed={i + 1},hue=h={i * 40}",
                        "-f", "lavfi", "-i", f"sine=frequency={200 + 50 * i}:sample_rate=48000:duration=5",
                        "-c:v", "libx264", "-preset", "ultrafast", "-b:v", "170M", "-maxrate", "170M", "-bufsize", "170M",
                        "-g", "60", "-bf", "0", "-pix_fmt", "yuv420p", "-colorspace", "bt709", "-color_primaries", "bt709",
                        "-color_trc", "bt709", "-c:a", "aac", "-shortest", str(part)], check=True)
        part.rename(f)
    return media


def call(cli, *args):
    p = subprocess.run([str(cli), *map(str, args)], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    lines = [l for l in p.stdout.splitlines() if l.startswith("{")]
    answer = json.loads(lines[-1]) if lines else {}
    if p.returncode or not answer.get("ok"):
        sys.exit(f"push render: {args[0]} failed: {answer or p.stderr[-600:]}")
    return answer


def make_project(cli, folder, media):
    project = folder / "push.schneidi"
    project.unlink(missing_ok=True)
    call(cli, "new", project, "--width", "1920", "--height", "1080", "--fps", "60")
    # Not from a key frame on, like a real cut
    call(cli, "edit", project, "--ops",
         json.dumps([{"op": "append", "file": str(m), "in": 25, "out": 265} for m in media]))
    return project


def measure(cli, project, folder, name):
    out = folder / f"out-{name}.mp4"
    start = time.monotonic()
    answer = call(cli, "render", project, out, "--overwrite", "true", *RENDERS[name])
    seconds = time.monotonic() - start
    out.unlink(missing_ok=True)
    encoder = answer.get("encoder", "?")
    hardware = encoder.endswith(("_nvenc", "_vaapi", "_qsv", "_amf", "_videotoolbox", "_mf"))
    return seconds, encoder if hardware else f"{encoder}/{answer.get('threads', 0)} threads"


def install(data):
    git = Path(subprocess.check_output(["git", "rev-parse", "--path-format=absolute", "--git-common-dir"], text=True).strip())
    hook = git / "hooks" / "pre-push"
    if hook.exists() and "push_render.py" not in hook.read_text():
        sys.exit(f"{hook} exists already and is another hook")
    hook.write_text(f"""#!/bin/sh
# schneidi: render a video before every push (tools/push_render.py --install)
cd "$(git rev-parse --show-toplevel)" || exit 1
commits=
while read -r _ sha _ _; do
    case "$sha" in *[!0]*) ;; *) continue ;; esac   # all 0: a branch deleted
    c=$(git rev-parse --verify -q "$sha^{{commit}}") && commits="$commits $c"   # (a tag may point to something else)
done
[ -z "$commits" ] && exit 0
# Once for all of them; the build must be one of these commits
exec python3 tools/push_render.py --cli build/schneidi-cli --data {shlex.quote(str(data))} --commit $commits </dev/null
""")
    hook.chmod(0o755)
    print(f"installed: {hook}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--cli")
    ap.add_argument("--data", required=True)
    ap.add_argument("--commit", nargs="+", help="the build must be of one of these commits")
    ap.add_argument("--accept", action="store_true")
    ap.add_argument("--install", action="store_true")
    a = ap.parse_args()
    folder = Path(a.data).resolve()
    if a.install:
        return install(folder)
    if not a.cli or not Path(a.cli).exists():
        sys.exit("push render: no schneidi-cli (build it first, or --cli)")
    cli = Path(a.cli).resolve()
    version = call(cli, "help", "render").get("version", "")
    if a.commit and not any(c[:7] in version for c in a.commit):
        sys.exit(f"push render: the build is {version}, pushed is {', '.join(c[:7] for c in a.commit)}: build it first")
    folder.mkdir(parents=True, exist_ok=True)
    project = make_project(cli, folder, make_material(folder))
    store = folder / "history.json"
    history = json.loads(store.read_text()) if store.exists() else {}
    slow = False
    for name in RENDERS:
        measure(cli, project, folder, name) if name == "export" else None  # files into the cache
        seconds, encoder = measure(cli, project, folder, name)
        key = f"{platform.node()}/{MATERIAL}/{name}/{encoder}"
        times = [t["s"] for t in history.get(key, [])][-KEEP:]
        usual = statistics.median(times) if times else None
        for _ in range(2):  # slower: again, the fastest counts (something else may have run)
            if usual is None or seconds <= usual * (1 + LIMIT):
                break
            time.sleep(3)
            again, same = measure(cli, project, folder, name)
            if same == encoder:  # (with less or more memory free it may take another number of threads: another history)
                seconds = min(seconds, again)
        worse = usual is not None and seconds > usual * (1 + LIMIT)
        change = "first time" if usual is None else f"usual {usual:.1f} s, {(seconds / usual - 1) * 100:+.0f} %"
        print(f"push render {name} ({encoder}): {seconds:.1f} s ({change}){'  SLOWER' if worse else ''}")
        if worse and not a.accept:
            slow = True
            continue
        entry = {"s": round(seconds, 2), "version": version, "at": time.strftime("%Y-%m-%d %H:%M")}
        history[key] = [entry] if worse else (history.get(key, []) + [entry])[-50:]
    new = store.with_suffix(f".new{os.getpid()}")
    new.write_text(json.dumps(history, indent=1))
    new.replace(store)
    if slow:
        load = os.getloadavg()[0]
        print(f"push render: slower than before, load {load:.1f} on {os.cpu_count()} processors. Busy computer: push again "
              "later. Else find the change, or take it as the new measure with --accept.", file=sys.stderr)
        sys.exit(3)


if __name__ == "__main__":
    main()
