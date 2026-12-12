// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Lossless JPEG (ITU-T T.81 process 14, SOF3) as DNG files use it for raw strips and tiles.
//
// Why our own: FFmpeg's tiff decoder refuses the files of today's phones (Apple ProRAW, Samsung: 3-sample 12/14-bit
// LinearRaw, "bpp=36 not supported") and returns other cameras' mosaic with a shifted pattern (pink pictures).
//
// Safety: every read is bounds-checked, the output size is limited by the caller before anything is allocated. A
// damaged stream gives nullopt, never a partly filled picture.

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

namespace LosslessJpeg {

struct Picture {
    int width = 0;      // samples per line and component
    int height = 0;
    int components = 0; // 1..4, interleaved in `samples`
    int precision = 0;  // bits per sample, 2..16
    std::vector<uint16_t> samples; // height * width * components
};

// True if the data starts as a JPEG whose frame header is SOF3 (a lossy JPEG is something for other decoders)
bool isLossless(const uint8_t* data, size_t size);

// Decodes one stream. maxSamples: refuse frames with more samples than this (width * height * components).
std::optional<Picture> decode(const uint8_t* data, size_t size, size_t maxSamples);

} // namespace LosslessJpeg
