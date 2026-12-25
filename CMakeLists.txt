cmake_minimum_required(VERSION 3.21)
project(schneidi VERSION 0.30.1 LANGUAGES CXX)
# Version being worked on. While it differs from the released version above, the app shows "0.11.0 → 0.12.0".
# On release set both to the same number; after that, set this one to the next target.
set(SCHNEIDI_NEXT_VERSION 0.30.1)

# Build optimized when nothing is given (debug builds stutter in playback: own filters run per frame)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build-Typ" FORCE)
endif()

# Faster rebuilds when ccache is installed (sharing between git worktrees: base_dir and hash_dir in ccache's own
# config, see docs). A launcher given on the command line wins.
find_program(SCHNEIDI_CCACHE ccache)
if(SCHNEIDI_CCACHE AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    set(CMAKE_CXX_COMPILER_LAUNCHER ${SCHNEIDI_CCACHE})
    set(CMAKE_C_COMPILER_LAUNCHER ${SCHNEIDI_CCACHE})
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Fuzz targets (libFuzzer, tests/fuzz): clang only, in a build folder of their own. Everything is built with coverage,
# AddressSanitizer and UndefinedBehaviorSanitizer (any finding stops the run), so the targets see into the libraries.
#   cmake -S . -B build-fuzz -G Ninja -DSCHNEIDI_FUZZ=ON -DCMAKE_CXX_COMPILER=clang++
#   cmake --build build-fuzz --target fuzz_all
option(SCHNEIDI_FUZZ "libFuzzer targets (tests/fuzz, clang only)" OFF)
if(SCHNEIDI_FUZZ)
    if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        message(FATAL_ERROR "SCHNEIDI_FUZZ needs clang (libFuzzer): -DCMAKE_CXX_COMPILER=clang++")
    endif()
    add_compile_options(-fsanitize=fuzzer-no-link,address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address,undefined)
endif()

find_package(Qt6 REQUIRED COMPONENTS Widgets Network)
# Linux: "show in file manager" over the freedesktop D-Bus interface (src/ui/FileManager.cpp); without it the folder opens
if(UNIX AND NOT APPLE AND NOT ANDROID)
    find_package(Qt6 QUIET COMPONENTS DBus)
endif()
find_package(PkgConfig REQUIRED)
# Decoding, encoding, scaling and resampling: FFmpeg libraries directly
# FFmpeg 7.0 = libavcodec 61: said here in words, an older one otherwise fails in the middle of the build
pkg_check_modules(FFMPEG_VERSION_CHECK QUIET libavcodec)
if(FFMPEG_VERSION_CHECK_FOUND AND FFMPEG_VERSION_CHECK_VERSION VERSION_LESS 61)
    # forget the cached answer, or the next run with a newer FFmpeg in PKG_CONFIG_PATH still sees the old one
    unset(__pkg_config_checked_FFMPEG_VERSION_CHECK CACHE)
    unset(FFMPEG_VERSION_CHECK_FOUND CACHE)
    message(FATAL_ERROR "schneidi needs FFmpeg 7 or newer (libavcodec 61), this system has libavcodec "
        "${FFMPEG_VERSION_CHECK_VERSION}. Ubuntu 24.04 and Linux Mint 22 are too old to build it: use the AppImage "
        "from https://github.com/OnkelTheorie/schneidi/releases/latest")
endif()
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET libavformat libavcodec libswresample libswscale libavutil)
# GPL-free build (0.14; the packages' GPL_ENCODERS=0 variant): refuses an FFmpeg configured with
# --enable-gpl/--enable-nonfree (point PKG_CONFIG_PATH at the prefix of GPL_ENCODERS=0 packaging/linux/build-ffmpeg-lgpl.sh).
# The GitHub downloads (since 0.21) build with it OFF and bundle an FFmpeg with x264/x265 (GPL); schneidi's own code is
# the same either way. `schneidi-cli --licenses` and tests/test_license_free check the running program.
option(SCHNEIDI_NO_GPL "Build without any GPL library (GPL-free packages)" OFF)
if(SCHNEIDI_NO_GPL)
    # Only where it is read: the rest stays in the shared compiler cache
    set_property(SOURCE src/engine/Licenses.cpp APPEND PROPERTY COMPILE_DEFINITIONS SCHNEIDI_NO_GPL)
    file(WRITE ${CMAKE_BINARY_DIR}/ffmpeg_license.cpp
        "#include <cstdio>\nextern \"C\" {\n#include <libavcodec/avcodec.h>\n}\nint main() { std::puts(avcodec_license()); }\n")
    try_run(FFMPEG_LICENSE_RUN FFMPEG_LICENSE_COMPILE ${CMAKE_BINARY_DIR}/ffmpeg_license_check
        SOURCES ${CMAKE_BINARY_DIR}/ffmpeg_license.cpp
        LINK_LIBRARIES PkgConfig::FFMPEG
        RUN_OUTPUT_VARIABLE FFMPEG_LICENSE)
    string(STRIP "${FFMPEG_LICENSE}" FFMPEG_LICENSE)
    if(NOT FFMPEG_LICENSE_COMPILE OR NOT FFMPEG_LICENSE_RUN EQUAL 0)
        message(FATAL_ERROR "SCHNEIDI_NO_GPL: could not ask FFmpeg for its license (LD_LIBRARY_PATH to its lib folder?)")
    elseif(NOT FFMPEG_LICENSE MATCHES "^LGPL")
        message(FATAL_ERROR "SCHNEIDI_NO_GPL: FFmpeg at ${FFMPEG_LIBDIR} is '${FFMPEG_LICENSE}', not LGPL "
                            "(build one with packaging/linux/build-ffmpeg-lgpl.sh, PKG_CONFIG_PATH=<prefix>/lib/pkgconfig)")
    endif()
    message(STATUS "SCHNEIDI_NO_GPL: FFmpeg license ${FFMPEG_LICENSE}")
endif()
# Sound devices of the own audio engine: miniaudio, a single header (Debian libminiaudio-dev, MSYS2 miniaudio).
# Systems without a package (openSUSE, Fedora, …) use the copy in third_party/miniaudio (0.11.22, see VERSION.md there).
# AUTO: the system's header when there is one, else the copy; ON: only the system's; OFF: always the copy.
set(SCHNEIDI_SYSTEM_MINIAUDIO AUTO CACHE STRING "Use the system's miniaudio.h (AUTO, ON, OFF)")
set_property(CACHE SCHNEIDI_SYSTEM_MINIAUDIO PROPERTY STRINGS AUTO ON OFF)
if(SCHNEIDI_SYSTEM_MINIAUDIO STREQUAL "ON")
    find_path(MINIAUDIO_INCLUDE_DIR miniaudio.h PATH_SUFFIXES miniaudio REQUIRED)
elseif(SCHNEIDI_SYSTEM_MINIAUDIO STREQUAL "AUTO")
    find_path(MINIAUDIO_INCLUDE_DIR miniaudio.h PATH_SUFFIXES miniaudio)
endif()
if(NOT MINIAUDIO_INCLUDE_DIR OR SCHNEIDI_SYSTEM_MINIAUDIO STREQUAL "OFF")
    set(MINIAUDIO_INCLUDE_DIR ${PROJECT_SOURCE_DIR}/third_party/miniaudio)
    message(STATUS "miniaudio: bundled copy (third_party/miniaudio)")
else()
    message(STATUS "miniaudio: ${MINIAUDIO_INCLUDE_DIR}")
endif()
find_package(Threads REQUIRED)
include(cmake/RNNoise.cmake)

# Git state for the log and the splash screen (buildinfo.h, refreshed on every build)
find_package(Git QUIET)
set(SCHNEIDI_BUILD_ID "" CACHE STRING "Build id shown next to the version (empty = the Git commit, see cmake/BuildInfo.cmake)")
set(SCHNEIDI_BUILDINFO ${CMAKE_BINARY_DIR}/generated/buildinfo.h)
add_custom_target(schneidi_buildinfo
    COMMAND ${CMAKE_COMMAND} -DSRC=${PROJECT_SOURCE_DIR} -DOUT=${SCHNEIDI_BUILDINFO} -DGIT=${GIT_EXECUTABLE} -DVERSION=${PROJECT_VERSION}
            -DNEXT=${SCHNEIDI_NEXT_VERSION} -DBUILD_ID=${SCHNEIDI_BUILD_ID}
            -P ${PROJECT_SOURCE_DIR}/cmake/BuildInfo.cmake
    BYPRODUCTS ${SCHNEIDI_BUILDINFO}
    COMMENT "Build id")

# Development builds on Linux link the program code as shared libraries: every test program then is a few hundred KB
# instead of a full copy of schneidi with debug info (~260 MB each, ~47 GB per build folder). Only in a git checkout
# (a developer's): distribution packages build from a source tarball with their own build types and get the static,
# self-contained programs as before; so do Release builds (AppImage, Docker) and Windows (no DLL exports needed).
if(UNIX AND NOT APPLE AND NOT CMAKE_BUILD_TYPE STREQUAL "Release" AND EXISTS "${PROJECT_SOURCE_DIR}/.git")
    set(_schneidi_shared_default ON)
else()
    set(_schneidi_shared_default OFF)
