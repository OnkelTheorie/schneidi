# Building schneidi

**Never built a program before?** Pick your system and follow the steps from top to bottom. You do not need to know
how to program: every gray box is one thing to copy, paste and confirm with Enter.

- [Windows, step by step](#windows-step-by-step)
- [Linux, step by step](#linux-step-by-step)
- [When something goes wrong](#when-something-goes-wrong)
- [Details for developers and packagers](#details-for-developers-and-packagers)
- [Let an AI agent build it](#let-an-ai-agent-build-it)

## Windows, step by step

There is no finished Windows download yet, so you build schneidi yourself once. You need 64-bit Windows 10 or 11,
about 10 GB of free space and some patience: the computer works alone most of the time.

**1. Install MSYS2.** It brings the tools that turn the source code into a program. Download the installer from
[msys2.org](https://www.msys2.org), run it and keep the suggested folder `C:\msys64`.

**2. Open the right window.** Open the Start menu, type `UCRT64` and start **MSYS2 UCRT64**. A window with text opens.
MSYS2 installs several windows that look alike; the line in it must say `UCRT64`, not `MSYS` or `MINGW64`.

To paste into this window, right-click and choose *Paste*, or press Shift+Insert. Ctrl+V does not work there.

**3. Update MSYS2.**

```bash
pacman -Syu
```

Answer questions with `Y` and Enter. If it asks to close the window, confirm, open **MSYS2 UCRT64** again and run the
same command once more.

**4. Install the build tools.** Copy both lines. When it asks for a selection, just press Enter (= all); then confirm
with `Y`. This downloads a lot.

```bash
pacman -S --needed git zip nasm make diffutils mingw-w64-ucrt-x86_64-{toolchain,cmake,ninja,pkgconf,qt6-base,qt6-declarative,qt6-svg,qt6-translations,ntldd,miniaudio}
pacman -S --needed mingw-w64-ucrt-x86_64-{openh264,kvazaar,svt-av1,libvpx,dav1d,opus,lame,libvpl,libx264,x265}
```

**5. Get the source code.** This puts it into the folder `C:\src\schneidi` (in this window, `C:\` is written `/c/`).

```bash
mkdir -p /c/src
cd /c/src
git clone https://github.com/OnkelTheorie/schneidi.git
cd schneidi
```

**6. Build.**

```bash
packaging/windows/build-windows.sh
```

The first time this takes about an hour (47–53 minutes measured with 4 processor cores, less with more), because
it also builds the video library FFmpeg. A lot of text runs through and
the window may seem to stand still for minutes; that is normal. It worked when you see a line like
`>> done: …/schneidi-windows-<version>.zip`. Lines starting with `!!` about the *MSVC runtime* or *Inno Setup* just
before or after it are hints about optional parts, not errors.

**7. Start schneidi.** Open the folder `C:\src\schneidi\build-win\schneidi` in the Explorer and double-click
`schneidi.exe`. To keep it somewhere else, copy that whole folder (the `.exe` alone does not run) or unpack the ZIP file
from `C:\src\schneidi\dist`.

**Updating later:** open **MSYS2 UCRT64** and run the lines below. This is much faster than the first time.

```bash
cd /c/src/schneidi
git pull
packaging/windows/build-windows.sh
```

## Linux, step by step

**You probably do not need to build.** Download the `.AppImage` from the
[latest release](https://github.com/OnkelTheorie/schneidi/releases/latest), right-click it → *Properties* → allow it to
run as a program, and double-click it. Arch Linux: [packaging/linux/arch](packaging/linux/arch/README.md).

If you want to build it anyway: these steps work on **Debian 13** and **Ubuntu 26.04** (tested on
freshly installed systems) and on newer ones. **Ubuntu 24.04 and Linux Mint 22 are too old** (schneidi needs FFmpeg 7):
take the AppImage there. Open a terminal.

**1. Install the build tools.** `sudo` asks for your password; nothing shows up while you type it.

```bash
sudo apt update
sudo apt install git build-essential cmake ninja-build pkg-config qt6-base-dev qt6-base-private-dev qt6-declarative-dev libavformat-dev libavcodec-dev libswresample-dev libswscale-dev libavutil-dev libminiaudio-dev
```

**2. Get the source code.** This creates the folder `schneidi` in your home folder.

```bash
cd ~
git clone https://github.com/OnkelTheorie/schneidi.git
cd schneidi
```

**3. Build.** This takes about 5 to 20 minutes, depending on your processor. It is done when the counter at the start of
the lines (`[120/543]`) has reached its end and no line says `error` or `FAILED`.

```bash
cmake -S . -B build -G Ninja
cmake --build build
```

**4. Start schneidi.**

```bash
./build/schneidi
```

**Starting it later:** `~/schneidi/build/schneidi`. **Updating:**

```bash
cd ~/schneidi
git pull
cmake --build build
```

## When something goes wrong

| What you see | What to do |
|---|---|
| `Please run in the MSYS2 environment UCRT64` | Wrong window: close it and open **MSYS2 UCRT64** (Windows step 2) |
| `schneidi needs FFmpeg 7 or newer` | Your Linux is too old to build it: take the AppImage |
| `missing build packages` / `command not found` | A tool is missing: run the install step again |
| `No such file or directory` for `packaging/…` or `CMakeLists.txt` | You are in the wrong folder: `cd /c/src/schneidi` (Windows) or `cd ~/schneidi` (Linux) |
| `destination path 'schneidi' already exists` | You already have the source code: just `cd schneidi` and go on |
| A download fails | Check the internet connection and run the same command again; what is done already is kept |
| `cannot stat '…schneidi.exe'` on Windows | Run the build command once more |
| The computer runs out of memory or becomes very slow | Build with fewer parts at once: put `CMAKE_BUILD_PARALLEL_LEVEL=2 ` in front of the build command |

Still stuck? [Open an issue](https://github.com/OnkelTheorie/schneidi/issues) with your system and the last 30 lines from
the window.

## Details for developers and packagers

C++20, Qt 6 Widgets, FFmpeg libraries (own picture and audio engine), CMake.

### Linux

Code clips (pictures drawn by a script) need Qt6Qml (`qt6-declarative-dev`; only the library). Without it the build works and code clips show a placeholder; `-DSCHNEIDI_CODE_CLIPS=REQUIRED` makes configure fail instead (the package scripts here do), `OFF` leaves them out.

Optional: `libavfilter-dev` (effect "FFmpeg filter": a filter chain on a clip) and `qt6-shader-baker` (effect "Shader": own GLSL effects, compiled at run time by its `qsb` program; GPL-3, so the AppImage/Windows packages do not bundle it - an installed one is found). Without them those two effects say they are not available; everything else works.

Other distributions: the same libraries (Qt 6 Widgets/Network and its private GUI headers, FFmpeg 7). Without a miniaudio package (openSUSE, Fedora) the build uses the copy in `third_party/miniaudio` (`-DSCHNEIDI_SYSTEM_MINIAUDIO=ON` insists on the system's). Notes for distribution packagers and an openSUSE spec file: [packaging/linux/opensuse](packaging/linux/opensuse).

AppImage: `packaging/linux/build-appimage.sh` → `dist/schneidi-<version>-x86_64.AppImage` with an own slim FFmpeg including x264/x265 (GPL; build packages `libx264-dev libx265-dev`); `GPL_ENCODERS=0` builds a GPL-free one instead (`…-lgpl.AppImage`: OpenH264/kvazaar, x264/x265 as an optional download in the program); bundled libraries and their licenses: [THIRD_PARTY.md](THIRD_PARTY.md)

Debian package (system Qt/FFmpeg, no bundling): `cmake -S . -B build-deb -G Ninja -DCMAKE_BUILD_TYPE=Release -DSCHNEIDI_CODE_CLIPS=REQUIRED && cmake --build build-deb && cpack --config build-deb/CPackConfig.cmake -G DEB` → `dist/schneidi_<version>_amd64.deb`
The .deb is built for Debian 13: it needs exactly its Qt 6.8.2 (the GPU viewer uses Qt's private RHI interface) and FFmpeg 7.1; on every other system use the AppImage.

Arch Linux package: `packaging/linux/arch/PKGBUILD` (`makepkg -si`, against Arch's own Qt and FFmpeg; [packaging/linux/arch](packaging/linux/arch/README.md)); each release has the built `schneidi-<version>-1-x86_64.pkg.tar.zst` (`sudo pacman -U …`), which needs a rebuild after an Arch Qt update.

### Windows

[MSYS2](https://www.msys2.org), UCRT64 environment, with the packages and commands of the [step-by-step part](#windows-step-by-step); clone into a path without spaces or non-ASCII characters.

Result: `dist/schneidi-windows-<version>.zip` (portable folder) and, if [Inno Setup 6](https://jrsoftware.org/isinfo.php) is installed (`winget install JRSoftware.InnoSetup`), `dist/schneidi-setup-<version>.exe`. Like the AppImage: the first run builds the own slim FFmpeg with x264/x265 (`packaging/windows/build-ffmpeg-lgpl.sh`, into `build-ffmpeg/prefix` or `FFMPEG_PREFIX`). `GPL_ENCODERS=0` builds without any GPL library (`build-ffmpeg-lgpl/prefix`, `…-lgpl.zip`; the installer then offers x264/x265 as an optional download).

### Tests

```bash
cmake -S . -B build-tests -G Ninja -DSCHNEIDI_TESTS=ON && cmake --build build-tests && ctest --test-dir build-tests --output-on-failure
```

## Let an AI agent build it

Do you have Claude Code, Codex or another AI agent that can run commands on your computer? Then you can hand it the
whole job. Give it this:

```text
Build schneidi on this computer from https://github.com/OnkelTheorie/schneidi and follow BUILDING.md in that repository.
Ask me before you install anything. When it is done, tell me where the program is and how I start it.
```

On Windows, you do steps 1 and 2 yourself if the agent cannot run the MSYS2 installer.
