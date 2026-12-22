#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace oldbox {

// Straight-alpha RGBA image used by the scan preprocessor and the launcher.
struct Image {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> rgba;
    [[nodiscard]] bool empty() const {
        return width <= 0 || height <= 0 || rgba.size() != std::size_t(width) * std::size_t(height) * 4;
    }
};

std::optional<Image> load_image_file(const std::string& path, std::string* error = nullptr);
bool save_png_file(const std::string& path, const Image& image, std::string* error = nullptr);
bool save_jpeg_file(const std::string& path, const Image& image, int quality = 90, std::string* error = nullptr);
[[nodiscard]] Image scale_to_fit(const Image& image, int max_dimension);

// Estimate the rotation correction (degrees, clockwise in image coordinates)
// of a scan from the dominant straight text/edge orientation.  When
// restrict_to_disc is true only the label area of the given disc is used.
[[nodiscard]] float estimate_skew_angle(const Image& image, float center_x, float center_y,
                                        float radius, bool restrict_to_disc);

struct DiscScanResult {
    Image image;                 // square RGBA, outside the disc is transparent
    float angle_deg = 0.0f;      // applied correction
    float center_x = 0.0f;       // fitted circle in source pixels
    float center_y = 0.0f;
    float radius = 0.0f;
    bool circle_found = false;
    bool clipped = false;        // the scan cut off part of the disc
    bool restored = false;       // missing pixels were filled from another part
};

struct CoverScanResult {
    Image image;
    float angle_deg = 0.0f;
};

// Preprocess a disc scan: detect the disc, rotate the label around its centre
// (auto-detected unless rotation_deg is supplied), reconstruct parts clipped
// by the scan border from the opposite side of the disc, and make everything
// outside the disc transparent.
DiscScanResult process_disc_scan(const Image& source, std::optional<float> rotation_deg = std::nullopt);

// Preprocess a cover or back-cover scan: rotate it around its centre so the
// text/edges are horizontal and crop to the largest inscribed rectangle of the
// original aspect ratio.  Pass 0 to skip the rotation.
CoverScanResult process_cover_scan(const Image& source, std::optional<float> rotation_deg = std::nullopt);

// Fetchable overview of the circle detector for diagnostics and tests.
struct DiscCircle {
    float center_x = 0.0f;
    float center_y = 0.0f;
    float radius = 0.0f;
    bool found = false;
};
[[nodiscard]] DiscCircle detect_disc_circle(const Image& image);

} // namespace oldbox
