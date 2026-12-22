#include "scan_process.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace oldbox {
namespace {

constexpr float kPi = 3.14159265358979323846f;

float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

Image make_image(int width, int height) {
    Image img;
    img.width = width;
    img.height = height;
    img.rgba.assign(std::size_t(width) * std::size_t(height) * 4, 0);
    return img;
}

float luminance(const std::uint8_t* p) {
    return 0.299f * p[0] + 0.587f * p[1] + 0.114f * p[2];
}

// Bilinear RGBA sample.  Returns false when (x,y) is outside the image, which
// the disc restoration uses to detect a clipped edge.
bool sample_rgba(const Image& img, float x, float y, float out[4]) {
    if (x < 0.0f || y < 0.0f || x > float(img.width - 1) || y > float(img.height - 1)) return false;
    const int x0 = int(std::floor(x));
    const int y0 = int(std::floor(y));
    const int x1 = std::min(x0 + 1, img.width - 1);
    const int y1 = std::min(y0 + 1, img.height - 1);
    const float fx = x - float(x0);
    const float fy = y - float(y0);
    const std::uint8_t* p00 = &img.rgba[(std::size_t(y0) * img.width + x0) * 4];
    const std::uint8_t* p10 = &img.rgba[(std::size_t(y0) * img.width + x1) * 4];
    const std::uint8_t* p01 = &img.rgba[(std::size_t(y1) * img.width + x0) * 4];
    const std::uint8_t* p11 = &img.rgba[(std::size_t(y1) * img.width + x1) * 4];
    for (int c = 0; c < 4; ++c) {
        const float top = p00[c] * (1.0f - fx) + p10[c] * fx;
        const float bottom = p01[c] * (1.0f - fx) + p11[c] * fx;
        out[c] = top * (1.0f - fy) + bottom * fy;
    }
    return true;
}

std::vector<float> gray_plane(const Image& img) {
    std::vector<float> gray(std::size_t(img.width) * std::size_t(img.height));
    for (int y = 0; y < img.height; ++y)
        for (int x = 0; x < img.width; ++x) {
            const std::size_t i = (std::size_t(y) * img.width + x) * 4;
            // Composite transparent pixels over the average scan background so
            // a processed disc scan fed back into the detector stays sane.
            const float a = img.rgba[i + 3] / 255.0f;
            const float bg = 220.0f;
            const float r = img.rgba[i] * a + bg * (1.0f - a);
            const float g = img.rgba[i + 1] * a + bg * (1.0f - a);
            const float b = img.rgba[i + 2] * a + bg * (1.0f - a);
            gray[std::size_t(y) * img.width + x] = 0.299f * r + 0.587f * g + 0.114f * b;
        }
    return gray;
}

void sobel(const std::vector<float>& gray, int w, int h, std::vector<float>& gx, std::vector<float>& gy) {
    gx.assign(std::size_t(w) * h, 0.0f);
    gy.assign(std::size_t(w) * h, 0.0f);
    auto at = [&](int x, int y) {
        x = std::clamp(x, 0, w - 1);
        y = std::clamp(y, 0, h - 1);
        return gray[std::size_t(y) * w + x];
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const float tl = at(x - 1, y - 1), tc = at(x, y - 1), tr = at(x + 1, y - 1);
            const float ml = at(x - 1, y), mr = at(x + 1, y);
            const float bl = at(x - 1, y + 1), bc = at(x, y + 1), br = at(x + 1, y + 1);
            gx[std::size_t(y) * w + x] = (tr + 2.0f * mr + br) - (tl + 2.0f * ml + bl);
            gy[std::size_t(y) * w + x] = (bl + 2.0f * bc + br) - (tl + 2.0f * tc + tr);
        }
}

// Box sums of an arbitrary plane using an integral image.
void box_sums(const std::vector<float>& src, int w, int h, int radius, std::vector<float>& out) {
    const int iw = w + 1;
    std::vector<double> integral(std::size_t(iw) * (h + 1), 0.0);
    for (int y = 0; y < h; ++y) {
        double row = 0.0;
        for (int x = 0; x < w; ++x) {
            row += src[std::size_t(y) * w + x];
            integral[std::size_t(y + 1) * iw + (x + 1)] = integral[std::size_t(y) * iw + (x + 1)] + row;
        }
    }
    out.assign(std::size_t(w) * h, 0.0f);
    for (int y = 0; y < h; ++y) {
        const int y0 = std::max(0, y - radius), y1 = std::min(h, y + radius + 1);
        for (int x = 0; x < w; ++x) {
            const int x0 = std::max(0, x - radius), x1 = std::min(w, x + radius + 1);
            const double sum = integral[std::size_t(y1) * iw + x1] - integral[std::size_t(y0) * iw + x1]
                             - integral[std::size_t(y1) * iw + x0] + integral[std::size_t(y0) * iw + x0];
            out[std::size_t(y) * w + x] = float(sum);
        }
    }
}

struct Point {
    float x = 0.0f, y = 0.0f, weight = 1.0f;
};

// Algebraic (Kasa) circle fit: x^2+y^2 = 2*cx*x + 2*cy*y + (r^2-cx^2-cy^2).
DiscCircle fit_circle(const std::vector<Point>& points) {
    DiscCircle circle;
    if (points.size() < 8) return circle;
    double sxx = 0, sxy = 0, syy = 0, sx = 0, sy = 0, sn = 0;
    double sxz = 0, syz = 0, sz = 0;
    for (const Point& p : points) {
        const double w = std::max(1e-3, double(p.weight));
        const double x = p.x, y = p.y;
        const double z = x * x + y * y;
        sn += w; sx += w * x; sy += w * y;
        sxx += w * x * x; sxy += w * x * y; syy += w * y * y;
        sxz += w * x * z; syz += w * y * z; sz += w * z;
    }
    // Solve [sxx sxy sx; sxy syy sy; sx sy sn] * [A B C]^T = [sxz syz sz]^T
    // for x^2+y^2 = A*x + B*y + C, so the centre is (A/2, B/2) and
    // r^2 = C + (A^2+B^2)/4.
    double m[3][3] = {{sxx, sxy, sx}, {sxy, syy, sy}, {sx, sy, sn}};
    double b[3] = {sxz, syz, sz};
    auto det3 = [](double a[3][3]) {
        return a[0][0] * (a[1][1] * a[2][2] - a[1][2] * a[2][1])
             - a[0][1] * (a[1][0] * a[2][2] - a[1][2] * a[2][0])
             + a[0][2] * (a[1][0] * a[2][1] - a[1][1] * a[2][0]);
    };
    const double d = det3(m);
    if (std::fabs(d) < 1e-9) return circle;
    auto replace_col = [&](int col) {
        double t[3][3];
        std::memcpy(t, m, sizeof(m));
        for (int i = 0; i < 3; ++i) t[i][col] = b[i];
        return det3(t);
    };
    const double a = replace_col(0) / d;
    const double bb = replace_col(1) / d;
    const double c = replace_col(2) / d;
    const double r2 = c + (a * a + bb * bb) * 0.25;
    if (r2 <= 0) return circle;
    circle.center_x = float(a * 0.5);
    circle.center_y = float(bb * 0.5);
    circle.radius = float(std::sqrt(r2));
    circle.found = std::isfinite(circle.center_x) && std::isfinite(circle.center_y) &&
                   std::isfinite(circle.radius) && circle.radius > 1.0f;
    return circle;
}

DiscCircle refine_circle(std::vector<Point> points, DiscCircle guess, float tolerance_frac) {
    for (int iter = 0; iter < 4; ++iter) {
        const float tol = std::max(1.2f, guess.radius * tolerance_frac);
        std::vector<Point> inliers;
        inliers.reserve(points.size());
        for (const Point& p : points) {
            const float dx = p.x - guess.center_x, dy = p.y - guess.center_y;
            const float dist = std::sqrt(dx * dx + dy * dy);
            if (std::fabs(dist - guess.radius) <= tol) inliers.push_back(p);
        }
        if (inliers.size() < 16) break;
        DiscCircle next = fit_circle(inliers);
        if (!next.found) break;
        if (std::fabs(next.radius - guess.radius) < 0.02f && std::fabs(next.center_x - guess.center_x) < 0.02f) {
            guess = next;
            break;
        }
        guess = next;
    }
    return guess;
}

bool has_meaningful_alpha(const Image& img) {
    std::size_t transparent = 0;
    const std::size_t count = std::size_t(img.width) * std::size_t(img.height);
    for (std::size_t i = 0; i < count; ++i)
        if (img.rgba[i * 4 + 3] < 250) ++transparent;
    return transparent * 50 > count; // more than 2% transparent pixels
}

// Fit the circle to the boundary of the alpha mask of an already processed
// scan (or to a colour mask as a fallback).
DiscCircle circle_from_alpha_boundary(const Image& img) {
    std::vector<Point> points;
    auto opaque = [&](int x, int y) {
        return x >= 0 && y >= 0 && x < img.width && y < img.height &&
               img.rgba[(std::size_t(y) * img.width + x) * 4 + 3] >= 128;
    };
    for (int y = 1; y + 1 < img.height; ++y)
        for (int x = 1; x + 1 < img.width; ++x) {
            if (!opaque(x, y)) continue;
            if (opaque(x - 1, y) && opaque(x + 1, y) && opaque(x, y - 1) && opaque(x, y + 1)) continue;
            points.push_back({float(x), float(y), 1.0f});
        }
    if (points.size() < 32) return {};
    DiscCircle c = fit_circle(points);
    if (!c.found) return {};
    return refine_circle(points, c, 0.02f);
}

// Majority colour of the brightest corner patch: scan beds are usually light,
// while some scanners add a dark border at one or two corners.
std::array<float, 3> estimate_background(const Image& img) {
    const int patch = std::max(4, std::min(img.width, img.height) / 40);
    std::array<std::array<float, 3>, 4> corners{};
    const std::array<std::pair<int, int>, 4> origins = {{{0, 0},
                                                         {img.width - patch, 0},
                                                         {0, img.height - patch},
                                                         {img.width - patch, img.height - patch}}};
    float best_lum = -1.0f;
    std::array<float, 3> best{220, 220, 220};
    for (int c = 0; c < 4; ++c) {
        float sum[3] = {0, 0, 0};
        int n = 0;
        for (int y = origins[c].second; y < origins[c].second + patch; ++y)
            for (int x = origins[c].first; x < origins[c].first + patch; ++x) {
                const std::size_t i = (std::size_t(y) * img.width + x) * 4;
                const float lum = luminance(&img.rgba[i]);
                sum[0] += img.rgba[i] * lum;
                sum[1] += img.rgba[i + 1] * lum;
                sum[2] += img.rgba[i + 2] * lum;
                ++n;
            }
        float wsum = 0;
        for (int y = origins[c].second; y < origins[c].second + patch; ++y)
            for (int x = origins[c].first; x < origins[c].first + patch; ++x)
                wsum += luminance(&img.rgba[(std::size_t(y) * img.width + x) * 4]);
        const float lum = wsum / float(n);
        if (lum > best_lum) {
            best_lum = lum;
            // Weighted brightness hides the darker edges; use the mean of the
            // brightest half of the patch instead.
            std::vector<float> lums;
            lums.reserve(std::size_t(n));
            for (int y = origins[c].second; y < origins[c].second + patch; ++y)
                for (int x = origins[c].first; x < origins[c].first + patch; ++x)
                    lums.push_back(luminance(&img.rgba[(std::size_t(y) * img.width + x) * 4]));
            std::sort(lums.begin(), lums.end());
            const float threshold = lums[lums.size() / 2];
            float acc[3] = {0, 0, 0};
            int cnt = 0;
            for (int y = origins[c].second; y < origins[c].second + patch; ++y)
                for (int x = origins[c].first; x < origins[c].first + patch; ++x) {
                    const std::size_t i = (std::size_t(y) * img.width + x) * 4;
                    if (luminance(&img.rgba[i]) >= threshold) {
                        acc[0] += img.rgba[i];
                        acc[1] += img.rgba[i + 1];
                        acc[2] += img.rgba[i + 2];
                        ++cnt;
                    }
                }
            if (cnt > 0) best = {acc[0] / cnt, acc[1] / cnt, acc[2] / cnt};
            (void)sum;
        }
    }
    return best;
}

DiscCircle circle_from_background(const Image& img) {
    const std::array<float, 3> bg = estimate_background(img);
    const float threshold = 28.0f * 28.0f;
    std::vector<Point> points;
    // Row/column extremes of the foreground mask are boundary points of the
    // disc.  Points touching the image border are dropped: a clipped arc is
    // not on the rim.
    for (int y = 2; y + 2 < img.height; ++y) {
        int first = -1, last = -1;
        for (int x = 2; x + 2 < img.width; ++x) {
            const std::size_t i = (std::size_t(y) * img.width + x) * 4;
            const float dr = img.rgba[i] - bg[0], dg = img.rgba[i + 1] - bg[1], db = img.rgba[i + 2] - bg[2];
            if (dr * dr + dg * dg + db * db > threshold) {
                if (first < 0) first = x;
                last = x;
            }
        }
        if (first > 3) points.push_back({float(first), float(y), 1.0f});
        if (last > 0 && last < img.width - 4) points.push_back({float(last), float(y), 1.0f});
    }
    for (int x = 2; x + 2 < img.width; ++x) {
        int first = -1, last = -1;
        for (int y = 2; y + 2 < img.height; ++y) {
            const std::size_t i = (std::size_t(y) * img.width + x) * 4;
            const float dr = img.rgba[i] - bg[0], dg = img.rgba[i + 1] - bg[1], db = img.rgba[i + 2] - bg[2];
            if (dr * dr + dg * dg + db * db > threshold) {
                if (first < 0) first = y;
                last = y;
            }
        }
        if (first > 3) points.push_back({float(x), float(first), 1.0f});
        if (last > 0 && last < img.height - 4) points.push_back({float(x), float(last), 1.0f});
    }
    if (points.size() < 32) return {};
    DiscCircle c = fit_circle(points);
    if (!c.found) return {};
    // Prune outliers with a couple of rounds of robust fitting.
    for (int iter = 0; iter < 5; ++iter) {
        std::vector<Point> inliers;
        for (const Point& p : points) {
            const float dx = p.x - c.center_x, dy = p.y - c.center_y;
            if (std::fabs(std::sqrt(dx * dx + dy * dy) - c.radius) < 0.012f * c.radius + 2.0f) inliers.push_back(p);
        }
        if (inliers.size() < 24) break;
        const DiscCircle next = fit_circle(inliers);
        if (!next.found) break;
        c = next;
        points = std::move(inliers);
    }
    return c;
}

DiscCircle detect_circle_in_plane(const Image& plane, bool allow_alpha) {
    if (plane.width < 16 || plane.height < 16) return {};
    if (allow_alpha && has_meaningful_alpha(plane)) {
        DiscCircle c = circle_from_alpha_boundary(plane);
        if (c.found) return c;
    }
    const int w = plane.width, h = plane.height;
    std::vector<float> gray = gray_plane(plane);
    std::vector<float> gx, gy;
    sobel(gray, w, h, gx, gy);
    std::vector<float> mag(std::size_t(w) * h);
    for (std::size_t i = 0; i < mag.size(); ++i) mag[i] = std::hypot(gx[i], gy[i]);

    auto sample_mag = [&](float x, float y) -> float {
        if (x < 0 || y < 0 || x > w - 1 || y > h - 1) return 0.0f;
        const int x0 = int(x), y0 = int(y);
        const int x1 = std::min(x0 + 1, w - 1), y1 = std::min(y0 + 1, h - 1);
        const float fx = x - x0, fy = y - y0;
        const float a = mag[std::size_t(y0) * w + x0] * (1 - fx) + mag[std::size_t(y0) * w + x1] * fx;
        const float b = mag[std::size_t(y1) * w + x0] * (1 - fx) + mag[std::size_t(y1) * w + x1] * fx;
        return a * (1 - fy) + b * fy;
    };

    std::vector<Point> edges;
    edges.reserve(50000);
    for (int y = 3; y + 3 < h; ++y)
        for (int x = 3; x + 3 < w; ++x) {
            const std::size_t i = std::size_t(y) * w + x;
            const float m = mag[i];
            if (m < 28.0f) continue;
            const float dx = gx[i] / m, dy = gy[i] / m;
            if (m < sample_mag(x + dx, y + dy) || m < sample_mag(x - dx, y - dy)) continue;
            edges.push_back({float(x), float(y), std::min(m, 200.0f) / 50.0f});
        }
    if (edges.size() < 64) return {};
    // Keep Hough voting bounded on very noisy scans.
    const std::size_t stride = edges.size() > 60000 ? edges.size() / 60000 + 1 : 1;
    std::vector<Point> edge_sample;
    edge_sample.reserve(edges.size() / stride + 1);
    for (std::size_t i = 0; i < edges.size(); i += stride) edge_sample.push_back(edges[i]);

    const float max_dim = float(std::max(w, h));
    const float min_dim = float(std::min(w, h));
    const float r_min = std::max(20.0f, 0.28f * min_dim);
    const float r_max = std::min(0.75f * max_dim, 0.62f * max_dim);
    std::vector<float> center_votes(std::size_t(w) * h, 0.0f);
    for (const Point& e : edge_sample) {
        const std::size_t i = (std::size_t(int(e.y)) * w + int(e.x));
        const float m = mag[i];
        const float dx = gx[i] / m, dy = gy[i] / m;
        for (float r = r_min; r <= r_max; r += 2.0f) {
            const int x1 = int(std::lround(e.x - r * dx));
            const int y1 = int(std::lround(e.y - r * dy));
            const int x2 = int(std::lround(e.x + r * dx));
            const int y2 = int(std::lround(e.y + r * dy));
            if (x1 >= 0 && y1 >= 0 && x1 < w && y1 < h) center_votes[std::size_t(y1) * w + x1] += e.weight;
            if (x2 >= 0 && y2 >= 0 && x2 < w && y2 < h) center_votes[std::size_t(y2) * w + x2] += e.weight;
        }
    }
    // 3x3 smoothing of the centre accumulator.
    std::vector<float> smoothed(std::size_t(w) * h, 0.0f);
    box_sums(center_votes, w, h, 2, smoothed);

    // Top local maxima of the smoothed centre accumulator.
    struct Candidate { float x, y, votes; };
    std::vector<Candidate> candidates;
    for (int y = 6; y + 6 < h; ++y)
        for (int x = 6; x + 6 < w; ++x) {
            const float v = smoothed[std::size_t(y) * w + x];
            if (v <= 0) continue;
            bool peak = true;
            for (int dy = -4; dy <= 4 && peak; ++dy)
                for (int dx = -4; dx <= 4; ++dx)
                    if (smoothed[std::size_t(y + dy) * w + x + dx] > v) peak = false;
            if (peak) candidates.push_back({float(x), float(y), v});
        }
    if (candidates.empty()) return {};
    std::sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.votes > b.votes; });
    if (candidates.size() > 8) candidates.resize(8);

    DiscCircle best;
    float best_score = 0.0f;
    for (const Candidate& cand : candidates) {
        const int hist_size = int(r_max) + 8;
        std::vector<float> hist(hist_size, 0.0f);
        for (const Point& e : edges) {
            const float dx = e.x - cand.x, dy = e.y - cand.y;
            const float d = std::sqrt(dx * dx + dy * dy);
            if (d < r_min - 4.0f || d > r_max + 4.0f) continue;
            const int bin = int(std::lround(d));
            if (bin >= 0 && bin < hist_size) hist[bin] += 1.0f;
        }
        std::vector<float> smooth(hist_size, 0.0f);
        for (int i = 0; i < hist_size; ++i) {
            float sum = 0.0f;
            int n = 0;
            for (int k = -2; k <= 2; ++k) {
                if (i + k >= 0 && i + k < hist_size) { sum += hist[i + k]; ++n; }
            }
            smooth[i] = sum / float(n);
        }
        float peak = 0.0f;
        int peak_bin = 0;
        for (int i = 1; i + 1 < hist_size; ++i) {
            if (smooth[i] >= smooth[i - 1] && smooth[i] >= smooth[i + 1] && smooth[i] > peak) {
                peak = smooth[i];
                peak_bin = i;
            }
        }
        if (peak <= 0.0f) continue;
        // Prefer the outermost strong peak: the physical rim, not a printed
        // circle inside the label.
        int chosen = peak_bin;
        for (int i = hist_size - 2; i >= 1; --i) {
            if (smooth[i] >= smooth[i - 1] && smooth[i] >= smooth[i + 1] && smooth[i] >= 0.45f * peak) {
                chosen = i;
                break;
            }
        }
        const float score = peak;
        if (score > best_score) {
            best_score = score;
            best.found = true;
            best.center_x = cand.x;
            best.center_y = cand.y;
            best.radius = float(chosen);
        }
    }
    if (!best.found) return {};

    // Least-squares refinement on the inliers around the selected circle.
    std::vector<Point> inliers;
    for (const Point& e : edges) {
        const float dx = e.x - best.center_x, dy = e.y - best.center_y;
        const float d = std::sqrt(dx * dx + dy * dy);
        if (std::fabs(d - best.radius) < 3.5f) inliers.push_back(e);
    }
    if (inliers.size() >= 16) {
        DiscCircle refined = refine_circle(inliers, best, 0.012f);
        if (refined.found) best = refined;
    }
    if (best.radius < r_min * 0.6f || best.radius > r_max * 1.2f) return {};
    return best;
}