endif()
option(SCHNEIDI_SHARED_LIBS "Link schneidi_lib/schneidi_cli_lib as shared libraries (small test programs)" ${_schneidi_shared_default})
if(SCHNEIDI_SHARED_LIBS)
    set(SCHNEIDI_LIB_TYPE SHARED)
    # A change inside libschneidi_*.so relinks only the library, not the ~200 programs that use it: they resolve its
    # symbols at run time. (A changed header still recompiles and relinks the programs that include it.)
    set(CMAKE_LINK_DEPENDS_NO_SHARED ON)
    # lld links the big library several times faster than ld.bfd. Dev builds only: Release/AppImage/Windows/packages
    # keep the platform's default linker. -DSCHNEIDI_LLD=OFF turns it off.
    option(SCHNEIDI_LLD "Link shared dev builds with lld when it is installed" ON)
    if(SCHNEIDI_LLD)
        find_program(SCHNEIDI_LD_LLD NAMES ld.lld)
        if(SCHNEIDI_LD_LLD)
            if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.29)
                set(CMAKE_LINKER_TYPE LLD)
            else()
                add_link_options(-fuse-ld=lld)
            endif()
            message(STATUS "Linker: lld (${SCHNEIDI_LD_LLD})")
        endif()
    endif()
    # Line tables only (-g1): backtraces, addr2line and crash reports keep function names and file:line, but the
    # library is a fraction of the size and compiles/links faster. Local variables/types in gdb need
    # -DSCHNEIDI_FULL_DEBUG=ON (full -g). Only the default build type is touched, a chosen Debug stays as it is.
    option(SCHNEIDI_FULL_DEBUG "Full debug info (-g) in shared dev builds instead of line tables (-g1)" OFF)
    if(NOT SCHNEIDI_FULL_DEBUG AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "-O2 -g1 -DNDEBUG")
        set(CMAKE_C_FLAGS_RELWITHDEBINFO "-O2 -g1 -DNDEBUG")
    endif()
else()
    set(SCHNEIDI_LIB_TYPE STATIC)
endif()

