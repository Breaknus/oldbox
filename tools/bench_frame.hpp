#pragma once

#include "video.hpp"

namespace oldbox::bench {

struct ImageFingerprint {
    int width;
    int height;
    u64 hash;

    bool operator==(const ImageFingerprint&) const = default;
};

// One multiply per XRGB8888 word, matching the earlier OldBox measurement
// convention. Padding at the end of a row is not part of the image.
inline ImageFingerprint fingerprint(VideoFrame frame) {
    if (!frame.valid() || frame.stride < frame.width)
        throw Error("no valid display frame");
    u64 hash = 14695981039346656037ull;
    for (int y = 0; y < frame.height; ++y) {
        const u32* row = frame.pixels + std::size_t(y) * std::size_t(frame.stride);
        for (int x = 0; x < frame.width; ++x)
            hash = (hash ^ row[x]) * 1099511628211ull;
    }
    return {frame.width, frame.height, hash};
}

} // namespace oldbox::bench