float estimate_skew_impl(const Image& source, float center_x, float center_y, float radius, bool disc) {
    if (source.width < 32 || source.height < 32) return 0.0f;
    const Image det = scale_to_fit(source, 800);
    const int w = det.width, h = det.height;
    std::vector<float> gray = gray_plane(det);
    std::vector<float> gx, gy;
    sobel(gray, w, h, gx, gy);
    std::vector<float> jxx(std::size_t(w) * h), jyy(std::size_t(w) * h), jxy(std::size_t(w) * h);
    for (std::size_t i = 0; i < jxx.size(); ++i) {
        jxx[i] = gx[i] * gx[i];
        jyy[i] = gy[i] * gy[i];
        jxy[i] = gx[i] * gy[i];
    }
    std::vector<float> sxx, syy, sxy;
    box_sums(jxx, w, h, 3, sxx);
    box_sums(jyy, w, h, 3, syy);
    box_sums(jxy, w, h, 3, sxy);

    const float sx = float(w) / float(source.width);
    const float sy = float(h) / float(source.height);
    const float dcx = center_x * sx, dcy = center_y * sy;
    const float dr = radius * 0.5f * (sx + sy);
    std::vector<float> weights(std::size_t(w) * h, 0.0f);
    std::vector<float> values;
    values.reserve(std::size_t(w) * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const std::size_t i = std::size_t(y) * w + x;
            if (disc) {
                const float dx = float(x) - dcx, dy = float(y) - dcy;
                const float rr = std::sqrt(dx * dx + dy * dy);
                if (rr < 0.18f * dr || rr > 0.90f * dr) continue;
            }
            const float mag = std::hypot(gx[i], gy[i]);
            const float jsum = sxx[i] + syy[i] + 1e-6f;
            const float coh = std::sqrt((sxx[i] - syy[i]) * (sxx[i] - syy[i]) + 4.0f * sxy[i] * sxy[i]) / jsum;
            const float weight = mag * coh;
            if (weight <= 0.0f) continue;
            weights[i] = weight;
            values.push_back(weight);
        }
    if (values.size() < 100) return 0.0f;
    const std::size_t k = values.size() * 80 / 100;
    std::nth_element(values.begin(), values.begin() + k, values.end());
    const float threshold = values[k];

    constexpr int kMinAngle = -30;
    constexpr int kMaxAngle = 30;
    constexpr float kStep = 0.5f;
    const int bins = int((kMaxAngle - kMinAngle) / kStep) + 1;
    std::vector<double> hist(bins, 0.0);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const std::size_t i = std::size_t(y) * w + x;
            if (weights[i] <= threshold) continue;
            double o = std::atan2(2.0 * double(sxy[i]), double(sxx[i] - syy[i])) * 0.5 * 180.0 / kPi; // gradient orientation
            o = std::fmod(o, 90.0);
            if (o < 0) o += 90.0;
            if (o > 45.0) o -= 90.0;
            const float correction = float(-o);
            if (correction < kMinAngle || correction > kMaxAngle) continue;
            const int bin = int(std::lround((correction - kMinAngle) / kStep));
            if (bin >= 0 && bin < bins) hist[bin] += weights[i];
        }
    std::vector<double> smooth(bins, 0.0);
    for (int i = 0; i < bins; ++i) {
        double sum = 0.0;
        int n = 0;
        for (int kk = -2; kk <= 2; ++kk) {
            if (i + kk >= 0 && i + kk < bins) { sum += hist[i + kk]; ++n; }
        }
        smooth[i] = sum / std::max(1, n);
    }
    int best_bin = 0;
    for (int i = 1; i < bins; ++i)
        if (smooth[i] > smooth[best_bin]) best_bin = i;
    std::vector<double> sorted = smooth;
    std::sort(sorted.begin(), sorted.end());
    const double median = sorted[sorted.size() / 2];
    const double peak = smooth[best_bin];
    if (peak <= 1e-9 || peak / (median + 1e-9) < 2.0) return 0.0f;
    // Quadratic interpolation around the peak for sub-bin precision.
    float angle = kMinAngle + best_bin * kStep;
    if (best_bin > 0 && best_bin + 1 < bins) {
        const double a = smooth[best_bin - 1], b = smooth[best_bin], c = smooth[best_bin + 1];
        const double denom = a - 2 * b + c;
        if (std::fabs(denom) > 1e-12) {
            const double delta = 0.5 * (a - c) / denom;
            if (std::fabs(delta) <= 1.0) angle += float(delta * kStep);
        }
    }
    if (std::fabs(angle) < 0.2f) return 0.0f;
    return angle;
}

} // namespace