# All program sources except main.cpp: shared by the app and the tests
add_library(schneidi_lib ${SCHNEIDI_LIB_TYPE}
    src/core/Types.h
    src/core/TitleLookJson.h      src/core/TitleLookJson.cpp
    src/core/I18n.h               src/core/I18n.cpp
    src/core/CommandIndex.h       src/core/CommandIndex.cpp
    src/core/SettingsIsolation.h  src/core/SettingsIsolation.cpp
    src/core/AppPaths.h           src/core/AppPaths.cpp
    src/core/CodeTrust.h          src/core/CodeTrust.cpp
    src/core/CodeTiming.h         src/core/CodeTiming.cpp
    src/core/Timecode.h
    src/core/TimelineOps.h        src/core/TimelineOps.cpp
    src/core/MainTrack.h          src/core/MainTrack.cpp
    src/core/ProxyChoice.h        src/core/ProxyChoice.cpp
    src/core/TrimFrames.h         src/core/TrimFrames.cpp
    src/core/Keyframes.h          src/core/Keyframes.cpp
    src/core/VolumeDraw.h         src/core/VolumeDraw.cpp
    src/core/Automation.h         src/core/Automation.cpp
    src/core/AutomationWriter.h   src/core/AutomationWriter.cpp
    src/core/Accents.h            src/core/Accents.cpp
    src/core/SfxSynth.h           src/core/SfxSynth.cpp
    src/core/SfxWhoosh.h          src/core/SfxWhoosh.cpp
    src/core/SfxForge.h           src/core/SfxForge.cpp
    src/core/SfxDsp.h
    src/core/SfxPlace.h           src/core/SfxPlace.cpp
    src/core/MediaAspect.h        src/core/MediaAspect.cpp
    src/core/MediaMark.h          src/core/MediaMark.cpp
    src/core/SystemMemory.h       src/core/SystemMemory.cpp
    src/core/GradeWindows.h       src/core/GradeWindows.cpp
    src/core/GradeCurves.h        src/core/GradeCurves.cpp
    src/core/GradeQualifier.h     src/core/GradeQualifier.cpp
    src/core/GradeStills.h        src/core/GradeStills.cpp
    src/core/CompGraph.h          src/core/CompGraph.cpp
    src/core/CompTrack.h          src/core/CompTrack.cpp
    src/core/CompRecipes.h        src/core/CompRecipes.cpp
    src/core/CompRecipeText.cpp
    src/core/NameBlur.h           src/core/NameBlur.cpp
    src/core/Retime.h             src/core/Retime.cpp
    src/core/ProjectFormat.h      src/core/ProjectFormat.cpp
    src/core/ChannelLayout.h      src/core/ChannelLayout.cpp
    src/core/Project.h            src/core/Project.cpp
    src/core/EditDefaults.h       src/core/EditDefaults.cpp
    src/core/ProjectFile.h        src/core/ProjectFile.cpp
    src/core/LiveHost.h
    src/core/TaskProgress.h
    src/core/PathKey.h
    src/core/Selection.h
    src/core/PlaybackMeter.h
    src/core/Editor.h             src/core/Editor.cpp
    src/core/EditorSubtitles.cpp
    src/core/EditorComp.cpp
    src/core/EditorCutout.cpp
    src/core/EditorCompound.cpp
    src/core/EditorAttributes.cpp
    src/core/EditorDetail.h
    src/core/EditorTracks.cpp
    src/core/EditorMainTrack.cpp
    src/core/EditorTrim.cpp
    src/core/EditorSource.cpp
    src/core/EditorTransitions.cpp
    src/core/EditorSlideshow.cpp
    src/core/EditorRetime.cpp
    src/core/EditorEffects.cpp
    src/core/EditorMulticam.cpp
    src/core/EditorReframe.cpp
    src/core/EditorMusic.cpp
    src/core/EditorBrand.cpp
    src/core/EditorStory.cpp
    src/core/EditorTemplate.cpp
    src/core/Reframe.h            src/core/Reframe.cpp
    src/core/RoomTone.h           src/core/RoomTone.cpp
    src/core/GameHud.h            src/core/GameHud.cpp
    src/core/EffectRegistry.h     src/core/EffectRegistry.cpp
    src/core/EffectFolders.h      src/core/EffectFolders.cpp
    src/core/EffectFavorites.h    src/core/EffectFavorites.cpp
    src/core/Presets.h            src/core/Presets.cpp
    src/core/Loudness.h           src/core/Loudness.cpp
    src/core/TruePeak.h           src/core/TruePeak.cpp
    src/core/Limiter.h            src/core/Limiter.cpp
    src/core/Dynamics.h           src/core/Dynamics.cpp
    src/core/Equalizer.h          src/core/Equalizer.cpp
    src/core/RenderJob.h          src/core/RenderJob.cpp
    src/core/FinishedSound.h
    src/core/SourceBitrate.h      src/core/SourceBitrate.cpp
    src/core/TargetSize.h         src/core/TargetSize.cpp
    src/core/ShortPick.h          src/core/ShortPick.cpp
    src/core/Direction.h          src/core/Direction.cpp
    src/core/ReelPick.h           src/core/ReelPick.cpp
    src/core/Subtitles.h          src/core/Subtitles.cpp
    src/core/SubtitleTranslate.h  src/core/SubtitleTranslate.cpp
    src/core/Dub.h                src/core/Dub.cpp
    src/core/Transcript.h         src/core/Transcript.cpp
    src/core/TranscriptCut.h      src/core/TranscriptCut.cpp
    src/core/ScriptAlign.h        src/core/ScriptAlign.cpp
    src/core/JumpCut.h            src/core/JumpCut.cpp
    src/core/Captions.h           src/core/Captions.cpp
    src/core/Vocabulary.h         src/core/Vocabulary.cpp
    src/core/TimelineStory.h      src/core/TimelineStory.cpp
    src/core/Story.h              src/core/Story.cpp
    src/core/Storyboard.h         src/core/Storyboard.cpp
    src/core/Chapters.h           src/core/Chapters.cpp
    src/core/Voiceover.h          src/core/Voiceover.cpp
    src/core/Generators.h         src/core/Generators.cpp
    src/core/Graphemes.h
    src/core/ScrollTitle.h        src/core/ScrollTitle.cpp
    src/core/Shapes.h             src/core/Shapes.cpp
    src/core/Drawing.h            src/core/Drawing.cpp
    src/core/CodeClip.h
    src/core/Fft.h                src/core/Fft.cpp
    src/core/AudioSync.h          src/core/AudioSync.cpp
    src/core/Beats.h              src/core/Beats.cpp
    src/core/MusicFit.h           src/core/MusicFit.cpp
    src/core/Multicam.h           src/core/Multicam.cpp
    src/core/SpeakerCuts.h        src/core/SpeakerCuts.cpp
    src/core/Interchange.h        src/core/Interchange.cpp
    src/core/InterchangeEdl.cpp   src/core/InterchangeFcp7.cpp  src/core/InterchangeOtio.cpp
    src/core/StreamPresets.h      src/core/StreamPresets.cpp
    src/core/StartTemplates.h     src/core/StartTemplates.cpp
    src/core/AiMemory.h           src/core/AiMemory.cpp
    src/core/RulePacks.h          src/core/RulePacks.cpp
    src/core/BrandKit.h           src/core/BrandKit.cpp
    src/core/ProjectRefs.h        src/core/ProjectRefs.cpp
    src/core/ProjectCollect.h     src/core/ProjectCollect.cpp
    src/core/Slideshow.h          src/core/Slideshow.cpp
    src/core/Relink.h             src/core/Relink.cpp
    src/core/TemplateLibrary.h    src/core/TemplateLibrary.cpp
    src/core/TemplateFill.h       src/core/TemplateFill.cpp
    src/core/DataRows.h           src/core/DataRows.cpp
    src/core/Zip.h                src/core/Zip.cpp
    src/core/TemplateZip.h        src/core/TemplateZip.cpp
    src/core/Ducking.h            src/core/Ducking.cpp
    src/core/ExportCheck.h        src/core/ExportCheck.cpp src/core/ExportCheckStory.cpp src/core/ExportCheckComp.cpp src/core/ExportCheckHints.cpp
    src/core/Stutter.h            src/core/Stutter.cpp
    src/core/Speech.h             src/core/Speech.cpp
    src/core/ContactSheet.h       src/core/ContactSheet.cpp
    src/core/ReviewSheet.h        src/core/ReviewSheet.cpp
    src/core/Tours.h              src/core/Tours.cpp
    src/core/PoolFilter.h         src/core/PoolFilter.cpp
    src/core/SmartBins.h          src/core/SmartBins.cpp
    src/core/NameMatch.h          src/core/NameMatch.cpp
    src/core/IndexSearch.h        src/core/IndexSearch.cpp
    src/core/WatchFolders.h       src/core/WatchFolders.cpp
    src/core/SafeGuides.h         src/core/SafeGuides.cpp
    src/core/OverlayFit.h         src/core/OverlayFit.cpp
    src/core/PauseCut.h           src/core/PauseCut.cpp
    src/core/Conversation.h       src/core/Conversation.cpp
    src/core/SlotPick.h           src/core/SlotPick.cpp
    src/core/ColorSpace.h         src/core/ColorSpace.cpp
    src/core/MusicBed.h           src/core/MusicBed.cpp

    src/engine/Engine.h           src/engine/Engine.cpp
    src/engine/ClipFormat.h       src/engine/ClipFormat.cpp
    src/engine/CpuPath.h          src/engine/CpuPath.cpp
    src/engine/Background.h       src/engine/Background.cpp
    src/engine/VideoEffects.h     src/engine/VideoEffects.cpp
    src/engine/Exporter.h         src/engine/Exporter.cpp
    src/engine/ExportWriter.h     src/engine/ExportWriter.cpp
    # Own H.264 encoder (s264, the experimental export option "s264"; prototype tool h264-proto below)
    src/engine/encoder/h264/H264Encoder.h src/engine/encoder/h264/H264Encoder.cpp
    src/engine/encoder/h264/Cavlc.h       src/engine/encoder/h264/Cavlc.cpp
    src/engine/encoder/h264/H264Cabac.cpp
    src/engine/encoder/h264/Lookahead.h   src/engine/encoder/h264/Lookahead.cpp
    src/engine/SmartRender.h      src/engine/SmartRender.cpp
    src/engine/OutputColor.h      src/engine/OutputColor.cpp
    src/engine/HdrTone.h          src/engine/HdrTone.cpp
    src/engine/ColorTransform.h   src/engine/ColorTransform.cpp
    src/engine/HdrScan.h          src/engine/HdrScan.cpp
    src/engine/DngMeta.h          src/engine/DngMeta.cpp
    src/engine/LosslessJpeg.h     src/engine/LosslessJpeg.cpp
    src/engine/RawDevelop.h       src/engine/RawDevelop.cpp
    src/engine/StillFormat.h      src/engine/DngImagePlugin.cpp
    src/engine/StillColor.h       src/engine/StillColor.cpp
    src/engine/HardwareEncoders.h src/engine/HardwareEncoders.cpp
    src/engine/Extensions.h       src/engine/Extensions.cpp
    src/engine/Inference.h        src/engine/Inference.cpp
    src/engine/FaceDetect.h       src/engine/FaceDetect.cpp
    src/engine/AudioEvents.h      src/engine/AudioEvents.cpp
    src/engine/ExternalEncoder.h  src/engine/ExternalEncoder.cpp
    src/engine/Transcriber.h      src/engine/Transcriber.cpp
    src/engine/Tts.h              src/engine/Tts.cpp
    src/engine/MediaCache.h       src/engine/MediaCache.cpp
    src/engine/FilmstripStore.h   src/engine/FilmstripStore.cpp
    src/engine/NetworkDrive.h     src/engine/NetworkDrive.cpp
    src/engine/ReadPace.h         src/engine/ReadPace.cpp
    src/engine/StorageThumbCache.h src/engine/StorageThumbCache.cpp
    src/engine/StillFetcher.h     src/engine/StillFetcher.cpp
    src/engine/ScrubFrames.h      src/engine/ScrubFrames.cpp
    src/engine/FileStamp.h        src/engine/FileStamp.cpp
    src/engine/ProxyManager.h     src/engine/ProxyManager.cpp
    src/engine/ProxyCleanup.h     src/engine/ProxyCleanup.cpp
    src/engine/MemoryRelease.h    src/engine/MemoryRelease.cpp
    src/engine/RenderCache.h      src/engine/RenderCache.cpp
    src/engine/Denoise.h          src/engine/Denoise.cpp
    src/engine/VoiceClean.h       src/engine/VoiceClean.cpp
    src/engine/Stabilizer.h       src/engine/Stabilizer.cpp
    src/engine/StabilizeCorrection.h
    src/engine/StabilizeMotion.h  src/engine/StabilizeMotion.cpp
    src/engine/AudioAnalysis.h    src/engine/AudioAnalysis.cpp
    src/engine/MeasureMemo.h      src/engine/MeasureMemo.cpp
    src/engine/CheckMeasure.h     src/engine/CheckMeasure.cpp
    src/engine/FrameGaps.h        src/engine/FrameGaps.cpp
    src/engine/MediaIndex.h       src/engine/MediaIndex.cpp
    src/engine/AudioEvents.h      src/engine/AudioEvents.cpp
    src/engine/MediaProbe.h       src/engine/MediaProbe.cpp
    src/engine/ProbeCache.h       src/engine/ProbeCache.cpp
    src/engine/SoundSync.h        src/engine/SoundSync.cpp
    src/engine/ColorGrade.h       src/engine/ColorGrade.cpp
    src/engine/GradedThumbs.h     src/engine/GradedThumbs.cpp
    src/engine/BlurFill.h         src/engine/BlurFill.cpp
    src/engine/video/Compose.h    src/engine/video/Compose.cpp
    src/engine/video/Convert.h    src/engine/video/Convert.cpp
    src/engine/video/Deinterlace.h src/engine/video/Deinterlace.cpp
    src/engine/video/Distance.h   src/engine/video/Distance.cpp
    src/engine/FfmpegLog.h        src/engine/FfmpegLog.cpp
    src/engine/OpenMedia.h        src/engine/OpenMedia.cpp
    src/engine/ContentUri.h       src/engine/ContentUri.cpp
    src/engine/DeviceMedia.h      src/engine/DeviceMedia.cpp
    src/ui/MediaGallery.h         src/ui/MediaGallery.cpp
    src/ui/SwitchCurtain.h        src/ui/SwitchCurtain.cpp
    src/engine/picture/Renderer.h src/engine/picture/Renderer.cpp
    src/engine/picture/Effects.h  src/engine/picture/Effects.cpp
    src/engine/picture/CompNodes.h src/engine/picture/CompNodes.cpp
    src/engine/picture/CompNodesCore.cpp src/engine/picture/CompNodesMask.cpp src/engine/picture/CompNodesKey.cpp
    src/engine/picture/CompNodesTrack.cpp src/engine/picture/CompNodesStyle.cpp
    src/engine/picture/CompNodesText3d.cpp src/engine/text3d/Text3d.h src/engine/text3d/Text3d.cpp
    src/engine/picture/CompCamera.h src/engine/picture/CompCamera.cpp
    src/engine/picture/TitleLook.h src/engine/picture/TitleLook.cpp
    src/engine/picture/ShapePaint.h src/engine/picture/ShapePaint.cpp
    src/engine/picture/DrawPaint.h src/engine/picture/DrawPaint.cpp
    src/engine/picture/CodeScene.h src/engine/picture/CodeScene.cpp
    src/engine/picture/CustomEffects.h src/engine/picture/FilterEffect.cpp src/engine/picture/ShaderEffect.cpp
    src/engine/picture/CustomEffectsClip.cpp
    src/core/Masks.h              src/core/Masks.cpp
    src/engine/MaskRaster.h       src/engine/MaskRaster.cpp
    src/engine/picture/CompTrack.h src/engine/picture/CompTrack.cpp
    src/engine/picture/CompNodesCutout.cpp src/engine/picture/CompNodesEcho.cpp src/engine/picture/CompCutout.h src/engine/picture/CompCutout.cpp
    src/engine/picture/CutoutCleanup.h src/engine/picture/CutoutCleanup.cpp
    src/engine/PersonMatte.h src/engine/PersonMatte.cpp
    src/engine/picture/CompEval.h src/engine/picture/CompEval.cpp src/engine/video/Blend.h
    src/engine/picture/ReviewOverlay.h src/engine/picture/ReviewOverlay.cpp
    src/engine/picture/Interpolate.h src/engine/picture/Interpolate.cpp
    src/engine/picture/HitTransitions.h src/engine/picture/HitTransitions.cpp src/engine/picture/ParallelRows.h
    src/engine/picture/Pump.h     src/engine/picture/Pump.cpp
    src/engine/picture/MediaStills.h src/engine/picture/MediaStills.cpp
    src/engine/picture/gpu/Gpu.h  src/engine/picture/gpu/Gpu.cpp
    src/engine/GpuAdapter.h       src/engine/GpuAdapter.cpp
    src/engine/picture/gpu/CompGpu.h src/engine/picture/gpu/CompGpu.cpp
    src/engine/video/Text.h       src/engine/video/Text.cpp
    src/engine/Tracker.h          src/engine/Tracker.cpp
    src/engine/RegionPick.h       src/engine/RegionPick.cpp
    src/engine/TextRegions.h      src/engine/TextRegions.cpp
    src/engine/ReframeAnalysis.h  src/engine/ReframeAnalysis.cpp
    src/engine/KillFeedLines.h    src/engine/KillFeedLines.cpp
    src/engine/BarDetect.h        src/engine/BarDetect.cpp
    src/engine/MotionScan.h       src/engine/MotionScan.cpp
    src/engine/Lumas.h            src/engine/Lumas.cpp
    src/engine/RenderQueue.h      src/engine/RenderQueue.cpp
    src/engine/Snapshot.h         src/engine/Snapshot.cpp
    src/engine/audio/Reader.h     src/engine/audio/Reader.cpp
    src/engine/Licenses.h         src/engine/Licenses.cpp
    src/engine/video/Reader.h     src/engine/video/Reader.cpp
    src/engine/video/Scan.h       src/engine/video/Scan.cpp
    src/engine/video/SourceFacts.h src/engine/video/SourceFacts.cpp src/engine/Parallel.h
    src/engine/video/Hardware.h   src/engine/video/Hardware.cpp
    src/engine/video/Thumbnails.h src/engine/video/Thumbnails.cpp
    src/engine/audio/Mixer.h      src/engine/audio/Mixer.cpp
    src/engine/audio/Retimer.h    src/engine/audio/Retimer.cpp
    src/engine/audio/Stretch.h    src/engine/audio/Stretch.cpp
    src/engine/audio/Device.h     src/engine/audio/Device.cpp
    src/engine/audio/Player.h     src/engine/audio/Player.cpp
    src/engine/audio/Miniaudio.h  src/engine/audio/Miniaudio.cpp
    src/engine/audio/Wait.h       src/engine/audio/Wait.cpp
    src/engine/audio/Capture.h    src/engine/audio/Capture.cpp
    src/engine/audio/DeviceDetail.h

    src/app/Theme.h               src/app/Theme.cpp
    src/app/InputBindings.h       src/app/InputBindings.cpp
    src/app/MainWindow.h          src/app/MainWindow.cpp
    src/app/LaunchArgs.h          src/app/LaunchArgs.cpp
    src/app/PageVisibility.h      src/app/PageVisibility.cpp
    src/app/UiScale.h             src/app/UiScale.cpp
    src/app/MainWindowActions.cpp
    src/app/MainWindowLayout.cpp
    src/app/MainWindowComp.cpp
    src/app/MainWindowStudio.cpp
    src/app/MainWindowDirect.cpp
    src/app/DirectBackend.h src/app/DirectBackend.cpp
    src/app/MainWindowProject.cpp src/app/MainWindowRelink.cpp src/app/MainWindowLive.cpp src/app/MainWindowSettings.cpp
    src/app/SettingsDialog.h src/app/SettingsDialog.cpp
    src/app/SettingsIndex.h src/app/SettingsIndex.cpp src/app/CommandPalette.h src/app/CommandPalette.cpp
    src/app/MainWindowCommands.cpp
    src/app/AiSettings.h src/app/AiSettings.cpp
    src/app/AiSettingsPage.h src/app/AiSettingsPage.cpp
    src/app/TimelineSettingsPage.h src/app/TimelineSettingsPage.cpp
    src/app/JklKeys.h src/app/JklKeys.cpp
    src/app/UpdateCheck.h src/app/UpdateCheck.cpp
    src/app/BugReport.h src/app/BugReport.cpp
    src/app/TourManager.h src/app/TourManager.cpp
    src/app/AiLog.h src/app/AiLog.cpp
    src/app/AiProvider.h src/app/AiProvider.cpp
    src/app/AiClient.h src/app/AiClient.cpp
    src/app/AiContext.h src/app/AiContext.cpp
    src/app/AiKeys.h src/app/AiKeys.cpp
    src/app/PrivacyNotice.h src/app/PrivacyNotice.cpp
    src/app/McpClient.h src/app/McpClient.cpp
    src/app/AiChat.h src/app/AiChat.cpp
    src/app/AiChatPanel.h src/app/AiChatPanel.cpp
    src/app/AiChatVoice.h src/app/AiChatVoice.cpp
    src/app/MainWindowChat.cpp
    src/app/MainWindowRebuild.cpp
    src/app/SessionResume.h src/app/SessionResume.cpp
    src/core/NestedLoop.h src/core/NestedLoop.cpp
    src/app/MainWindowPhone.cpp
    src/app/MainWindowMulticam.cpp src/app/MainWindowExchange.cpp src/app/MainWindowSlideshow.cpp
    src/app/MainWindowAudio.cpp
    src/app/MainWindowReframe.cpp
    src/app/MainWindowScenes.cpp
    src/app/MainWindowSpeakerCuts.cpp
    src/app/MainWindowSubtitleTranslate.cpp
    src/app/MainWindowSubtitleDub.cpp
    src/app/MainWindowNameBlur.cpp
    src/app/MainWindowWatch.cpp
    src/app/MainWindowTours.cpp
    src/app/MainWindowTemplates.cpp
    src/app/MainWindowVoiceover.cpp
    src/app/KeyBindingsDialog.h   src/app/KeyBindingsDialog.cpp
    src/app/KeyTrainer.h          src/app/KeyTrainer.cpp
    src/app/ProjectSettingsDialog.h src/app/ProjectSettingsDialog.cpp
    src/app/ClipSpeedDialog.h src/app/ClipSpeedDialog.cpp
    src/app/FitMusicDialog.h src/app/FitMusicDialog.cpp
    src/app/ToolErrors.h src/app/ToolErrors.cpp
    src/app/ProxyCleanupDialog.h src/app/ProxyCleanupDialog.cpp
    src/app/NormalizeDialog.h src/app/NormalizeDialog.cpp
    src/app/StreamPresetsDialog.h src/app/StreamPresetsDialog.cpp
    src/app/StartTemplatesPage.h src/app/StartTemplatesPage.cpp
    src/app/AiMemoryDialog.h src/app/AiMemoryDialog.cpp
    src/app/RulePacksDialog.h src/app/RulePacksDialog.cpp
    src/app/BrandKitDialog.h src/app/BrandKitDialog.cpp
    src/app/TemplateDialogs.h src/app/TemplateDialogs.cpp
    src/app/DuckingDialog.h src/app/DuckingDialog.cpp
    src/app/MulticamDialog.h src/app/MulticamDialog.cpp
    src/app/SpeakerCutsDialog.h src/app/SpeakerCutsDialog.cpp
    src/app/ExtensionsDialog.h  src/app/ExtensionsDialog.cpp
    src/app/TranscribeDialog.h  src/app/TranscribeDialog.cpp
    src/app/SpeechDialog.h      src/app/SpeechDialog.cpp
    src/app/PasteAttributesDialog.h src/app/PasteAttributesDialog.cpp
    src/app/DesignDialog.h src/app/DesignDialog.cpp
    src/app/EqDialog.h src/app/EqDialog.cpp
    src/app/DynamicsDialog.h src/app/DynamicsDialog.cpp
    src/app/TimelineExportDialog.h src/app/TimelineExportDialog.cpp
    src/app/CollectDialog.h src/app/CollectDialog.cpp
    src/app/SlideshowDialog.h src/app/SlideshowDialog.cpp
    src/app/ContactSheetDialog.h src/app/ContactSheetDialog.cpp
    src/app/FolderWatch.h src/app/FolderWatch.cpp
    src/app/VoiceoverRecorder.h src/app/VoiceoverRecorder.cpp
    src/app/WatchFoldersDialog.h src/app/WatchFoldersDialog.cpp
    src/app/Log.h                 src/app/Log.cpp
    src/app/HangWatch.h           src/app/HangWatch.cpp
    src/app/DisplayLoss.h         src/app/DisplayLoss.cpp
    src/app/CrashReport.h         src/app/CrashReport.cpp

    src/ui/FlowLayout.h           src/ui/FlowLayout.cpp
    src/ui/MediaPool.h            src/ui/MediaPool.cpp
    src/ui/BackgroundJobs.h       src/ui/BackgroundJobs.cpp
    src/ui/ReadingStatus.h        src/ui/ReadingStatus.cpp
    src/ui/ProxyProgress.h        src/ui/ProxyProgress.cpp
    src/ui/TimelineFormatDialog.h src/ui/TimelineFormatDialog.cpp
    src/ui/TrustDialog.h          src/ui/TrustDialog.cpp
    src/ui/TiltTransform.h
    src/ui/EffectsLibrary.h       src/ui/EffectsLibrary.cpp
    src/ui/MediaStorage.h         src/ui/MediaStorage.cpp
    src/ui/PoolFilterButton.h     src/ui/PoolFilterButton.cpp
    src/ui/SmartBinDialog.h       src/ui/SmartBinDialog.cpp
    src/ui/HoverScrub.h           src/ui/HoverScrub.cpp
    src/ui/SearchHitDelegate.h    src/ui/SearchHitDelegate.cpp
    src/ui/WheelGuard.h           src/ui/WheelGuard.cpp
    src/ui/CompactButton.h        src/ui/CompactButton.cpp
    src/ui/ElidedLabel.h
    src/ui/SplitterMemory.h
    src/ui/FileManager.h          src/ui/FileManager.cpp
    src/ui/ScreenAwake.h          src/ui/ScreenAwake.cpp
    src/engine/Bundle.h           src/engine/Bundle.cpp
    src/ui/Viewer.h               src/ui/Viewer.cpp
    src/ui/FullScreenViewer.h     src/ui/FullScreenViewer.cpp
    src/ui/PreviewOutput.h
    src/ui/SecondScreen.h         src/ui/SecondScreen.cpp
    src/ui/ViewerOverlay.h
    src/ui/KeyColorPicker.h       src/ui/KeyColorPicker.cpp
    src/ui/KeyPickWindow.h        src/ui/KeyPickWindow.cpp
    src/ui/WindowOverlay.h        src/ui/WindowOverlay.cpp
    src/ui/ShapeOverlay.h         src/ui/ShapeOverlay.cpp
    src/ui/DrawOverlay.h          src/ui/DrawOverlay.cpp
    src/ui/TourOverlay.h          src/ui/TourOverlay.cpp
    src/ui/comp/CompShared.h      src/ui/comp/CompShared.cpp
    src/ui/comp/CompCanvas.h      src/ui/comp/CompCanvas.cpp
    src/ui/comp/CompLayers.h      src/ui/comp/CompLayers.cpp
    src/ui/comp/CompInspector.h   src/ui/comp/CompInspector.cpp
    src/ui/comp/CompOverlay.h     src/ui/comp/CompOverlay.cpp
    src/ui/comp/CompPage.h        src/ui/comp/CompPage.cpp
    src/ui/studio/StudioPage.h    src/ui/studio/StudioPage.cpp
    src/ui/studio/StudioTracks.h  src/ui/studio/StudioTracks.cpp
    src/ui/studio/StudioMixer.h   src/ui/studio/StudioMixer.cpp
    src/ui/studio/StudioTools.h   src/ui/studio/StudioTools.cpp
    src/ui/direct/DirectPage.h        src/ui/direct/DirectPage.cpp
    src/ui/direct/DirectMaterial.h    src/ui/direct/DirectMaterial.cpp
    src/ui/direct/DirectRecipes.h     src/ui/direct/DirectRecipes.cpp
    src/ui/direct/DirectSuggestions.h src/ui/direct/DirectSuggestions.cpp
    src/ui/direct/DirectText.h        src/ui/direct/DirectText.cpp
    src/ui/direct/DirectThumbs.h      src/ui/direct/DirectThumbs.cpp
    src/ui/direct/DirectWish.h        src/ui/direct/DirectWish.cpp
    src/ui/EqCurve.h              src/ui/EqCurve.cpp
    src/ui/DynCurve.h             src/ui/DynCurve.cpp
    src/ui/MulticamGrid.h         src/ui/MulticamGrid.cpp
    src/ui/MulticamView.h         src/ui/MulticamView.cpp
    src/ui/TrimView.h             src/ui/TrimView.cpp
    src/ui/FrameView.h            src/ui/FrameView.cpp
    src/ui/touch/Touch.h          src/ui/touch/Touch.cpp
    src/ui/touch/TouchGestures.h  src/ui/touch/TouchGestures.cpp
    src/ui/touch/TouchMode.cpp
    src/ui/touch/TouchPhone.cpp
    src/ui/touch/ScrollIndicators.h src/ui/touch/ScrollIndicators.cpp
    src/ui/phone/PhoneShell.cpp
    src/ui/Inspector.h            src/ui/Inspector.cpp
    src/ui/InspectorDetail.h
    src/ui/InspectorSections.cpp
    src/ui/InspectorTitle.cpp
    src/ui/LazyFontBox.cpp
    src/ui/InspectorSlot.cpp
    src/ui/InspectorSpeed.cpp
    src/ui/SlotText.h src/ui/SlotText.cpp
    src/ui/InspectorTransition.cpp
    src/ui/InspectorSubtitles.cpp
    src/ui/ColorPanel.h           src/ui/ColorPanel.cpp
    src/ui/CurveEditor.h          src/ui/CurveEditor.cpp
    src/ui/Scopes.h               src/ui/Scopes.cpp
    src/ui/ScopesPanel.h          src/ui/ScopesPanel.cpp
    src/ui/Mixer.h                src/ui/Mixer.cpp
    src/ui/TranscriptPanel.h      src/ui/TranscriptPanel.cpp
    src/ui/ScrubField.h           src/ui/ScrubField.cpp
    src/ui/DeliverPanel.h         src/ui/DeliverPanel.cpp
    src/ui/RenderQueuePanel.h     src/ui/RenderQueuePanel.cpp
    src/ui/timeline/ViewState.h
    src/ui/timeline/TimelineView.h    src/ui/timeline/TimelineView.cpp
    src/ui/timeline/TimelineCurves.cpp
    src/ui/timeline/TimelinePaint.cpp
    src/ui/timeline/TimelineMouse.cpp
    src/ui/timeline/TimelineNodes.cpp
    src/ui/timeline/TimelineDrop.cpp
    src/ui/timeline/TimelineMenus.cpp
    src/ui/timeline/TimelineSubtitles.cpp
    src/ui/timeline/TimelineStory.cpp
    src/ui/timeline/TimelineMarks.cpp
    src/ui/timeline/TimelineRetime.cpp
    src/ui/timeline/TimelineViewDetail.h
    src/ui/timeline/TimelinePanel.h   src/ui/timeline/TimelinePanel.cpp
    src/ui/timeline/TimelineColors.h
    src/ui/timeline/TimelineOverview.h src/ui/timeline/TimelineOverview.cpp
    src/ui/timeline/ZoomAnchor.h  src/ui/timeline/ZoomAnchor.cpp
    src/ui/timeline/TimelineOptions.h src/ui/timeline/TimelineOptions.cpp
    src/ui/timeline/PlayheadMove.h src/ui/timeline/PlayheadMove.cpp
    src/engine/AnalysisCache.h    src/engine/AnalysisCache.cpp
)

