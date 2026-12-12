# Camera RAW & CinemaDNG Survey (schneidi 0.29, Package D)

Branch: `camera-raw` · Scope: Survey only (no product code).
All code citations refer to this worktree unless explicitly prefixed with another branch (e.g. `color-management:`, `flatpak:`).
Claims about FFmpeg/libswscale/Qt-plugin internals that could not be executed or read from headers inside this worktree are explicitly marked **[Assumption / From memory]**.

---

## 1. What Happens Today When Importing a `.dng` Photo or a CinemaDNG Folder

### 1.1 File Filters and Folder Discovery

`.dng` is currently absent from every file filter and extension list in the codebase:

- **Import dialogs (GUI)**:
  - `src/ui/MediaPool.cpp:814-818` (`MediaPool::importDialog`): lists `*.mp4 *.mov ... *.png *.jpg *.jpeg *.webp *.bmp *.srt` (neither `*.dng` nor `*.tif`/`*.tiff`), plus `Alle Dateien (*)`.
  - `src/app/MainWindowProject.cpp:370-373` (`MainWindow::openMediaAsProjectDialog`): same filter without `*.dng`.
  - `src/app/MainWindowPhone.cpp:951-953` (`MainWindow::pickWithSystem`): same without `*.dng`.
- **Media Storage (file browser)** (`src/ui/MediaStorage.cpp:93-107,187-199`):
  - `videoExt()`, `audioExt()`, and `imageExt()` (`png, jpg, jpeg, webp, bmp, tif, tiff, gif`) omit `dng`. `MediaStorage::isMediaFile()` returns `false`, so `.dng` files are excluded from folder views and folder imports.
- **Watch Folders** (`src/core/WatchFolders.cpp:16-30,37-44`): identical extension lists; `.dng` yields `Kind::Other` and is ignored.
- **Other image lists**:
  - `src/engine/DeviceMedia.cpp:207-213`: `photoExt` (`jpg, jpeg, png, webp, heic`) omits `dng`.
  - `src/core/Slideshow.cpp:155-160`: `Slideshow::isImageFile()` lists `avif, bmp, heic, heif, jfif, jpg, jpeg, jxl, png, tga, tif, tiff, webp` — no `dng`.
  - `src/engine/Exporter.cpp:979-980`: `kStills` (`png, jpg, jpeg, webp, bmp, tif, tiff, svg, heic, avif`) omits `dng`.
  - `src/engine/CheckMeasure.cpp:195-196`: identifies images via `QImageReader::supportedImageFormats()`.

#### CinemaDNG Folder Import Today

When a user drops or imports a **CinemaDNG folder** (e.g. `Shot01/A001_000001.dng`, `A001_000002.dng`, ...):

1. `MediaPool::importFiles()` (`src/ui/MediaPool.cpp:915-916`) detects `QFileInfo(path).isDir()` and calls `MediaPool::importFolder(path)` (`src/ui/MediaPool.cpp:995-1005`).
2. `importFolder()` calls `containsMedia(dir, 0)` (`src/ui/MediaPool.cpp:983-992`), which tests every file with `MediaStorage::isMediaFile()`.
3. **Pure CinemaDNG folder** (only `.dng` files): `containsMedia()` returns `false` and `importFolder()` **silently does nothing** (no bin, no error dialog).
4. **CinemaDNG folder with companion `.wav` audio** (common on Blackmagic CinemaDNG cameras): `containsMedia()` returns `true` because of the `.wav`, creates a bin named after the folder (`MediaPool.cpp:1019`), and imports **only the `.wav`** while silently ignoring all `.dng` frames.
5. **No image-sequence grouping exists anywhere in import**: Even if `.dng` were added to `imageExt()`, `importFolderInto()` (`MediaPool.cpp:1013-1023`) collects all matching files into a flat `QStringList` and passes them individually to `addFiles()`, which would attempt to import 1,000 frames as 1,000 separate 5-second still images (`MediaPool.cpp:901`).
6. **CLI `import`** (`src/cli/CommandsProject.cpp:433-442`): calls `s.media(path)` -> `MediaProbe::read()`. Passing a folder fails immediately (`MediaProbe.cpp:372`, reason `"it is a folder, not a file"` at `MediaProbe.cpp:479`). Passing an FFmpeg `image2` printf pattern (e.g. `Shot01/A001_%06d.dng`) also fails at `MediaProbe.cpp:372` (`if (!fi.isFile()) return std::nullopt;`), even though `OpenMedia::notAFile()` (`src/engine/OpenMedia.cpp:66-72`) explicitly tolerates non-existent sequence patterns.

### 1.2 Media Probe (`src/engine/MediaProbe.cpp`)

If a user picks a single `.dng` file via `Alle Dateien (*)`, drag-and-drop, or CLI `import`:

1. `MediaProbe::read()` (`src/engine/MediaProbe.cpp:368-426`) checks `fi.isFile()` (true).
2. `dng` is **not** in `stillSuffix()` (`MediaProbe.cpp:69-74`) and **not** in `forOtherProducer()` (`MediaProbe.cpp:49-57`).
3. It falls through to `OpenMedia::input()` (`MediaProbe.cpp:406`, `src/engine/OpenMedia.cpp:74-104`), which opens the file via `avformat_open_input` with `protocol_whitelist=file` and `format_whitelist` (allowing `image2` and `*_pipe` demuxers; `OpenMedia.h:7`, `OpenMedia.cpp:31-54`).
4. FFmpeg selects `image2` or `tiff_pipe` for the `.dng` (TIFF magic `II*\0` / `MM\0*`).
5. `MediaProbe.cpp:415` matches `pictureDemuxer(fmt->iformat)` (`name == "image2" || name.endsWith("_pipe")`, `MediaProbe.cpp:77-81`).
6. **Hard hand-off to Qt**: `MediaProbe.cpp:417-418` executes:
   ```cpp
   QImageReader reader(path);
   if (!reader.canRead() || !decodableStill(reader)) return std::nullopt;
   ```
   A `.dng` is accepted **only if `QImageReader` claims it can read it** and `decodableStill()` (`MediaProbe.cpp:146-152`, pixel cap `(w+128)*(h+128) < INT_MAX/8` ≈ 268 MP) passes.
7. **Misleading failure diagnostic**: When `read()` returns `nullopt`, `ProbeCache::probe()` (`src/engine/ProbeCache.cpp:30`) calls `MediaProbe::whyUnreadable()` (`MediaProbe.cpp:475-532`). Because `dng` is not in `stillSuffix()`, `why()` skips lines 491–499, opens the file with FFmpeg (`line 502`), runs `avformat_find_stream_info`, finds the `tiff` video stream + decoder, and falls through to line 530 (`fmt->duration == AV_NOPTS_VALUE || fmt->duration <= 0`), reporting the misleading message:
   > `"its length is unknown (a damaged or unfinished file)"`
8. `MediaProbe::pictureFormat()` (`MediaProbe.cpp:737-788`) similarly misses `stillSuffix("dng")` and falls through to FFmpeg (`lines 750-787`), which reports whatever dimensions FFmpeg's `tiff` decoder returns (and ignores EXIF orientation because it only checks `rotate` / `AV_PKT_DATA_DISPLAYMATRIX`, `lines 769-781`).

### 1.3 Image Loading: Qt Image Plugins vs. FFmpeg