std::optional<Image> load_image_file(const std::string& path, std::string* error) {
    int w = 0, h = 0, channels = 0;
    stbi_uc* pixels = stbi_load(path.c_str(), &w, &h, &channels, 4);
    if (!pixels) {
        if (error) *error = "cannot load image " + path + ": " + (stbi_failure_reason() ? stbi_failure_reason() : "unknown");
        return std::nullopt;
    }
    Image image = make_image(w, h);
    std::memcpy(image.rgba.data(), pixels, image.rgba.size());
    stbi_image_free(pixels);
    return image;
}

bool save_png_file(const std::string& path, const Image& image, std::string* error) {
    if (image.empty()) {
        if (error) *error = "empty image";
        return false;
    }
    if (!stbi_write_png(path.c_str(), image.width, image.height, 4, image.rgba.data(), image.width * 4)) {
        if (error) *error = "cannot write " + path;
        return false;
    }
    return true;
}

bool save_jpeg_file(const std::string& path, const Image& image, int quality, std::string* error) {
    if (image.empty()) {
        if (error) *error = "empty image";
        return false;
    }
    std::vector<std::uint8_t> rgb(std::size_t(image.width) * image.height * 3);
    for (std::size_t i = 0; i < std::size_t(image.width) * image.height; ++i) {
        const float a = image.rgba[i * 4 + 3] / 255.0f;
        for (int c = 0; c < 3; ++c) {
            const float v = image.rgba[i * 4 + c] * a + 28.0f * (1.0f - a);
            rgb[i * 3 + c] = std::uint8_t(clampf(v + 0.5f, 0.0f, 255.0f));
        }
    }
    if (!stbi_write_jpg(path.c_str(), image.width, image.height, 3, rgb.data(), quality)) {
        if (error) *error = "cannot write " + path;
        return false;
    }
    return true;
}