# Per-pixel loops run on every exported frame: full vectorization (GCC/Clang -O2 only vectorizes loops whose length
# is a known multiple of the vector width). OutputColor: 3.5 -> 1.6 ms per 1080p frame.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(src/engine/OutputColor.cpp src/engine/video/Reader.cpp src/engine/BlurFill.cpp
                                src/engine/video/Compose.cpp src/engine/picture/ShapePaint.cpp
                                src/engine/VideoEffects.cpp src/engine/ColorGrade.cpp src/engine/HdrTone.cpp
                                src/engine/RawDevelop.cpp src/engine/LosslessJpeg.cpp
                                src/engine/ColorTransform.cpp PROPERTIES COMPILE_OPTIONS "$<$<NOT:$<CONFIG:Debug>>:-O3>")
endif()

# One dictionary per UI language: a new i18n/<code>.json is picked up by the build and the language menu by itself
file(GLOB SCHNEIDI_I18N RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/i18n/*.json)
qt_add_resources(schneidi_lib "i18n" PREFIX "/" FILES ${SCHNEIDI_I18N})
set(SCHNEIDI_THEMES assets/themes/dark-orange.json assets/themes/midnight.json assets/themes/graphit.json assets/themes/hell.json assets/themes/beige.json)
qt_add_resources(schneidi_lib "themes" PREFIX "/" BASE assets FILES ${SCHNEIDI_THEMES})
# Symbol glyphs as fallback fonts (tools/make_symbol_fonts.py): Android's fonts lack many (boxes); loaded only there
set(SCHNEIDI_SYMBOL_FONTS assets/fonts/schneidi-symbols-a.ttf assets/fonts/schneidi-symbols-b.ttf assets/fonts/schneidi-symbols-c.ttf)
qt_add_resources(schneidi_lib "fonts" PREFIX "/" BASE assets FILES ${SCHNEIDI_SYMBOL_FONTS})
file(GLOB SCHNEIDI_LUTS RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/assets/luts/*.cube) # tools/gen_luts.py
qt_add_resources(schneidi_lib "luts" PREFIX "/" BASE assets FILES ${SCHNEIDI_LUTS})
# Bundled looks: effect presets (LUT + effects) in the preset format of core/Presets, names in core/EffectFolders
file(GLOB SCHNEIDI_LOOKS RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/assets/presets/*.xml)
qt_add_resources(schneidi_lib "presets" PREFIX "/" BASE assets FILES ${SCHNEIDI_LOOKS})
# schneidi's own rule packs (core/RulePacks.h): taste as files to switch on, off by default
file(GLOB SCHNEIDI_RULEPACKS RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/rulepacks/*.md)
qt_add_resources(schneidi_lib "rulepacks" PREFIX "/" FILES ${SCHNEIDI_RULEPACKS})
# Recorded effect sounds (CC0, op 'sfx'): built into the program, so every package and the tests have them
file(GLOB_RECURSE SCHNEIDI_SFX RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/assets/sfx/*)
qt_add_resources(schneidi_lib "sfx" PREFIX "/" BASE assets FILES ${SCHNEIDI_SFX})
# Built-in content templates (core/TemplateLibrary.h): one folder per template, copied into the cache before use
file(GLOB_RECURSE SCHNEIDI_TEMPLATES RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/assets/templates/*)
list(FILTER SCHNEIDI_TEMPLATES EXCLUDE REGEX "(^|/)\\.")
if(SCHNEIDI_TEMPLATES)
    qt_add_resources(schneidi_lib "templates" PREFIX "/" BASE assets FILES ${SCHNEIDI_TEMPLATES})
endif()
# Built-in compositing recipes (core/CompRecipes.h): one JSON per recipe, read from the resources
file(GLOB SCHNEIDI_COMP_RECIPES RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/assets/comp/*.json)
qt_add_resources(schneidi_lib "comp" PREFIX "/" BASE assets FILES ${SCHNEIDI_COMP_RECIPES})
# In-app tours (core/Tours.h): one JSON per tour
file(GLOB SCHNEIDI_TOURS RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/assets/tours/*.json)
qt_add_resources(schneidi_lib "tours" PREFIX "/" BASE assets FILES ${SCHNEIDI_TOURS})
# Code clips (engine/picture/CodeScene.h): the helpers of the scripts and the scene a new clip starts with
qt_add_resources(schneidi_lib "codeclip" PREFIX "/" BASE assets FILES assets/codeclip/prelude.js assets/codeclip/starter.js)
target_include_directories(schneidi_lib PUBLIC src)
# SYSTEM: no warnings from the (possibly bundled) third-party header
target_include_directories(schneidi_lib SYSTEM PRIVATE ${MINIAUDIO_INCLUDE_DIR})
target_link_libraries(schneidi_lib PUBLIC Qt6::Widgets Qt6::Network PkgConfig::FFMPEG
                      Threads::Threads ${CMAKE_DL_LIBS})
target_link_libraries(schneidi_lib PRIVATE rnnoise)
# Custom effect "ffmpeg_filter" (0.19, engine/picture/FilterEffect.cpp): libavfilter is optional. Found by pkg-config
# (Debian libavfilter-dev; the bundled LGPL FFmpeg of packaging/ has it), or given by hand with
# SCHNEIDI_AVFILTER_INCLUDE_DIR + SCHNEIDI_AVFILTER_LIBRARY (headers of the same FFmpeg version as the other libraries).
# Without it the effect says "not available in this build" and interlaced pictures stay woven (engine/video/Deinterlace:
# bwdif/yadif). Only FilterEffect.cpp and Deinterlace.cpp see the define and headers (the rest of the build keeps its
# flags and compiler cache).
option(SCHNEIDI_AVFILTER "FFmpeg filter chains as an effect (needs libavfilter)" ON)
set(SCHNEIDI_AVFILTER_INCLUDE_DIR "" CACHE PATH "libavfilter headers (when pkg-config does not find libavfilter)")
set(SCHNEIDI_AVFILTER_LIBRARY "" CACHE FILEPATH "libavfilter library (when pkg-config does not find libavfilter)")
if(SCHNEIDI_AVFILTER)
    pkg_check_modules(AVFILTER QUIET IMPORTED_TARGET libavfilter)
    if(AVFILTER_FOUND)
        target_link_libraries(schneidi_lib PRIVATE PkgConfig::AVFILTER)
        set_property(SOURCE src/engine/picture/FilterEffect.cpp src/engine/video/Deinterlace.cpp APPEND PROPERTY
                     COMPILE_DEFINITIONS SCHNEIDI_HAVE_AVFILTER)
        message(STATUS "FFmpeg filter effect: libavfilter ${AVFILTER_VERSION}")
    elseif(SCHNEIDI_AVFILTER_INCLUDE_DIR AND SCHNEIDI_AVFILTER_LIBRARY)
        target_link_libraries(schneidi_lib PRIVATE ${SCHNEIDI_AVFILTER_LIBRARY})
        set_property(SOURCE src/engine/picture/FilterEffect.cpp src/engine/video/Deinterlace.cpp APPEND PROPERTY
                     COMPILE_DEFINITIONS SCHNEIDI_HAVE_AVFILTER)
        set_property(SOURCE src/engine/picture/FilterEffect.cpp src/engine/video/Deinterlace.cpp APPEND PROPERTY
                     INCLUDE_DIRECTORIES
                     ${SCHNEIDI_AVFILTER_INCLUDE_DIR})
        message(STATUS "FFmpeg filter effect: libavfilter ${SCHNEIDI_AVFILTER_LIBRARY}")
    else()
        message(STATUS "FFmpeg filter effect: not available (no libavfilter; Debian: libavfilter-dev)")
    endif()
endif()
# Code clips (0.30, engine/picture/CodeScene.cpp): Qt's JavaScript engine is optional (Debian: qt6-declarative-dev).
# Without it a code clip stays in the project, shows a placeholder and op 'code' says why.
# ON: with Qt6Qml when it is there; REQUIRED: configure fails without it (schneidi's own packages); OFF: never.
set(SCHNEIDI_CODE_CLIPS ON CACHE STRING "Code clips: pictures drawn by a script, needs Qt6Qml (ON, REQUIRED, OFF)")
set_property(CACHE SCHNEIDI_CODE_CLIPS PROPERTY STRINGS ON REQUIRED OFF)
if(SCHNEIDI_CODE_CLIPS)
    find_package(Qt6 QUIET COMPONENTS Qml)
    if(SCHNEIDI_CODE_CLIPS STREQUAL "REQUIRED" AND NOT TARGET Qt6::Qml)
        message(FATAL_ERROR "SCHNEIDI_CODE_CLIPS=REQUIRED: Qt6Qml not found (Debian: qt6-declarative-dev, Arch: "
                            "qt6-declarative, MSYS2: mingw-w64-ucrt-x86_64-qt6-declarative)")
    endif()
    if(TARGET Qt6::Qml)
        target_sources(schneidi_lib PRIVATE src/engine/picture/CodeCanvas.cpp src/engine/picture/CodeCanvas.h)
        target_link_libraries(schneidi_lib PRIVATE Qt6::Qml)
        target_compile_definitions(schneidi_lib PRIVATE SCHNEIDI_HAVE_QML)
        message(STATUS "Code clips: Qt6Qml ${Qt6Qml_VERSION}")
    else()
        message(STATUS "Code clips: not available (no Qt6Qml; Debian: qt6-declarative-dev)")
    endif()
endif()
if(TARGET Qt6::DBus)
    target_link_libraries(schneidi_lib PUBLIC Qt6::DBus)
    target_compile_definitions(schneidi_lib PRIVATE SCHNEIDI_HAVE_DBUS)
endif()
# GPU viewer (ui/FrameView) through Qt RHI: needs the RHI headers, which Qt counts as private API (Debian:
# qt6-base-private-dev; MSYS2/Qt installers ship them). Without them the viewer draws with QPainter only. The shaders
# are baked into .qsb files in the repo (tools/bake_shaders.sh), so Qt Shader Tools are not needed to build.
option(SCHNEIDI_RHI "GPU viewer through Qt RHI (falls back to QPainter at runtime)" ON)
if(SCHNEIDI_RHI)
    if(NOT TARGET Qt6::GuiPrivate)
        find_package(Qt6 QUIET COMPONENTS GuiPrivate)
    endif()
    if(TARGET Qt6::GuiPrivate)
        # Qt6::GuiPrivate exists even without the private headers (Debian), naming include folders that are not
        # there - a test compile with it fails at configure time. Only test when they exist.
        get_target_property(_gui_private_dirs Qt6::GuiPrivate INTERFACE_INCLUDE_DIRECTORIES)
        set(_gui_private_ok ON)
        foreach(_dir IN LISTS _gui_private_dirs)
            # entries look like $<$<BOOL:...>:/usr/include/.../QtGui/6.8.2>: the path inside
            string(REGEX REPLACE "^\\$<\\$<BOOL:.*>>:(.*)>$" "\\1" _path "${_dir}")
            if(NOT _path STREQUAL "" AND NOT _path MATCHES "^\\$<" AND NOT EXISTS "${_path}")
                set(_gui_private_ok OFF)
            endif()
        endforeach()
    endif()
    if(TARGET Qt6::GuiPrivate AND _gui_private_ok)
        # Test whether rhi/qrhi.h is there
        include(CheckIncludeFileCXX)
        set(CMAKE_REQUIRED_LIBRARIES Qt6::GuiPrivate)
        set(CMAKE_REQUIRED_QUIET ON)
        check_include_file_cxx(rhi/qrhi.h SCHNEIDI_QRHI_HEADER)
        unset(CMAKE_REQUIRED_LIBRARIES)
        unset(CMAKE_REQUIRED_QUIET)
    endif()
    if(SCHNEIDI_QRHI_HEADER)
        target_sources(schneidi_lib PRIVATE src/ui/FrameViewRhi.h src/ui/FrameViewRhi.cpp)
        target_link_libraries(schneidi_lib PRIVATE Qt6::GuiPrivate)
        target_compile_definitions(schneidi_lib PRIVATE SCHNEIDI_HAVE_RHI)
        qt_add_resources(schneidi_lib "shaders" PREFIX "/" BASE src/ui
                         FILES src/ui/shaders/frameview.vert.qsb src/ui/shaders/frameview.frag.qsb)
        # Picture engine on the GPU (engine/picture/gpu); without RHI it compiles to the CPU-only stub
        qt_add_resources(schneidi_lib "picture_shaders" PREFIX "/picture-shaders" BASE src/engine/picture/shaders
                         FILES src/engine/picture/shaders/quad.vert.qsb src/engine/picture/shaders/layer.frag.qsb
                               src/engine/picture/shaders/mix.frag.qsb src/engine/picture/shaders/toyuv.frag.qsb
                               src/engine/picture/shaders/merge.frag.qsb src/engine/picture/shaders/mask.frag.qsb
                               src/engine/picture/shaders/key.frag.qsb src/engine/picture/shaders/blur.frag.qsb
                               src/engine/picture/shaders/smear.frag.qsb)
        message(STATUS "GPU viewer: Qt RHI")
    else()
        message(STATUS "GPU viewer: off (no Qt RHI headers - install qt6-base-private-dev); QPainter only")
    endif()
endif()
if(WIN32)
    target_link_libraries(schneidi_lib PUBLIC advapi32) # Credential Manager: the AI chat's key (app/AiKeys.cpp)
    target_link_libraries(schneidi_lib PUBLIC ole32) # COM on the voice-over's input thread (app/VoiceoverRecorder.cpp)
    target_link_libraries(schneidi_lib PUBLIC dxgi) # choosing the graphics card (engine/GpuAdapter.cpp)
endif()
# Third-party code: its warnings are not ours
set_source_files_properties(src/engine/audio/Miniaudio.cpp PROPERTIES COMPILE_OPTIONS "-w")

if(ANDROID)
    # Android app (packaging/android, docs/dev/android.md): the program is a shared library that Qt's Java activity
    # loads; the `apk` target packs it with Qt and the FFmpeg libraries of packaging/android/build-ffmpeg-android.sh
    qt_policy(SET QTP0002 NEW)
    qt_add_executable(schneidi src/main.cpp) # (finalized at the end of this file by Qt)
    set(_schneidi_android_libs "")
    foreach(_lib IN LISTS FFMPEG_LINK_LIBRARIES AVFILTER_LINK_LIBRARIES)
        if(_lib MATCHES "\\.so$")
            list(APPEND _schneidi_android_libs ${_lib})
        endif()
    endforeach()
    list(REMOVE_DUPLICATES _schneidi_android_libs)
    # Android 15 draws apps that target SDK 35 under the system bars (edge to edge); only Qt 6.9+ reports the safe
    # areas that keep the window out of them, older Qt targets 34
    if(Qt6_VERSION VERSION_LESS 6.9)
        set(_schneidi_target_sdk 34)
    else()
        set(_schneidi_target_sdk 35)
    endif()
    find_package(Qt6 REQUIRED COMPONENTS CorePrivate) # (the media permission: QtAndroidPrivate::requestPermission)
    target_link_libraries(schneidi_lib PRIVATE Qt6::CorePrivate)
    # Qt's own texts (Cancel, Save, a text field's menu) in the UI languages: an APK has no Qt translations folder,
    # they go into the resources (core/I18n.cpp looks in :/qt-translations; ~2.4 MB)
    set(_qt_tr_dir "${QT6_INSTALL_PREFIX}/${QT6_INSTALL_TRANSLATIONS}")
    set(_qt_tr "")
    foreach(_l de es fr it ja ko nl pl pt_BR ru tr uk zh_CN)
        if(EXISTS "${_qt_tr_dir}/qtbase_${_l}.qm")
            list(APPEND _qt_tr "${_qt_tr_dir}/qtbase_${_l}.qm")
        endif()
    endforeach()
    if(_qt_tr)
        qt_add_resources(schneidi_lib "qt_translations" PREFIX "/qt-translations" BASE "${_qt_tr_dir}" FILES ${_qt_tr})
    endif()
    set_target_properties(schneidi PROPERTIES
        QT_ANDROID_PACKAGE_SOURCE_DIR ${PROJECT_SOURCE_DIR}/packaging/android/app
        QT_ANDROID_EXTRA_LIBS "${_schneidi_android_libs}"
        QT_ANDROID_VERSION_NAME ${SCHNEIDI_NEXT_VERSION}
        QT_ANDROID_TARGET_SDK_VERSION ${_schneidi_target_sdk})
else()
    add_executable(schneidi src/main.cpp)
endif()
target_include_directories(schneidi PRIVATE ${CMAKE_BINARY_DIR}/generated)
add_dependencies(schneidi schneidi_buildinfo)
target_link_libraries(schneidi PRIVATE schneidi_lib schneidi_cli_lib) # live connection (cli/Live.h)

# Command line + MCP server (no window): for scripts and AIs, see src/cli/main.cpp
add_library(schneidi_cli_lib ${SCHNEIDI_LIB_TYPE}
    src/cli/Commands.h src/cli/Commands.cpp src/cli/CommandsDetail.h src/cli/CommandsProject.cpp
    src/cli/RenderReview.cpp
    src/cli/CommandsWatch.cpp src/cli/CommandsShort.cpp src/cli/CommandsBrand.cpp src/cli/CommandsMemory.cpp src/cli/CommandsTemplate.cpp
    src/cli/EditOps.cpp src/cli/EditOpsTimelines.cpp src/cli/EditOpsLook.cpp
    src/cli/EditOpsAudio.cpp src/cli/EditOpsEdit.cpp src/cli/EditOpsSlideshow.cpp src/cli/EditOpsMulticam.cpp
    src/cli/EditOpsStory.cpp src/cli/EditOpsMusic.cpp src/cli/EditOpsSfx.cpp src/cli/EditOpsTalk.cpp
    src/cli/EditOpsTemplate.cpp src/cli/EditOpsComp.cpp src/cli/EditOpsShape.cpp src/cli/EditOpsDraw.cpp src/cli/EditOpsCode.cpp
    src/cli/EditOpsCutout.cpp src/cli/EditOpsPauses.cpp src/cli/EditOpsStoryboard.cpp
    src/cli/AnalysisDetail.h src/cli/Analysis.cpp src/cli/AnalysisAudio.cpp src/cli/AnalysisVideo.cpp src/cli/AnalysisPicture.cpp
    src/cli/AnalysisKillFeed.cpp
    src/cli/AnalysisHighlights.cpp src/cli/AnalysisCheck.cpp src/cli/AnalysisOverview.cpp src/cli/AnalysisBeats.cpp
    src/cli/CommandsIndex.cpp
    src/cli/CommandsDirect.cpp src/cli/DirectMoments.cpp src/cli/DirectDetail.h
    src/cli/DirectBackendReal.h src/cli/DirectBackendReal.cpp src/cli/DirectRecipesTalk.cpp
    src/cli/Exchange.cpp
    src/cli/Mcp.h      src/cli/Mcp.cpp
    src/cli/Sandbox.h  src/cli/Sandbox.cpp
    src/cli/Http.h     src/cli/Http.cpp
    src/cli/Serve.h    src/cli/Serve.cpp src/cli/ServeDetail.h src/cli/ServeFiles.cpp
    src/cli/ServeJobs.h src/cli/ServeJobs.cpp
    src/cli/Live.h     src/cli/Live.cpp
    src/cli/Guide.h    src/cli/Guide.cpp
    src/cli/ToolText.h src/cli/ToolText.cpp
    src/cli/Setup.h    src/cli/Setup.cpp
    src/cli/LiveBackground.cpp
    src/cli/EditOpsMusicBed.cpp)
target_link_libraries(schneidi_cli_lib PUBLIC schneidi_lib)
# The Claude skill of the repo is the editing guide of every AI (cli/Guide.h): `guide` tool, setup, app chat
file(GLOB_RECURSE SCHNEIDI_SKILL RELATIVE ${PROJECT_SOURCE_DIR} CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/skills/schneidi/*.md)
qt_add_resources(schneidi_cli_lib "skill" PREFIX "/" BASE skills FILES ${SCHNEIDI_SKILL})
add_executable(schneidi-cli src/cli/main.cpp)
target_include_directories(schneidi-cli PRIVATE ${CMAKE_BINARY_DIR}/generated)
add_dependencies(schneidi-cli schneidi_buildinfo)
if(SCHNEIDI_LIB_TYPE STREQUAL "SHARED" AND TARGET schneidi)
    # Building only the CLI renews the library both share. An app left from before has another idea of how big the
    # library's classes are (MainWindow lies on main()'s stack) and crashes at its start, so it is built along.
    add_dependencies(schneidi-cli schneidi)
endif()
target_link_libraries(schneidi-cli PRIVATE schneidi_cli_lib)
if(WIN32)
    target_link_libraries(schneidi-cli PRIVATE shell32) # main.cpp: CommandLineToArgvW
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # engine/video/Hardware.cpp: its setpriority() must also be the one the GPU driver's decoder library calls
    foreach(exe schneidi schneidi-cli)
        target_link_options(${exe} PRIVATE "LINKER:--export-dynamic-symbol=setpriority")
    endforeach()
endif()

if(WIN32)
    set_target_properties(schneidi PROPERTIES WIN32_EXECUTABLE ON)
    # Icon and version resource (Explorer details; virus scanners trust an unsigned program without one less)
    foreach(exe schneidi schneidi-cli)
        set(SCHNEIDI_RC_NAME ${exe})
        set(SCHNEIDI_RC_FILE ${exe}.exe)
        if(exe STREQUAL "schneidi")
            set(SCHNEIDI_RC_DESCRIPTION "schneidi video editor")
            # (Qt takes IDI_ICON1 as the window icon too)
            set(SCHNEIDI_RC_ICON "IDI_ICON1 ICON \"${CMAKE_SOURCE_DIR}/assets/schneidi.ico\"")
        else()
            set(SCHNEIDI_RC_DESCRIPTION "schneidi command line")
            set(SCHNEIDI_RC_ICON "")
        endif()
        configure_file(packaging/windows/version.rc.in ${CMAKE_BINARY_DIR}/${exe}-version.rc @ONLY)
        target_sources(${exe} PRIVATE ${CMAKE_BINARY_DIR}/${exe}-version.rc)
    endforeach()
endif()

# Installation (Paketierung: AppImage unter Linux, später Programmordner unter Windows, siehe README.md)
include(GNUInstallDirs)
if(NOT ANDROID) # (Android: the `apk` target packs the app)
    install(TARGETS schneidi schneidi-cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
endif()
if(SCHNEIDI_SHARED_LIBS)
    # Installed shared build (rare: a developer's `cmake --install`): the libraries go into a private folder that
    # the programs find relative to themselves
    install(TARGETS schneidi_lib schneidi_cli_lib LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/schneidi)
    set_target_properties(schneidi schneidi-cli PROPERTIES
        INSTALL_RPATH "$ORIGIN/../${CMAKE_INSTALL_LIBDIR}/schneidi")
endif()
if(UNIX AND NOT APPLE)
    install(FILES packaging/linux/schneidi.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    install(FILES assets/schneidi.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
    install(FILES packaging/linux/io.github.OnkelTheorie.schneidi.metainfo.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
    # Debian policy: /usr/share/doc/<package>/copyright (DEP-5) and changelog.gz
    set(SCHNEIDI_MAINTAINER "schneidi project <324913804+OnkelTheorie@users.noreply.github.com>")
    set(SCHNEIDI_HOMEPAGE "https://github.com/OnkelTheorie/schneidi")
    configure_file(packaging/linux/copyright.in ${CMAKE_BINARY_DIR}/packaging/copyright @ONLY)
    # Honors SOURCE_DATE_EPOCH for reproducible packages
    string(TIMESTAMP SCHNEIDI_CHANGELOG_DATE "%a, %d %b %Y %H:%M:%S +0000" UTC)
    configure_file(packaging/linux/changelog.in ${CMAKE_BINARY_DIR}/packaging/changelog @ONLY)
    file(ARCHIVE_CREATE OUTPUT ${CMAKE_BINARY_DIR}/packaging/changelog.gz
        PATHS ${CMAKE_BINARY_DIR}/packaging/changelog FORMAT raw COMPRESSION GZip)
    install(FILES ${CMAKE_BINARY_DIR}/packaging/copyright ${CMAKE_BINARY_DIR}/packaging/changelog.gz
        DESTINATION ${CMAKE_INSTALL_DOCDIR})
endif()

# Debian package (slim, system libraries instead of bundling), from a Release build folder of its own (static programs):
#   cmake -S . -B build-deb -G Ninja -DCMAKE_BUILD_TYPE=Release -DSCHNEIDI_CODE_CLIPS=REQUIRED && cmake --build build-deb && cpack --config build-deb/CPackConfig.cmake -G DEB
# Output into dist/ (gitignored). dpkg-shlibdeps finds the dependencies from the binaries.
if(UNIX AND NOT APPLE)
    set(CPACK_GENERATOR "DEB")
    set(CPACK_PACKAGE_NAME "schneidi")
    set(CPACK_PACKAGE_VERSION ${PROJECT_VERSION})
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Fast, lightweight video editor that AI can drive")
    set(CPACK_PACKAGE_CONTACT "${SCHNEIDI_MAINTAINER}")
    set(CPACK_DEBIAN_PACKAGE_HOMEPAGE "${SCHNEIDI_HOMEPAGE}")
    set(CPACK_PACKAGE_FILE_NAME "schneidi_${PROJECT_VERSION}_amd64")
    set(CPACK_STRIP_FILES ON)
    set(CPACK_PACKAGE_DIRECTORY "${CMAKE_BINARY_DIR}")
    set(CPACK_OUTPUT_FILE_PREFIX "${PROJECT_SOURCE_DIR}/dist")
    set(CPACK_DEBIAN_PACKAGE_SECTION "video")
    set(CPACK_DEBIAN_PACKAGE_SHLIBDEPS ON)
    set(CPACK_DEBIAN_PACKAGE_ARCHITECTURE "amd64")
    # miniaudio (own audio engine) opens ALSA/PulseAudio with dlopen, invisible to shlibdeps.
    set(CPACK_DEBIAN_PACKAGE_DEPENDS "libasound2t64 | libasound2")
    # Hardware decoding on AMD/Intel (VAAPI) loads the driver at runtime; NVIDIA comes with its driver (CUDA)
    set(CPACK_DEBIAN_PACKAGE_RECOMMENDS "ffmpeg, libpulse0, mesa-va-drivers | va-driver, qt6-shader-baker")
    if(SCHNEIDI_SHARED_LIBS)
        message(WARNING "SCHNEIDI_SHARED_LIBS is on: a package from this build folder would ship libschneidi_*.so - "
                        "package from a Release build folder (see the comment above)")
    endif()
    include(CPack)
endif()

# Automatische Tests (CTest): cmake -DSCHNEIDI_TESTS=ON, siehe README.md
option(SCHNEIDI_TESTS "Tests bauen" OFF)
if(SCHNEIDI_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
if(SCHNEIDI_FUZZ)
    add_subdirectory(tests/fuzz)
endif()

# Own H.264 encoder (s264, in the app as the experimental export format "s264"): the prototype tool, build with `cmake --build build --target h264-proto`
add_executable(h264-proto EXCLUDE_FROM_ALL
    tools/h264proto/main.cpp
    src/engine/encoder/h264/Cavlc.cpp
    src/engine/encoder/h264/H264Encoder.cpp
    src/engine/encoder/h264/H264Cabac.cpp
    src/engine/encoder/h264/Lookahead.cpp)
target_include_directories(h264-proto PRIVATE ${CMAKE_SOURCE_DIR}/src)
# The encoder's inner loops gain from -O3 over the dev builds' -O2 (app and tool alike)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(src/engine/encoder/h264/H264Encoder.cpp src/engine/encoder/h264/Cavlc.cpp
        src/engine/encoder/h264/H264Cabac.cpp src/engine/encoder/h264/Lookahead.cpp PROPERTIES COMPILE_OPTIONS "-O3")
endif()
find_package(Threads REQUIRED)
target_link_libraries(h264-proto PRIVATE Threads::Threads)
# The encoder's floating-point cost decisions must not be contracted into fused multiply-adds (AArch64, x86 with
# -march=haswell or later): the stream would differ between platforms. Simd.h says so by pragma too.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set_property(SOURCE src/engine/encoder/h264/H264Encoder.cpp src/engine/encoder/h264/Lookahead.cpp
                        src/engine/encoder/h264/H264Cabac.cpp src/engine/encoder/h264/Cavlc.cpp
                 APPEND PROPERTY COMPILE_OPTIONS "-ffp-contract=off")
endif()
if(MINGW)
    # The encoder's AVX2 kernels keep __m256i on the stack; MinGW GCC does not align the stack to 32 bytes (GCC PR
    # 54412), so aligned spills could crash: the assembler turns aligned vector moves into unaligned ones. Applies to
    # every target that compiles these files (h264-proto, schneidi_lib, tests).
    set_property(SOURCE src/engine/encoder/h264/H264Encoder.cpp src/engine/encoder/h264/Lookahead.cpp
                        src/engine/encoder/h264/H264Cabac.cpp src/engine/encoder/h264/Cavlc.cpp
                        src/engine/picture/HitTransitions.cpp # (its AVX2 rows likewise)
                 APPEND PROPERTY COMPILE_OPTIONS "-Wa,-muse-unaligned-vector-move")
endif()

# The encoder a second time, compiled for x86-64-v3 (AVX2, BMI2, ...: about 8 % fewer instructions, 4-5 % fewer cycles),
# chosen at run time by Encoder/FirstPass where the CPU has these (H264Encoder.h: EncoderAlt); same streams. The four
# files become one object file whose symbols are all local except the two entry points, so nothing compiled for the newer
# CPUs (the encoder's own functions, but also the standard library's templates and inline functions these files
# instantiate) can be picked by the linker for code that runs on every CPU. x86-64 Linux with GCC or Clang and
# binutils' objcopy only; everywhere else, and with -DSCHNEIDI_S264_V3=OFF, the one build for every CPU is all there is.
option(SCHNEIDI_S264_V3 "s264: second build of the encoder for x86-64-v3 CPUs, picked at run time" ON)
set(SCHNEIDI_S264_V3_OBJECT "")
# The object must not hold code that runs at load (DevEnv.h: S264_DEV) nor LTO intermediate code; the build checks
# both after making it (cmake/S264V3Check.cmake, also the test s264_v3_object).
if(SCHNEIDI_S264_V3 AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$"
   AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    include(CheckCXXCompilerFlag)
    include(CheckLinkerFlag)
    check_cxx_compiler_flag("-march=x86-64-v3" SCHNEIDI_HAVE_MARCH_V3)
    # The one-object link (-r --force-group-allocation) needs GNU ld, whatever the compiler would pick by default
    check_linker_flag(CXX "-fuse-ld=bfd" SCHNEIDI_HAVE_LD_BFD)
    if(NOT CMAKE_OBJCOPY OR NOT CMAKE_READELF OR NOT CMAKE_NM)
        message(STATUS "s264: no x86-64-v3 build (objcopy, readelf or nm not found) - one build for every CPU")
    elseif(NOT SCHNEIDI_HAVE_LD_BFD)
        message(STATUS "s264: no x86-64-v3 build (GNU ld, -fuse-ld=bfd, not available) - one build for every CPU")
    elseif(NOT SCHNEIDI_HAVE_MARCH_V3)
        message(STATUS "s264: no x86-64-v3 build (the compiler lacks -march=x86-64-v3) - one build for every CPU")
    else()
        add_library(s264_v3_objects OBJECT EXCLUDE_FROM_ALL
            src/engine/encoder/h264/Cavlc.cpp src/engine/encoder/h264/H264Encoder.cpp
            src/engine/encoder/h264/H264Cabac.cpp src/engine/encoder/h264/Lookahead.cpp)
        target_include_directories(s264_v3_objects PRIVATE ${CMAKE_SOURCE_DIR}/src)
        target_compile_definitions(s264_v3_objects PRIVATE SCHNEIDI_S264_V3_BUILD)
        # Real machine code in the object, also where a distribution builds with -flto: LTO would leave compiler IR
        # whose code the final link generates without -march=x86-64-v3, and with symbols objcopy cannot localise
        target_compile_options(s264_v3_objects PRIVATE -march=x86-64-v3 -fno-lto)
        set_target_properties(s264_v3_objects PROPERTIES INTERPROCEDURAL_OPTIMIZATION OFF AUTOMOC OFF AUTOUIC OFF AUTORCC OFF)
        if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
            # Static variables of inline functions as weak symbols (objcopy cannot make GNU "unique" ones local)
            target_compile_options(s264_v3_objects PRIVATE -fno-gnu-unique)
        endif()
        set_target_properties(s264_v3_objects PROPERTIES POSITION_INDEPENDENT_CODE ON)
        set(SCHNEIDI_S264_V3_OBJECT ${CMAKE_BINARY_DIR}/s264_v3.o)
        # One relocatable object without section groups (a group whose name is local would still be merged with the
        # other build's group of the same name), then every symbol but the entry points local
        add_custom_command(OUTPUT ${SCHNEIDI_S264_V3_OBJECT}
            COMMAND ${CMAKE_CXX_COMPILER} -fuse-ld=bfd -fno-lto -r -nostdlib -Wl,--force-group-allocation
                    -o ${CMAKE_BINARY_DIR}/s264_v3_all.o $<TARGET_OBJECTS:s264_v3_objects>
            COMMAND ${CMAKE_OBJCOPY} --keep-global-symbol=schneidi_s264_v3_encoder
                    --keep-global-symbol=schneidi_s264_v3_first_pass ${CMAKE_BINARY_DIR}/s264_v3_all.o ${SCHNEIDI_S264_V3_OBJECT}
            COMMAND ${CMAKE_COMMAND} -DOBJ=${SCHNEIDI_S264_V3_OBJECT} -DREADELF=${CMAKE_READELF} -DNM=${CMAKE_NM}
                    -DREMOVE_ON_FAIL=ON -P ${CMAKE_SOURCE_DIR}/cmake/S264V3Check.cmake
            DEPENDS s264_v3_objects $<TARGET_OBJECTS:s264_v3_objects> ${CMAKE_SOURCE_DIR}/cmake/S264V3Check.cmake
            COMMAND_EXPAND_LISTS VERBATIM
            COMMENT "s264: x86-64-v3 build of the encoder as one object with local symbols")
        set_source_files_properties(${SCHNEIDI_S264_V3_OBJECT} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
        # The encoder's sources ask for the entry points only with this definition (and never in the v3 build itself)
        set_property(SOURCE src/engine/encoder/h264/H264Encoder.cpp APPEND PROPERTY COMPILE_DEFINITIONS
                     $<$<NOT:$<STREQUAL:$<TARGET_PROPERTY:NAME>,s264_v3_objects>>:SCHNEIDI_S264_HAVE_V3>)
        target_sources(h264-proto PRIVATE ${SCHNEIDI_S264_V3_OBJECT})
        target_sources(schneidi_lib PRIVATE ${SCHNEIDI_S264_V3_OBJECT})
        if(SCHNEIDI_TESTS)
            add_test(NAME s264_v3_object COMMAND ${CMAKE_COMMAND} -DOBJ=${SCHNEIDI_S264_V3_OBJECT}
                     -DREADELF=${CMAKE_READELF} -DNM=${CMAKE_NM} -P ${CMAKE_SOURCE_DIR}/cmake/S264V3Check.cmake)
        endif()
        message(STATUS "s264: second build for x86-64-v3, picked at run time")
    endif()
endif()