- **Shipped Linux AppImage**: `packaging/linux/prune-appdir.py:13` strips all Qt `imageformats` plugins except `{"libqgif.so", "libqico.so", "libqjpeg.so", "libqsvg.so"}` (leaving only those + QtGui built-ins PNG/BMP/PPM/XBM/XPM). `libqtiff.so` and KDE `kimageformats` (including any RAW plugin) are explicitly removed (`prune-appdir.py:3-5,53`). Result: `QImageReader::canRead()` is **`false`** -> `.dng` is rejected at import.
- **Minimal Linux / CI / Windows without Qt TIFF plugin**: `tests/test_export_formats.cpp:390` and `tests/test_media_unreadable.cpp:138-140` confirm Qt does not ship TIFF support without the optional `qt6-image-formats-plugins` package. Result: `.dng` is rejected at import.
- **Linux desktop with `qt6-image-formats-plugins` (`libqtiff.so`) installed** **[Assumption / From memory]**:
  - `libqtiff` uses `libtiff` (`TIFFReadRGBAImageOriented`) on **IFD0 only**.
  - On a typical camera DNG where **IFD0 is a tiny RGB preview thumbnail** (`NewSubfileType=1`, e.g. 160×120 or 256×192) and **SubIFD0 holds the full-res CFA RAW** (`NewSubfileType=0`, `PhotometricInterpretation=32803`), `QImageReader` silently loads the tiny IFD0 thumbnail as a blurry 8-bit still!
  - On a flat DNG where **IFD0 itself is CFA** (`PhotometricInterpretation=32803`), `libtiff`'s RGBA interface rejects `PHOTOMETRIC_CFA`: `canRead()` may pass on the TIFF header magic (accepting the import!), while `QImageReader::read()` fails later (producing a black frame or fallback to FFmpeg).
- **Qt allocation limit**: `Engine::initHeadless()` (`src/engine/Engine.cpp:314-317`) raises `QImageReader::allocationLimit()` to 1024 MB so large stills do not fail Qt's default 256 MB cap.

### 1.4 Thumbnails

| Path | Code | Behavior for `.dng` today |
|---|---|---|
| Media Storage browser | `src/ui/MediaStorage.cpp:1131-1157` + `src/engine/StorageThumbCache.cpp` | Hidden (`isMediaFile()` false). If listed as non-image, would call `Video::thumbnailAt(path, 1.0, kThumb)` (`src/engine/video/Thumbnails.cpp:123-182`) -> FFmpeg `sws_scale(..., AV_PIX_FMT_RGB32, SWS_BICUBIC)` with no RAW development and no EXIF rotation. |
| Media Pool tile | `src/ui/MediaPool.cpp:1349,2349` -> `Engine::thumbnail()` (`src/engine/Engine.cpp:436-455`) -> `Picture::MediaStills` (`src/engine/picture/MediaStills.cpp:26-52`) | Uses `Picture::Renderer` (same decode path as preview/export; see §1.5). |
| Timeline filmstrip | `src/engine/MediaCache.cpp:270-298,400-547` | First runs `Video::keyFramesAt` / `Video::keyFrames` (`src/engine/video/Thumbnails.cpp`, FFmpeg + `sws_scale`); only on failure (`ki.failed`) falls back to `thumbLoop()` -> `Picture::MediaStills` -> `Picture::Renderer`. |
| Hover scrub | `src/engine/ScrubFrames.cpp:28-57` | Opens via `Video::Reader`, converts via raw `sws_scale(..., AV_PIX_FMT_RGB32, SWS_BILINEAR)`. |

### 1.5 Picture Engine Decoder (`Picture::Renderer`, `Video::Reader`, `Video::toRgba`, GPU)

In `Picture::Renderer::Impl::source()` (`src/engine/picture/Renderer.cpp:562-617`):

1. **Still branch (`Renderer.cpp:562-582`)**:
   - Calls `looksLikeStill(file)` (`Renderer.cpp:363-370`), which tests `!QImageReader::imageFormat(path).isEmpty() && fmt != "gif"`.
   - If Qt claims TIFF support, `Renderer` loads via `QImageReader` (capped at `4 * projectW * projectH` pixels, `lines 568-574`) and converts to 8-bit `RGBA8888`. For a DNG with an IFD0 thumbnail, this renders the thumbnail; for a flat CFA DNG, `reader.read()` returns null and falls through to step 2.
2. **Video branch (`Renderer.cpp:583-617`)**:
   - Opens `Video::Reader::open(file, ro)` (`src/engine/video/Reader.cpp:1747-1898`).
   - `Video::Reader` opens the file with `OpenMedia::input()`, runs `avformat_find_stream_info()`, selects the `tiff` decoder (`AV_CODEC_ID_TIFF`).
   - For a single `.dng`, `d.fmt->duration` is `AV_NOPTS_VALUE` (`in.duration = -1`, `Reader.cpp:1884`), so `v->length` stays `0` (`Renderer.cpp:608-609`).
   - **GPU path** (`Renderer.cpp:2919`, `src/engine/picture/gpu/Gpu.cpp:1159-1169`): `Gpu::canUpload()` rejects formats with `AV_PIX_FMT_FLAG_RGB` or `nb_components != 3`. In FFmpeg, Bayer formats carry `AV_PIX_FMT_FLAG_RGB` **[Assumption / From memory]**, so `canUpload()` returns `false` and rendering falls back to CPU (`Video::toRgba`).
   - **CPU conversion** (`src/engine/video/Convert.cpp:167-234,317-376`): `Video::toRgba()` hands the `AVFrame` (`AV_PIX_FMT_BAYER_*16LE`) straight to `sws_getCachedContext(..., AV_PIX_FMT_RGBA, ...)`. No black/white subtraction, no white balance, no camera matrix, no exposure/tone curve/gamma — output (if `swscale` accepts the conversion) is severely dark, green-tinted, and 8-bit-truncated.
   - **CinemaDNG pattern incompatibilities**: Even if passed an `image2` printf pattern (`dir/frame_%06d.dng`), `Reader::open()` sets `d.openSize = -1` (`Reader.cpp:1758`), and `Impl::fileGone()` (`Reader.cpp:692-696`) tests `!QFileInfo(path).exists()` — which is always `true` for a pattern string, falsely flagging the source as lost on any read error. Likewise `FileStamp::read()` (`src/engine/FileStamp.cpp:52-57`), `MediaProbe::read()` (`MediaProbe.cpp:372`), `ProjectRefs` (`src/core/ProjectRefs.h`), and `ProxyManager` assume `mediaPath` is a single existing regular file.

### 1.6 EXIF Orientation

- **Qt still path**: `setAutoTransform(true)` is enabled in all five still-loading call sites:
  - `src/engine/MediaProbe.cpp:744-747` (`readPictureFormat`, transposes `size` on `TransformationRotate90`)
  - `src/engine/picture/Renderer.cpp:564-573` (transposes `size` and `scaledSize`)
  - `src/ui/MediaStorage.cpp:1141`
  - `src/engine/BarDetect.cpp:322`
  - `src/engine/DeviceMedia.cpp:230`
  - `src/engine/Engine.cpp:414-416` (`pictureAspect`, checks `transformation() & TransformationRotate90`)
- **FFmpeg video path**:
  - Reads rotation **only** from stream metadata `"rotate"` or stream-level `AV_PKT_DATA_DISPLAYMATRIX` (`src/engine/video/Reader.cpp:195-215`, `src/engine/MediaProbe.cpp:769-781`, `src/engine/video/Thumbnails.cpp:106-108`).
  - Does **not** read TIFF/EXIF tag `0x0112` (Orientation) or per-frame `AV_FRAME_DATA_DISPLAYMATRIX`.
  - **Hazard for Bayer frames**: `Video::Reader`'s `turned()` (`src/engine/video/Reader.cpp:244-413`) rotates raw plane samples by quarter turns without remapping Bayer CFA phase (rotating RGGB by 90° CW turns it into GBRG, 180° turns it into BGGR, 270° turns it into GRBG). Orientation transforms on RAW frames **must** be applied **after** demosaicing (or explicitly remap the CFA phase and mirror flags for EXIF orientations 2, 4, 5, 7 as well as rotations 3, 6, 8).
- **Existing hand-written TIFF reader in repo**: `src/core/Slideshow.cpp:31-123` already implements a compact, dependency-free `struct Tiff` parser (`II`/`MM`, IFD0, ExifIFD `0x8769`, `DateTimeOriginal` `0x9003`, `DateTimeDigitized` `0x9004`, `DateTime` `0x0132`). It does not yet parse `Orientation` (`0x0112`), `SubIFDs` (`0x014A`), or DNG tags, and `Slideshow::isImageFile()` excludes `.dng`.

---