Image scale_to_fit(const Image& image, int max_dimension) {
    if (image.empty() || max_dimension <= 0) return {};
    const int longest = std::max(image.width, image.height);
    if (longest <= max_dimension) return image;
    const float scale = float(max_dimension) / float(longest);
    const int nw = std::max(1, int(std::lround(image.width * scale)));
    const int nh = std::max(1, int(std::lround(image.height * scale)));
    Image out = make_image(nw, nh);
    const float step_x = float(image.width) / float(nw);
    const float step_y = float(image.height) / float(nh);
    // 4x4 supersampling with a bilinear sample gives a clean area-like
    // downscale without needing another resize library.
    constexpr int kSamples = 4;
    float acc[4];
    for (int y = 0; y < nh; ++y) {
        for (int x = 0; x < nw; ++x) {
            std::fill(std::begin(acc), std::end(acc), 0.0f);
            for (int syi = 0; syi < kSamples; ++syi) {
                const float sy = (y + (syi + 0.5f) / kSamples) * step_y - 0.5f;
                for (int sxi = 0; sxi < kSamples; ++sxi) {
                    const float sx = (x + (sxi + 0.5f) / kSamples) * step_x - 0.5f;
                    const float cx = clampf(sx, 0.0f, float(image.width - 1));
                    const float cy = clampf(sy, 0.0f, float(image.height - 1));
                    const int x0 = int(cx), y0 = int(cy);
                    const int x1 = std::min(x0 + 1, image.width - 1), y1 = std::min(y0 + 1, image.height - 1);
                    const float fx = cx - x0, fy = cy - y0;
                    const std::uint8_t* p00 = &image.rgba[(std::size_t(y0) * image.width + x0) * 4];
                    const std::uint8_t* p10 = &image.rgba[(std::size_t(y0) * image.width + x1) * 4];
                    const std::uint8_t* p01 = &image.rgba[(std::size_t(y1) * image.width + x0) * 4];
                    const std::uint8_t* p11 = &image.rgba[(std::size_t(y1) * image.width + x1) * 4];
                    for (int c = 0; c < 4; ++c) {
                        const float top = p00[c] * (1.0f - fx) + p10[c] * fx;
                        const float bottom = p01[c] * (1.0f - fx) + p11[c] * fx;
                        acc[c] += top * (1.0f - fy) + bottom * fy;
                    }
                }
            }
            std::uint8_t* dst = &out.rgba[(std::size_t(y) * nw + x) * 4];
            for (int c = 0; c < 4; ++c) dst[c] = std::uint8_t(clampf(acc[c] / float(kSamples * kSamples) + 0.5f, 0.0f, 255.0f));
        }
    }
    return out;
}