## 2. FFmpeg's DNG Decoder (`libavcodec/tiff.c` + Lossless JPEG) and `libswscale`

### What Was Verified in This Repository vs. Memory

- **Verified from repository files**:
  - Bundled FFmpeg version is **7.1.5** (`packaging/linux/build-ffmpeg-lgpl.sh:25`, `THIRD_PARTY.md:27`).
  - Enabled components include `decoder tiff`, `decoder mjpeg`, `decoder jpeg2000`, `decoder jpegls`, `demuxer image2`, `demuxer image2pipe`, `demuxer image_*_pipe`, and `--enable-zlib --enable-bzlib --enable-lzma` (`packaging/ffmpeg-components.txt:82,113-114,117,301-303`, `packaging/linux/build-ffmpeg-lgpl.sh:101`).
- **Not verified in this run (no access to `/usr/include` or `ffmpeg` binary in this headless survey)**:
  - All `libavcodec/tiff.c` and `libswscale` implementation details below are **[Assumption / From memory of FFmpeg 7.1]** and must be verified with a tiny CTest harness in Step 1 of implementation before writing production code.

### 2.1 `libavcodec/tiff.c` Capabilities & Gaps **[Assumption / From memory of FFmpeg 7.1]**

| Feature | Status in FFmpeg 7.1 `tiff.c` | Notes / Caveats |
|---|---|---|
| **DNG SubIFD selection** | Supported | Recognizes `TIFF_DNG_VERSION` (`0xC612`) and follows `SubIFDs` (`0x014A`) to decode the full-res RAW image rather than the IFD0 preview. Edge cases with multiple SubIFDs (preview + full-res + enhanced) should be verified in Step 1. |
| **Uncompressed DNG** (`Compression=1`) | Supported | 8-, 10-, 12-, 14-, 16-bit integer CFA (packed bitstreams unpacked to 16-bit). |
| **Lossless JPEG DNG** (`Compression=7`, SOF3 / ITU-T T.81) | Supported (via `mjpeg` decoder) | Used by CinemaDNG (Blackmagic, DJI, Sigma), Leica, Adobe DNG Converter, many phones. `dng_decode_jpeg` invokes FFmpeg's lossless MJPEG decoder (including 2-component horizontal-pair packing). Some cameras' unusual predictor/restart-interval combinations have historically triggered bugs in `tiff.c` — must test with real samples. |
| **Deflate / Adobe-Deflate** (`Compression=8 / 32946`) | Supported (via `zlib`) | Works for integer strips/tiles (`zlib` is enabled in `build-ffmpeg-lgpl.sh:101`). |
| **Lossy DNG (DCT JPEG)** | Partial / Fragile | Lossy DNG uses `PhotometricInterpretation=34892` (LinearRaw) or YCbCr with baseline JPEG (`Compression=7`, SOF0). `tiff.c` support for lossy LinearRaw DNG is incomplete and outputs RGB/YUV rather than Bayer. |
| **Lossy / Lossless DNG 1.6/1.7 (JPEG XL, `Compression=52546`)** | **Not supported** | `tiff.c` does not decode JPEG XL tiles, and `libjxl` is not enabled in `build-ffmpeg-lgpl.sh`. |
| **Bit depths** | 8 / 10 / 12 / 14 / 16-bit integer | Floating-point DNG (`SampleFormat=3`, 16f/32f HDR DNGs) is **not** supported as Bayer float (FFmpeg has no `BAYER_*F32` pixel format). **Critical check for Step 1**: `tiff.c`'s `dng_blit` scales/shifts samples (e.g. `<< (16 - bpp)` or rescaling by `WhiteLevel`) depending on code path — we must verify the exact integer range FFmpeg 7.1 emits for 12/14/16-bit DNGs so we never double-shift or double-subtract `BlackLevel`. |
| **CFA patterns** | 2×2 RGB Bayer only | Maps `CFAPattern` (`0x828E`) with `CFARepeatPatternDim=2×2` (`0x828D`) to `AV_PIX_FMT_BAYER_{BGGR,RGGB,GBRG,GRBG}{8,16LE,16BE}`. Non-2×2 CFAs (Fuji X-Trans 6×6, Quad-Bayer 4×4, CYGM/RGBE) are **not** supported. |
| **Strips & Tiles** | Both supported | Both stripped (`0x0111`/`0x0117`) and tiled (`0x0142`–`0x0145`) uncompressed and lossless-JPEG DNGs are decoded (`dng_decode_tiles`). |
| **LinearizationTable (`0xC618`)** | Supported | Applied in `tiff.c` during `dng_blit` when present (e.g. Nikon/Sony/Blackmagic 12-bit non-linear curves). |
| **BlackLevel (`0xC61A`) / WhiteLevel (`0xC61D`)** | Partial / Inconsistent | `tiff.c` parses `WhiteLevel` (used to scale/normalize raw samples in `dng_blit` in FFmpeg 4.2+); per-CFA-channel `BlackLevel` (`BlackLevelRepeatDim`), `BlackLevelDeltaH/V`, and `ActiveArea` (`0xC68D`) / `DefaultCropOrigin/Size` (`0xC61F`/`0xC620`) are generally **not** applied cleanly or ignored. **Must verify exact FFmpeg 7.1 behavior in Step 1** — if `tiff.c` pre-scales by `WhiteLevel`, `RawDevelop` must account for it (or for uncompressed DNG, optionally read raw samples directly). |
| **Color tags (`AsShotNeutral`, `ColorMatrix1/2`, `ForwardMatrix1/2`, `CalibrationIlluminant1/2`, `BaselineExposure`, `AnalogBalance`)** | **Do NOT reach caller** | `libavcodec/tiff.c` does **not** emit DNG color calibration tags as `AVFrameSideData` or `AVFrame::metadata` (only basic EXIF/TIFF text tags like `make`, `model`, `software`, `creation_time` appear in `AVFrame::metadata`). |
| **Orientation (`0x0112`)** | Unreliable for Bayer | `tiff.c` parses `TIFF_ORIENTATION`, but either does not emit `AV_FRAME_DATA_DISPLAYMATRIX` for Bayer or applies flips that can invalidate Bayer phase — and `Video::Reader` (`src/engine/video/Reader.cpp:195-215`) currently only reads stream-level `AV_PKT_DATA_DISPLAYMATRIX`, not frame-level side data. Must verify in Step 1. |

**Key takeaway**: FFmpeg's `tiff` decoder is valuable as the **compressed-bitstream unpacker** (giving us lossless JPEG SOF3, Deflate, tiles, and `LinearizationTable` for free with zero new dependencies), **not** as a metadata provider or color pipeline. A tiny ~200-LOC `DngMeta` TIFF/IFD parser in schneidi is required to read all DNG color, crop, black/white, orientation, and CinemaDNG framerate/timecode tags reliably.

### 2.2 `libswscale` Bayer16 Demosaicing **[Assumption / From memory of FFmpeg 7.1]**

- **Capability**: `libswscale` (`bayer_template.c`) can convert `AV_PIX_FMT_BAYER_{BGGR,RGGB,GBRG,GRBG}{8,16LE,16BE}` to `RGB24` and `YV12`/`YUV420P` (and via `RGB24` intermediate to `RGBA`).
- **Bit-depth loss**: `swscale`'s Bayer converter historically **truncates 16-bit Bayer inputs to 8 bits** (`bayer_to_rgb24_wrapper` shifts down `>> 8` into an 8-bit `RGB24` intermediate) even when converting to `RGBA64`!
- **Demosaic quality**: Simple 2×2 / 3×3 **bilinear interpolation** only — heavy zippering on edges, strong false-color moiré on fine patterns.
- **No RAW development**: No black/white level normalization, no white balance, no camera color matrix, no exposure, no tone curve / BT.1886 gamma. Linear camera data pushed straight through `swscale` comes out very dark (18% linear grey ≈ code 46 instead of ~101–118) with a strong green cast.
- **Verdict**: Unusable for camera RAW development (and even for thumbnails, since dark green raw thumbnails look broken to users).

---