float estimate_skew_angle(const Image& image, float center_x, float center_y, float radius, bool restrict_to_disc) {
    return estimate_skew_impl(image, center_x, center_y, radius, restrict_to_disc);
}

DiscCircle detect_disc_circle(const Image& image) {
    if (image.empty()) return {};
    const Image det = scale_to_fit(image, 700);
    DiscCircle c = detect_circle_in_plane(det, true);
    if (c.found) {
        const float sx = float(image.width) / float(det.width);
        const float sy = float(image.height) / float(det.height);
        c.center_x *= sx;
        c.center_y *= sy;
        c.radius *= 0.5f * (sx + sy);
        return c;
    }
    // Fallbacks: background-colour boundary, then a centered guess.
    c = circle_from_background(det);
    if (c.found) {
        const float sx = float(image.width) / float(det.width);
        const float sy = float(image.height) / float(det.height);
        c.center_x *= sx;
        c.center_y *= sy;
        c.radius *= 0.5f * (sx + sy);
        return c;
    }
    if (!has_meaningful_alpha(det)) {
        c.center_x = image.width * 0.5f;
        c.center_y = image.height * 0.5f;
        c.radius = std::min(image.width, image.height) * 0.46f;
        c.found = false;
    }
    return c;
}

DiscScanResult process_disc_scan(const Image& source, std::optional<float> rotation_deg) {
    DiscScanResult result;
    if (source.empty()) return result;
    DiscCircle circle = detect_disc_circle(source);
    result.circle_found = circle.found;
    result.center_x = circle.center_x;
    result.center_y = circle.center_y;
    result.radius = circle.radius;
    if (circle.radius <= 0.0f) return result;

    float angle = rotation_deg.value_or(estimate_skew_angle(source, circle.center_x, circle.center_y, circle.radius, true));
    angle = clampf(angle, -45.0f, 45.0f);
    result.angle_deg = angle;
    result.clipped = circle.center_x - circle.radius < 0.0f || circle.center_y - circle.radius < 0.0f ||
                     circle.center_x + circle.radius > float(source.width - 1) ||
                     circle.center_y + circle.radius > float(source.height - 1);

    const float margin = std::max(4.0f, circle.radius * 0.008f);
    const int size = int(std::ceil((circle.radius + margin) * 2.0f));
    result.image = make_image(size, size);
    const float out_cx = size * 0.5f, out_cy = size * 0.5f;
    const float rad = angle * kPi / 180.0f;
    const float cs = std::cos(rad), sn = std::sin(rad);
    const float R = circle.radius;
    unsigned long long restored_pixels = 0;

    auto try_sample = [&](float sx, float sy, float out[4]) {
        return sample_rgba(source, sx, sy, out);
    };

    for (int y = 0; y < size; ++y) {
        for (int x = 0; x < size; ++x) {
            const float vx = float(x) + 0.5f - out_cx;
            const float vy = float(y) + 0.5f - out_cy;
            const float dist = std::sqrt(vx * vx + vy * vy);
            const float mask = clampf(R + 0.5f - dist, 0.0f, 1.0f);
            if (mask <= 0.0f) continue;
            // Inverse of the correction rotation (output = R(angle) * source).
            const float svx = cs * vx + sn * vy;
            const float svy = -sn * vx + cs * vy;
            const float sx = circle.center_x + svx;
            const float sy = circle.center_y + svy;
            float px[4] = {0, 0, 0, 0};
            bool ok = try_sample(sx, sy, px);
            if (!ok) {
                // Restore clipped parts from the opposite side of the disc.
                const float ox = 2.0f * circle.center_x - sx;
                const float oy = 2.0f * circle.center_y - sy;
                ok = try_sample(ox, oy, px);
                if (!ok) {
                    // A deeper cut: try 90/270 degree rotations and mirrors.
                    const float dx = sx - circle.center_x, dy = sy - circle.center_y;
                    ok = try_sample(circle.center_x - dy, circle.center_y + dx, px) ||
                         try_sample(circle.center_x + dy, circle.center_y - dx, px) ||
                         try_sample(2.0f * circle.center_x - sx, sy, px) ||
                         try_sample(sx, 2.0f * circle.center_y - sy, px);
                }
                if (ok) ++restored_pixels;
            }
            if (!ok) continue;
            std::uint8_t* dst = &result.image.rgba[(std::size_t(y) * size + x) * 4];
            dst[0] = std::uint8_t(clampf(px[0] + 0.5f, 0.0f, 255.0f));
            dst[1] = std::uint8_t(clampf(px[1] + 0.5f, 0.0f, 255.0f));
            dst[2] = std::uint8_t(clampf(px[2] + 0.5f, 0.0f, 255.0f));
            dst[3] = std::uint8_t(clampf(px[3] * mask + 0.5f, 0.0f, 255.0f));
        }
    }
    result.restored = restored_pixels > 0;
    return result;
}

CoverScanResult process_cover_scan(const Image& source, std::optional<float> rotation_deg) {
    CoverScanResult result;
    if (source.empty()) return result;
    float angle = rotation_deg.value_or(estimate_skew_angle(source, 0.0f, 0.0f, 0.0f, false));
    angle = clampf(angle, -30.0f, 30.0f);
    result.angle_deg = angle;
    if (std::fabs(angle) < 0.03f) {
        result.image = source;
        return result;
    }
    const float rad = angle * kPi / 180.0f;
    const float cs = std::cos(rad), sn = std::sin(rad);
    const float acos = std::fabs(cs), asin = std::fabs(sn);
    const float aspect = float(source.width) / float(source.height);
    const float h2 = std::min(float(source.width) / (aspect * acos + asin),
                              float(source.height) / (aspect * asin + acos));
    const int out_w = std::max(1, int(std::floor(aspect * h2)));
    const int out_h = std::max(1, int(std::floor(h2)));
    result.image = make_image(out_w, out_h);
    const float scx = source.width * 0.5f, scy = source.height * 0.5f;
    const float ocx = out_w * 0.5f, ocy = out_h * 0.5f;
    for (int y = 0; y < out_h; ++y) {
        for (int x = 0; x < out_w; ++x) {
            const float vx = float(x) + 0.5f - ocx;
            const float vy = float(y) + 0.5f - ocy;
            const float sx = scx + cs * vx + sn * vy;
            const float sy = scy - sn * vx + cs * vy;
            float px[4] = {0, 0, 0, 0};
            if (!sample_rgba(source, sx, sy, px)) {
                // The inscribed rectangle should stay inside; rounding at the
                // border can still land half a pixel outside, so clamp there.
                const float cx = clampf(sx, 0.0f, float(source.width - 1));
                const float cy = clampf(sy, 0.0f, float(source.height - 1));
                sample_rgba(source, cx, cy, px);
            }
            std::uint8_t* dst = &result.image.rgba[(std::size_t(y) * out_w + x) * 4];
            for (int c = 0; c < 4; ++c) dst[c] = std::uint8_t(clampf(px[c] + 0.5f, 0.0f, 255.0f));
            dst[3] = 255;
        }
    }
    return result;
}

} // namespace oldbox