## 3. Slim Bundled FFmpeg Build (`packaging/` and `tools/`)

Verified directly in the repository:

- **`packaging/ffmpeg-components.txt`**:
  - **Line 117**: `decoder tiff` -> **Enabled** (DNG uses FFmpeg's `tiff` decoder; there is no separate `dng` decoder in FFmpeg).
  - **Line 82**: `decoder mjpeg` -> **Enabled** (needed for Lossless JPEG SOF3 inside DNG/CinemaDNG).
  - **Lines 113–114**: `decoder jpeg2000`, `decoder jpegls` -> **Enabled**.
  - **Line 220**: `encoder tiff` -> **Enabled**.
  - **Lines 301–303**: `demuxer image2`, `demuxer image2pipe`, `demuxer image_*_pipe` -> **Enabled**.
- **`packaging/linux/build-ffmpeg-lgpl.sh`**:
  - **Line 25**: Pins `FFMPEG_VERSION="7.1.5"`.
  - **Line 101**: `--enable-zlib --enable-bzlib --enable-lzma` -> **Enabled** (required for Deflate/Adobe-Deflate compressed TIFF/DNG).
  - **Lines 116–128**: Configures with `--disable-everything` and enables every component from `packaging/ffmpeg-components.txt` (validating each name against `./configure --list-<type>s`).
  - **License**: `tiff`, `mjpeg`, `image2`, and `zlib` are all LGPL-2.1+ / Zlib, so they are enabled in **both** `GPL_ENCODERS=1` (GitHub downloads) and `GPL_ENCODERS=0` (`SCHNEIDI_NO_GPL`, LGPL-only packages).
- **All bundled packaging targets share this exact slim FFmpeg**:
  - Linux AppImage: `packaging/linux/build-appimage.sh:50`
  - Windows ZIP/Installer (MSYS2 UCRT64): `packaging/windows/build-ffmpeg-lgpl.sh:33` (`exec build-ffmpeg-lgpl.sh`)
  - Docker server image: `packaging/docker/Dockerfile:22-24`
  - Flatpak: `flatpak:packaging/flatpak/io.github.OnkelTheorie.schneidi.yml:5-6,133-140`
- **`tools/ffmpeg-import-check.sh`**:
  - Tests `still.tiff` and `still_16.tiff` (`lines 171-172`) plus PNG/JPEG sequences (`lines 190-191`), but **does not yet test any `.dng` still or `.dng` sequence**. Adding a synthetic `.dng` check there will guard against regressions when editing `ffmpeg-components.txt`.

**Answer to Q3**: **Yes** — the slim bundled FFmpeg already enables `decoder tiff`, `decoder mjpeg`, `demuxer image2`, `demuxer image_*_pipe`, and `zlib` in all builds (both GPL and LGPL-only). No changes to `packaging/ffmpeg-components.txt` are needed for basic uncompressed/lossless-JPEG/Deflate DNG decoding.

---

## 4. Proposal: Own Developer (`src/engine/RawDevelop.*`) vs. LibRaw

### 4.1 Proposed Own Pipeline (`src/engine/DngMeta.*` + `src/engine/RawDevelop.*`)

Split RAW handling cleanly into two layers so an optional future vendor-RAW decoder (e.g. LibRaw for `.CR3`/`.ARW`/`.NEF`) can plug into the exact same color pipeline:

1. **Front-end (`DngMeta` + pixel decode)**:
   - `src/engine/DngMeta.h/.cpp` (~200–250 LOC, zero external dependencies, following the bounds-checked style of `src/core/Slideshow.cpp:32-93`):
     - Parses little-endian (`II`) and big-endian (`MM`) TIFF headers, IFD0, `SubIFDs` (`0x014A`, choosing the `NewSubfileType == 0` full-res CFA IFD), and `ExifIFD` (`0x8769`).
     - Reads: `dngVersion`, `width`, `height`, `bitsPerSample`, `compression`, `photometric`, `cfaPattern` (`0x828E`, 2×2), `blackLevel[4]` (scalar or `BlackLevelRepeatDim` 2×2), `whiteLevel[4]`, `asShotNeutral[3]` (or `asShotWhiteXY`), `analogBalance[3]`, `colorMatrix1/2`, `calibrationIlluminant1/2`, `forwardMatrix1/2`, `baselineExposure`, `orientation` (`0x0112`, EXIF 1..8), `activeArea` (`0xC68D`), `defaultCropOrigin/Size` (`0xC61F`/`0xC620`), and CinemaDNG `frameRate` (`0xC764`) + `timeCode` (`0xC763`).
   - Pixel decoding:
     - Uncompressed (`Compression=1`, stripped, 16-bit or packed 10/12/14-bit): can be read either via FFmpeg `tiff` decoder or directly (reading uncompressed strips directly guarantees exact untouched sensor DN values with zero ambiguity about FFmpeg's `WhiteLevel` pre-scaling, and avoids `AVFormatContext` open overhead for CinemaDNG frames!).
     - Lossless JPEG (`Compression=7`, SOF3), Deflate (`Compression=8/32946`), tiled DNGs, and `LinearizationTable` (`0xC618`): decoded via FFmpeg's `avcodec` `tiff` decoder (feeding raw file bytes directly as an `AVPacket` to `AVCodecContext` — no `avformat_open_input` needed per CinemaDNG frame!), accounting for any `WhiteLevel` normalization `tiff.c` performs (verified in Step 1).
     - **Important**: Apply `ActiveArea` / `DefaultCropOrigin` / `DefaultCropSize` while keeping CFA parity (or crop after demosaic) so optical-black borders never show up as black frames.

2. **Development stages (`src/engine/RawDevelop.h/.cpp`)**:

   Each stage operates in `float` (single-precision, parallelized over row bands with `Compose::forRows` from `src/engine/video/Compose.h`, matching `HdrTone.cpp:215` and `color-management:src/engine/ColorTransform.cpp:392`):

   1. **Black / White Level Normalization** (per CFA phase `p ∈ {0,1,2,3}`):
      $$s(x, y) = \operatorname{clamp}\!\left(\frac{\text{raw}(x, y) - B_p}{W_p - B_p},\; 0.0,\; 1.0\right)$$
      *(Clamp lower bound at `0.0`; upper bound at `1.0` marks sensor clip before WB, or optionally preserve unclipped values for linear highlight handling.)*
   2. **White Balance (before demosaic, in camera space)**:
      - Given `AsShotNeutral = (n_R, n_G, n_B)` (modified by optional user Temperature/Tint override in Step 5):
      - Apply channel gains $g_c = n_{\text{ref}} / n_c$ (with $n_{\text{ref}} = n_G$, so $g_G = 1$, $g_R = n_G/n_R$, $g_B = n_G/n_B$) directly on the mosaic samples: $s_{\text{wb}}(x, y) = s(x, y) \cdot g_{c(x,y)}$.
      - Applying WB *before* demosaic makes neutral areas flat across all three channels ($R \approx G \approx B$), which is essential for gradient-corrected (MHC) and edge-aware demosaic filters that rely on smooth color differences $R - G$ and $B - G$.
   3. **Demosaic**:
      - Converts the WB-balanced 1-channel mosaic `float[W × H]` to 3-channel linear camera RGB (see §4.2 for method comparison and half-res preview fast path).
   4. **Camera RGB → Linear Rec.709 (DNG Color Matrix + Bradford D50→D65)**:
      - Per DNG 1.4/1.6 Ch. 6:
        - Single illuminant: $\mathbf{M}_{\text{XYZ}\to\text{cam}} = \mathbf{AB} \cdot \mathbf{CC}_1 \cdot \mathbf{CM}_1$ (where $\mathbf{AB}, \mathbf{CC}_1 = \mathbf{I}$ when absent).
        - Dual illuminant (`ColorMatrix1` + `ColorMatrix2` with `CalibrationIlluminant1/2`): iteratively solve the white-point xy chromaticity from `AsShotNeutral`, estimate CCT $T$, and interpolate $\mathbf{CM}(T)$ linearly in inverse temperature $1/T$.
        - With `ForwardMatrix` available: $\mathbf{M}_{\text{cam}\to\text{D50}} = \mathbf{FM} \cdot \operatorname{diag}(g_R, g_G, g_B)$ (directly maps WB-balanced camera RGB to CIE XYZ D50).
        - Without `ForwardMatrix`: invert $\mathbf{M}_{\text{cam}\to\text{XYZ}} = \mathbf{M}_{\text{XYZ}\to\text{cam}}^{-1}$, compute scene white $\mathbf{XYZ}_w = \mathbf{M}_{\text{cam}\to\text{XYZ}} \cdot \mathbf{n}$, apply Bradford chromatic adaptation $\mathbf{M}_{\text{adapt}}(\mathbf{XYZ}_w \to \mathbf{XYZ}_{\text{D50}})$, then convert D50 → D65 (Bradford) → linear Rec.709:
          $$\mathbf{M}_{\text{XYZ,D50}\to\text{Rec709}} = \begin{pmatrix} 3.1338561 & -1.6168667 & -0.4906146 \\ -0.9787684 & 1.9161415 & 0.0334540 \\ 0.0719453 & -0.2289914 & 1.4052427 \end{pmatrix}$$
        - Undo the pre-demosaic gain factor inside the combined 3×3 matrix:
          $$\mathbf{M}_{\text{wb}\to 709} = \alpha \cdot \mathbf{M}_{\text{XYZ,D50}\to\text{Rec709}} \cdot \mathbf{M}_{\text{adapt}} \cdot \mathbf{M}_{\text{cam}\to\text{XYZ}} \cdot \operatorname{diag}(n_R/n_{\text{ref}},\, n_G/n_{\text{ref}},\, n_B/n_{\text{ref}})$$
          where scalar $\alpha$ normalizes white so $\mathbf{M}_{\text{wb}\to 709} \cdot (1,1,1)^T = (1,1,1)^T$ (ensuring exact neutral preservation and making `raw_norm = (n_R, n_G, n_B)` map to linear `(1, 1, 1)`).
        - Fallback when a DNG lacks `ColorMatrix1`: identity matrix (or generic sRGB/Rec.709 camera matrix) with a warning in metadata.
   5. **Exposure**:
      - $\text{rgb}_{\text{lin}} \leftarrow \text{rgb}_{\text{lin}} \cdot 2^{\text{BaselineExposure} + \text{userExposureEv}}$.
      - Folding this scalar into $\mathbf{M}_{\text{wb}\to 709}$ costs zero extra multiplications per pixel!
   6. **Shoulder Tone Map, Gamut Desaturation & BT.1886 Encode (shared with `HdrTone` / `ColorTransform`)**:
      - Reuse the exact shared primitives already factored out in `color-management:src/engine/HdrTone.h:44-129` and used by `color-management:src/engine/ColorTransform.cpp:148-160,357-359`:
        - `HdrTone::toneMapRec709(rgb)`: scales by `kGain = 0.6`, linear up to `kKnee = 0.45`, luminance-preserving rational shoulder up to `kPeakRel = (1000/203) * 0.6 ≈ 2.9557` (~+2.3 stops headroom above 1.0 reference white), then `HdrTone::desaturateToGamut(rgb, mapped)` to pull out-of-gamut colors toward their luminance without hue shift.
        - `HdrTone::lookupRoot(HdrTone::encodeBt1886Table(), rgb[i])`: 4096-entry sqrt-indexed LUT for BT.1886 inverse (`pow(x, 1/2.4)`), zero per-pixel `pow()` calls, outputting 8-bit `RGBA8888` (`A = 255`).
      - **Consistency check**: Linear `0.18` (18% mid-grey) -> `0.108` (< knee) -> BT.1886 code `0.396` (~101/255), matching `ColorTransform`'s camera log curves (Apple Log, S-Log3, V-Log, LogC3) identically. Linear `1.0` -> shoulder `0.574` -> code `0.793` (~202/255), preserving smooth highlight roll-off instead of hard clipping.
      - *(Note: On `camera-raw` before `color-management` merges, `HdrTone.h` only exposes `toSdr` / `toSdrRgba64` / `toSdrRgba8` (`src/engine/HdrTone.h:42-53`); exposing `toneMapRec709` + `encodeBt1886Table` identically to `color-management:src/engine/HdrTone.h` avoids merge conflicts and guarantees bit-identical curves.)*
   7. **EXIF Orientation (post-demosaic)**:
      - Apply TIFF Orientation (`1..8`: rotations + mirrors) to the developed RGBA (or 3-channel) buffer so CFA phase is never corrupted.

### 4.2 Demosaicing Method Comparison (24 MP = 6000 × 4000)

*Runtime figures below are **[Assumption / Estimated]** for a modern 6–8 core x86-64 desktop CPU (e.g. Ryzen 5 5600X) with `-O3` auto-vectorization and `Compose::forRows` row-band multithreading; must be benchmarked on real 24 MP inputs in Step 2.*

| Method | Code Effort | Visual Quality | Est. Speed (24 MP, 1T / 8T) | Best Role in schneidi |
|---|---|---|---|---|
| **Half-res 2×2 superpixel** (bonus fast path) | ~40 LOC | Zero zippering/moiré; outputs 3000×2000 (still >1080p!) | ~8 ms / ~2–3 ms | **Thumbnails, MediaStorage, hover scrub, ≤1080p preview** (when target size ≤ `W/2 × H/2`) |
| **Bilinear (3×3)** | ~70 LOC | Low: strong zippering on high-contrast edges, pronounced false-color moiré, soft detail | ~25–35 ms / ~5–10 ms | Reference baseline only (superseded by Half-res for preview and MHC for full-res) |
| **Malvar-He-Cutler (5×5 linear gradient-corrected, 2004)** | ~140 LOC | Good–Very Good: +4–6 dB PSNR over bilinear, crisp detail, no switching/maze artifacts, deterministic; mild residual zippering on 1-px high-contrast edges | ~50–80 ms / ~12–20 ms | **Default full-res developer (initial implementation & interactive full-res preview)** |
| **Edge-aware: Soft-blended Hamilton-Adams (2-pass directional)** *(alt: RCD)* | ~280–350 LOC *(RCD: ~450 LOC)* | High: suppresses H/V zippering and color aliasing (+2–4 dB over MHC on sharp edges); soft blending avoids hard-switch maze artifacts on noisy ISO | ~130–200 ms / ~25–45 ms *(RCD: ~40–70 ms)* | **High-quality / Export mode** (optional follow-up in Step 6, or selectable per render mode) |

**Pipeline synergy**: For 24 MP stills (6000×4000) and 4K/6K CinemaDNG in a 1080p preview, **Half-res 2×2 superpixel** already exceeds preview resolution, eliminates demosaicing artifacts completely, and cuts memory/CPU by ~4×. For full-res stills (zoom/crop > 100%) and 4K+ export, **Malvar-He-Cutler** gives an immediate, fast, compact (~140 LOC) high-quality result, with **Hamilton-Adams (or RCD)** as a clean drop-in upgrade for Export quality.

### 4.3 LibRaw vs. Own `RawDevelop.*`

| Dimension | Own `DngMeta` + `RawDevelop` + FFmpeg `tiff` | LibRaw (base library, no GPL demosaic packs) |
|---|---|---|
| **License & `SCHNEIDI_NO_GPL`** | AGPL-3.0-only (own code), zero new third-party notices. Fully compatible with `SCHNEIDI_NO_GPL=ON`. | Dual **LGPL-2.1 / CDDL-1.0** **[Assumption / From memory]**. Compatible with AGPL-3.0 and `SCHNEIDI_NO_GPL=ON`, *provided* the GPL-2/GPL-3 demosaic packs are excluded. Requires adding LibRaw (and any transitive libs like `lcms2`/`libgomp`) to `THIRD_PARTY.md`, `src/engine/Licenses.cpp`, `packaging/collect-gpl-sources.sh`, and `SOURCE-OFFER.txt`. |
| **Binary / Source Size** | ~600–800 LOC (~30 KB compiled). Zero extra shared libraries. | ~1.5–2 MB C++ source; ~1.0–1.5 MB stripped shared library (`libraw_r.so` / `libraw.dll`), plus optional `lcms2`, `libjpeg`, `jasper`, `libgomp` **[Assumption / From memory]**. |
| **Runtime Memory (24 MP)** | ~48 MB 16-bit Bayer input (or row-banded) + ~96 MB RGBA output (or half-res ~24 MB). | `dcraw_process()` allocates 4×16-bit `ushort[4]` per pixel = **192 MB** per open processor **[Assumption / From memory]** — painful for CinemaDNG multi-frame read-ahead. |
| **AppImage packaging** (`packaging/linux/Dockerfile.appimage`, `build-appimage.sh`) | **Zero changes**. | Ubuntu 22.04's `libraw-dev` is 0.20.2 (2020, outdated for recent cameras/DNGs) **[Assumption / From memory]** -> must build LibRaw from source in `Dockerfile.appimage` (like `kvazaar` at `Dockerfile.appimage:29-34`) + bundle license & source offer. |
| **Windows packaging** (`packaging/windows/build-windows.sh`) | **Zero changes**. | Add `mingw-w64-ucrt-x86_64-libraw` in MSYS2 UCRT64 + extra DLLs (`libraw_r`, `lcms2`, `libgomp-1`, etc.) + license/source notices. |
| **Flatpak packaging** (`flatpak:packaging/flatpak/io.github.OnkelTheorie.schneidi.yml`) | **Zero changes**. | Offline Flathub build requires adding a pinned LibRaw tarball module (with SHA-256) if not provided by `org.kde.Platform` 6.11. |
| **Distro / Docker / Android** (`PKGBUILD`, `Dockerfile`, CI) | **Zero changes**. | Extra dependency in `CMakeLists.txt`, CI (`.github/workflows/ci.yml`), `packaging/linux/arch/PKGBUILD`, `packaging/docker/Dockerfile`, openSUSE spec, and Android NDK cross-build. |
| **Format Coverage** | **DNG & CinemaDNG** (uncompressed, lossless JPEG SOF3, Deflate, tiled, 8–16 bit Bayer). Does **not** cover proprietary camera RAW (`.CR2`, `.CR3`, `.NEF`, `.ARW`, `.RAF`, `.ORF`, `.RW2`), X-Trans, or JPEG-XL DNG. | **Broad**: DNG + hundreds of proprietary camera RAW formats (`.CR2`/`.CR3`/`.NEF`/`.ARW`/`.RAF`/etc.), camera-specific color matrices/black levels, X-Trans. |
| **Pipeline Integration** | Direct integration with `HdrTone::toneMapRec709`, `ColorTransform`, `Compose::forRows`, half-res fast preview, deterministic formulas for unit tests. | `dcraw_process()` bakes its own sRGB/BT.709 curve unless used in raw-unpack-only mode (`unpack()` -> `rawdata.raw_image` + `imgdata.color`), which forfeits LibRaw's demosaicing anyway. |

#### Recommendation

**Build the own `DngMeta` + `RawDevelop` developer for 0.29 Package D (DNG stills + CinemaDNG).**

Reasons:
1. Matches the explicit 0.29 scope (`README.md:357`: *"camera RAW starting with DNG"*).
2. Zero new external dependencies, zero AppImage/Windows/Flatpak/Arch/Docker/Android packaging or LGPL source-offer churn, and aligns with schneidi's established pattern (`src/engine/HdrTone.h:4`, `src/core/Slideshow.h:59`).
3. Produces bit-consistent tone mapping and highlight roll-off with `HdrTone` / `ColorTransform` (important when cutting CinemaDNG alongside HLG/PQ or Apple Log/S-Log3 clips on the same timeline).
4. Half-res 2×2 superpixel mode and low memory footprint make CinemaDNG scrubbing and 24 MP still rendering fast.
5. **Future-proof seam**: Keep the interface strictly split into `RawFrame` (16-bit Bayer plane + `RawMeta`) vs `RawDevelop::develop(RawFrame, RawParams) -> RGBA8`. If proprietary vendor RAW (`.CR3`/`.ARW`/`.NEF`/`.RAF`) is added in a later release, LibRaw can be added strictly as a decoder front-end (even dynamically loaded via `QLibrary` as an optional extension like `onnxruntime` in `THIRD_PARTY.md:58`) feeding the exact same `RawDevelop` color pipeline.

---

## 5. Test Plan with Synthetic DNGs

### 5.1 Self-Contained Tiny TIFF/DNG Writer (`tests/synth_dng.h`)

Following `tests/test_slideshow.cpp:98-115` (`le16`/`le32` TIFF builder), a ~100-LOC header-only helper in `tests/synth_dng.h` writes valid little-endian DNG 1.4 files directly from in-memory parameters (no external test fixtures, no `ffmpeg` needed to generate DNGs):

- **Header**: `"II"`, `42`, IFD0 offset `8`.
- **Two structural modes**:
  1. *Flat DNG*: IFD0 directly holds `NewSubfileType=0`, `PhotometricInterpretation=32803` (CFA), pixel strip, and all DNG tags.
  2. *Standard SubIFD DNG*: IFD0 holds a tiny 8×8 RGB thumbnail (`NewSubfileType=1`, filled with solid magenta or black) + `SubIFDs` (`0x014A`) pointing to SubIFD0 (`NewSubfileType=0`, full-res CFA) — verifies schneidi ignores the IFD0 thumbnail and decodes the RAW SubIFD!
- **Tags written in ascending tag ID order (TIFF 6.0 requirement)**:
  - `0x00FE` `NewSubfileType` (LONG, `0`), `0x0100` `ImageWidth` (LONG), `0x0101` `ImageLength` (LONG), `0x0102` `BitsPerSample` (SHORT, `12` or `16`), `0x0103` `Compression` (SHORT, `1`), `0x0106` `PhotometricInterpretation` (SHORT, `32803`), `0x0111` `StripOffsets` (LONG), `0x0112` `Orientation` (SHORT, `1`/`3`/`6`/`8`), `0x0115` `SamplesPerPixel` (SHORT, `1`), `0x0116` `RowsPerStrip` (LONG, `= H`), `0x0117` `StripByteCounts` (LONG).
  - `0x828D` `CFARepeatPatternDim` (SHORT×2, `{2, 2}`), `0x828E` `CFAPattern` (BYTE×4, `{0,1,1,2}` RGGB or `{2,1,1,0}` BGGR).
  - `0xC612` `DNGVersion` (BYTE×4, `{1,4,0,0}`), `0xC61A` `BlackLevel` (RATIONAL or SHORT×4), `0xC61D` `WhiteLevel` (LONG), `0xC621` `ColorMatrix1` (SRATIONAL×9), `0xC628` `AsShotNeutral` (RATIONAL×3), `0xC62A` `BaselineExposure` (SRATIONAL), `0xC65A` `CalibrationIlluminant1` (SHORT, `23` = D50 or `21` = D65).
  - Optional CinemaDNG tag: `0xC764` `FrameRate` (SRATIONAL, e.g. `25/1` or `24000/1001`).
- **Pixel packing**:
  - `16-bit`: little-endian `uint16_t` (`2 * W * H` bytes).
  - `12-bit`: TIFF/DNG MSB-first packed pairs (`3 * W * H / 2` bytes: `b0 = p0 >> 4`, `b1 = ((p0 & 0xF) << 4) | (p1 >> 8)`, `b2 = p1 & 0xFF`).

### 5.2 Formula-Derived Expected Values

Let the test camera use `ColorMatrix1` constructed as $\operatorname{diag}(n_R, n_G, n_B) \cdot \mathbf{M}_{\text{XYZ,D50}\to\text{Rec709}}^{-1}$ with `CalibrationIlluminant1 = 23` (D50) and `AsShotNeutral` $= (n_R, n_G, n_B) = (0.5, 1.0, 0.5)$:
- Then $\mathbf{M}_{\text{cam}\to\text{XYZ}} \cdot \mathbf{n} = \mathbf{M}_{\text{XYZ,D50}\to\text{Rec709}}^{-1} \cdot (1,1,1)^T = \mathbf{XYZ}_{\text{D50,white}}$, so $\mathbf{M}_{\text{adapt}} = \mathbf{I}$, and the combined white-balanced matrix simplifies identically to $\mathbf{M}_{\text{wb}\to 709} = \mathbf{I}$.
- `HdrTone` constants (`src/engine/HdrTone.cpp:40-44`, `color-management:src/engine/HdrTone.h:46-50`):
  - $k_{\text{Gain}} = 0.6$, $k_{\text{Knee}} = 0.45$, $k_{\text{PeakRel}} = \frac{1000}{203} \cdot 0.6 \approx 2.955665$, $k_{\text{Slope}} = \frac{k_{\text{PeakRel}} - 0.45}{1 - 0.45} \approx 4.555755$, $\gamma = 2.4$.

| Test Case | Synthetic DNG Parameters | Analytical Derivation | Expected 8-bit Output |
|---|---|---|---|
| **A. Neutral mid-tone (12-bit RGGB)** | `W=32, H=32`, 12-bit, `Black=256`, `White=4095`, `AsShotNeutral=(0.5, 1.0, 0.5)`, `BaselineExposure=0`, flat scene $L=0.50$: $G_{\text{raw}}=2176$, $R_{\text{raw}}=B_{\text{raw}}=1216$ | $s_G = \frac{2176-256}{3839} = 0.500130$, $s_R = s_B = \frac{1216-256}{3839} = 0.250065$. WB $g=(2,1,2)$ -> $(0.50013, 0.50013, 0.50013)$. Matrix $\mathbf{I}$, exp $2^0=1$. Gain: $y = 0.50013 \times 0.6 = 0.30008 \le 0.45$ (linear). Encode: $0.30008^{1/2.4} \times 255 = 154.43$. | **RGB = `(154, 154, 154)`** ($\pm 1$), `|R-G| <= 1`, `|B-G| <= 1` for all demosaic modes |
| **B. 18% mid-grey** | Same camera, $L=0.18$: $G_{\text{raw}}=947$, $R_{\text{raw}}=B_{\text{raw}}=602$ | $y = 0.18 \times 0.6 = 0.108 \le 0.45$. Encode: $0.108^{1/2.4} \times 255 = 100.88$. | **RGB = `(101, 101, 101)`** ($\pm 1$) — matches `ColorTransform` camera log mid-grey |
| **C. Black level clip** | `raw <= BlackLevel` (`raw = 256` and `raw = 100`) | $s = 0 \implies y = 0$. | **RGB = `(0, 0, 0)`** exact |
| **D. Highlight shoulder (+1 EV)** | Same camera, $L=1.0$ ($G_{\text{raw}}=4095$, $R_{\text{raw}}=B_{\text{raw}}=2176$), `BaselineExposure = +1.0` EV (scale $2.0$) | Linear $\text{rgb}=(2.0,2.0,2.0)$. $y = 2.0 \times 0.6 = 1.20 > 0.45$. $x = \frac{1.20-0.45}{2.955665-0.45} = 0.299322$. $\text{mapped} = 0.45 + 0.55 \cdot \frac{x \cdot 4.555755}{1 + 3.555755 x} = 0.813317$. Encode: $0.813317^{1/2.4} \times 255 = 233.96$. | **RGB = `(234, 234, 234)`** ($\pm 1$); strictly `< 255` and monotonically rising for $+0, +1, +2$ EV |
| **E. Non-trivial ColorMatrix1 & gamut** | `AsShotNeutral=(1,1,1)`, non-identity `ColorMatrix1` (rotated/wide camera gamut), flat colored patch $(0.40, 0.10, 0.05)$ and out-of-gamut patch $(0.80, 0.0, 0.0)$ | Compute exact double-precision reference `encodeBt1886(toneMapRec709(M_wb_to_709 * rgb))`. | Matches double reference within **$\pm 1$** code value; out-of-gamut stays in `[0, 255]` with dominant channel preserved |
| **F. 16-bit vs 12-bit equivalence** | Same $L=0.50$ scene written as 16-bit (`Black=4096, White=65535`) vs 12-bit packed | Same normalized `s = 0.50`. | Both produce `(154, 154, 154)`, difference **$\le 1$** |
| **G. SubIFD vs IFD0 thumbnail** | Standard DNG with 8×8 black IFD0 thumbnail + 64×64 SubIFD0 gray RAW ($L=0.50$) | Decoder selects SubIFD0 (`64×64`), ignoring 8×8 IFD0. | Probed size **`64×64`**, center pixel `(154, 154, 154)` (not black!) |
| **H. Demosaic step-edge & borders** | 64×64 16-bit RGGB vertical edge: left half $L=0.10$, right half $L=0.70$ | Check interior left/right exact values, border pixels finite & in-range, and false color $\max(|R-G|, |B-G|)$ at edge columns (`x = 31, 32`). | MHC false color strictly lower than bilinear; zero border artifacts/crashes |
| **I. CFA pattern & EXIF Orientation** | 32×24 (non-square!) asymmetric color quadrants (Red TL, Green TR, Blue BL, White BR), RGGB & BGGR, `Orientation ∈ {1, 3, 6, 8}` | Orientation 6 (90° CW) & 8 (270° CW) yield `24×32` upright output; each quadrant lands at its exact rotated corner with unchanged hue. | Dimensions `24×32` for 6/8, `32×24` for 1/3; all 4 quadrant colors verified (proves CFA phase is not corrupted) |
| **J. End-to-end Still & CinemaDNG integration** | (1) Single `.dng` through `MediaProbe::read`, `Engine::pictureAspect`, `Snapshot::media`, `Picture::Renderer`, `MediaPool::importFiles`. (2) Folder with `shot_000001.dng`..`shot_000005.dng` (distinct brightness per frame, `FrameRate=25/1`) + optional `shot.wav` through `MediaPool::importFolder`, `MediaProbe`, `Picture::Renderer::render(0..4)`, and `MediaCache` thumbnails. | Single `.dng`: `isImage=true`, 5 s default. CinemaDNG folder: grouped into 1 sequence clip of 5 frames at 25 fps; each frame `f` matches its brightness formula. | All 5 frames distinct and within $\pm 1$ of formula; `TimelineGuard` clean; `_de_DE` locale variant passes |

---

## 6. Work Split (One Step per Run) and Risks

Each step compiles cleanly, has its own CTest target, and can be committed independently:

### Step 1: FFmpeg 7.1 `tiff` Decoder Verification + `DngMeta` Parser + Synthetic DNG Helper
- **Deliverables**:
  - `src/engine/DngMeta.h/.cpp` (pure TIFF/DNG IFD + SubIFD + EXIF Orientation + DNG color/crop/CinemaDNG metadata reader; registered in `schneidi_lib` in `CMakeLists.txt`).
  - `tests/synth_dng.h` (tiny DNG writer) + `tests/test_dng_meta.cpp` (tests both `DngMeta` parsing and live FFmpeg 7.1 `avcodec` `tiff` decoding of synthetic 12-bit/16-bit uncompressed, SubIFD, and BlackLevel/WhiteLevel behavior — documenting the exact bit-scaling contract of FFmpeg 7.1!).
- **Risks**:
  - **High**: FFmpeg 7.1 `tiff.c` may pre-scale samples by `WhiteLevel` or apply `BlackLevel` / `Orientation` differently than assumed. Verifying this first in Step 1 prevents subtle double-scaling bugs in all later steps.
  - **Medium**: `tiff.c` on packed 12-bit uncompressed DNGs (MSB vs LSB packing order). Test both our writer and FFmpeg's decoder in Step 1.

### Step 2: `src/engine/RawDevelop.h/.cpp` + Formula-Verified Unit Tests
- **Deliverables**:
  - Factor out/expose `HdrTone::toneMapRec709`, `HdrTone::desaturateToGamut`, `HdrTone::encodeBt1886Table` in `src/engine/HdrTone.h` (matching `color-management:src/engine/HdrTone.h` verbatim so merging branches is clean).
  - `src/engine/RawDevelop.h/.cpp`: Black/white normalization, WB, half-res 2×2 + bilinear + Malvar-He-Cutler 5×5 demosaic (`Compose::forRows`), DNG single/dual-illuminant ColorMatrix/ForwardMatrix + Bradford D50→D65 → linear Rec.709, exposure, `HdrTone::toneMapRec709` + BT.1886 encode, post-demosaic EXIF Orientation (1..8).
  - `tests/test_raw_develop.cpp` covering Test Cases A–I from §5.2.
- **Risks**:
  - **Medium**: Dual-illuminant CCT interpolation (`ColorMatrix1` + `ColorMatrix2`) convergence for extreme tints (cap iterations and clamp CCT to `[1500 K, 25000 K]`).
  - **Low–Medium**: `ActiveArea` / `DefaultCropOrigin` odd-offset cropping shifts Bayer CFA phase `(x0 & 1, y0 & 1)` — either adjust CFA phase on crop or crop after demosaic.
  - **Low**: Negative linear RGB values from camera matrix on highly saturated colors — `HdrTone::desaturateToGamut` handles them if luminance $Y > 0$, but clamp $Y \le 0$ cleanly to black (already done in `HdrTone::toneMapRec709`).

### Step 3: Single `.dng` Still Import, Probe, Thumbnails, and Picture Engine Integration
- **Deliverables**:
  - Wire `.dng` into `MediaProbe::read` / `whyUnreadable` / `pictureFormat` (checked via `DngMeta::probe` before `QImageReader` and before `pictureDemuxer`!), `Engine::pictureAspect`, `Picture::Renderer::Impl::source()` (dedicated `RawStill` or developing into `StillSource` using half-res when `4 * projectW * projectH` allows!), `MediaStorage` (add `dng` to `imageExt()` + RAW thumbnail decode path instead of `QImageReader`), `MediaPool::importDialog`, `MainWindowProject`, `MainWindowPhone`, `WatchFolders`, `Slideshow`, `BarDetect`, `CheckMeasure`, `Exporter::kStills`.
  - `tests/test_dng_still.cpp` (Test Case J part 1: probe, aspect, `Snapshot::media`, `Renderer`, thumbnails, orientation, `MediaPool::importFiles`, plus `test_media_probe` non-regression).
- **Risks**:
  - **High**: If `libqtiff.so` is installed on a developer's machine, `QImageReader::imageFormat("photo.dng")` may return `"tiff"` and hijack `Renderer.cpp:562` (`looksLikeStill`) or `MediaStorage.cpp:1140`! **Mitigation**: Check `DngMeta::isDng(path)` *before* `QImageReader` in every still path (and never let `QImageReader` open `.dng`).
  - **Medium**: Memory spikes on 40–60 MP DNG stills. **Mitigation**: Use half-res 2×2 superpixel whenever target `4 * projectW * projectH` is covered by `W/2 × H/2`, and free raw Bayer buffer immediately after developing into `StillSource`.

### Step 4: CinemaDNG Sequence Detection, Representation, and Playback Reader
- **Deliverables**:
  - Design and implement `src/engine/CinemaDng.h/.cpp` (sequence scanner: detects numbered `.dng` runs in a folder, sorts numerically, handles non-zero start indices and frame gaps cleanly, reads `FrameRate` / `TimeCode` from first frame's `DngMeta`, provides random-access `frame(int index)` decoding via FFmpeg `avcodec` `tiff` + `RawDevelop` with bounded thread-safe LRU/prefetch cache).
  - Canonical representation decision (key architectural point):
    - **Recommended**: Represent a CinemaDNG sequence by its **folder path** (or a clean first-frame/sequence URI, e.g. the folder path when a folder contains a single CinemaDNG sequence, or `dir/prefix_#####.dng` — note: **folder path** satisfies `QFileInfo(path).exists()` everywhere, works cleanly with `ProjectRefs`, `Sandbox`, `FileStamp`, and relinking, whereas a virtual pattern string breaks `QFileInfo::exists()` in `FileStamp`, `ProjectFile` missing-media checks, `Sandbox`, and `MediaPool`!). If a folder contains multiple sequences, a manifest/first-frame convention or explicit sequence flag on `MediaInfo` is needed — nail this down at the start of Step 4.
  - Wire into `MediaPool::importFolder`, `MediaStorage` (display CinemaDNG folder or collapse sequence), `MediaProbe::read` (recognizing CinemaDNG sequences as video with `length = frameCount` at sequence/project rate), `Picture::Renderer`, `MediaCache`, `ScrubFrames`, `ProxyManager` (CinemaDNG benefits hugely from H.264 proxies for real-time 4K playback!).
  - `tests/test_cinemadng.cpp` (Test Case J part 2).
- **Risks**:
  - **High**: `QFileInfo::isFile()` / `QFileInfo::exists()` assumptions are spread across `MediaProbe`, `OpenMedia`, `FileStamp`, `ProjectFile`, `ProjectRefs`, `Relink`, `Sandbox`, `ProxyManager`, `Renderer`, and `Exporter`. Missing one can cause false "media offline" warnings or broken proxy/render-cache keys. Audit all `ProjectRefs::Kind::ClipMedia` / `PoolMedia` sites during Step 4.
  - **Medium**: Disk I/O and CPU throughput for real-time 4K CinemaDNG playback (4K 12-bit uncompressed = ~12–16 MB/frame = 300–400 MB/s at 24 fps). **Mitigation**: Half-res 2×2 preview path in `RawDevelop`, background prefetch in `CinemaDngReader`, and automatic proxy hint support (`ProxyManager`).
  - **Medium**: Companion `.wav` audio in CinemaDNG folders — decide whether to import alongside or auto-link (initial Step 4: keep companion `.wav` import working cleanly in the same bin; auto-linking can follow).

### Step 5: Per-Clip RAW Develop Controls (Exposure, White Balance, Quality) + UI / CLI / ProjectFile
- **Deliverables**:
  - Add optional `RawParams` (`exposureEv`, `tempK`/`tint` or `wbMode`, `quality`) to `Clip` (`src/core/Types.h` — update `Timeline::operator==` if needed, `Clip::operator==` is defaulted), `ProjectFile.cpp` (conditional `writtenVersion` bump only when non-default RAW settings are present), `Editor` undo op, Inspector/Color panel section, and CLI `edit` op.
  - Cache key / re-develop path in `Picture::Renderer` so adjusting Exposure/WB sliders updates live without re-reading the DNG from disk (keep the unpacked 16-bit Bayer or half-res Bayer cached while tweaking!).
  - Tests for undo, JSON round-trip, `test_project_versions`, and CLI op.
- **Risks**:
  - **Medium**: Slider drag responsiveness on a 24 MP still — keeping the unpacked Bayer buffer cached in `RawStill` (or half-res Bayer for preview) makes Exposure/WB slider drags re-develop in ~5–15 ms instead of re-decoding the file.
  - **Low**: Project format version fixture required if `kFormatVersion` is bumped (`tests/data/projects/v<format>-<version>.schneidi`, `test_project_versions`).

### Step 6: Edge-Aware Demosaic (Hamilton-Adams / RCD) for Export + Packaging / Import Check
- **Deliverables**:
  - Add soft-blended Hamilton-Adams (or RCD) demosaicing mode in `RawDevelop` used automatically when `Renderer::Options::mode == Mode::Export` (or user-selected High quality).
  - Add a synthetic `.dng` check (and lossless-JPEG DNG if available) to `tools/ffmpeg-import-check.sh`.
  - Benchmark 24 MP still + 4K CinemaDNG develop throughput (half-res, MHC, edge-aware) and smoke-test on real camera/phone DNGs (outside the repo, if provided by user).
- **Risks**:
  - **Low–Medium**: Subtle color/brightness drift between Preview (half-res / MHC) and Export (edge-aware) — verify in `test_raw_develop` that flat patches agree within $\pm 1$ across all three demosaic modes (preview-vs-export parity).
