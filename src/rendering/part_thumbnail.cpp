// Copyright (C) 2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "part_thumbnail.h"

#include "core/base64_field.h"
#include "core/http_executor.h"
#include "stb_image_write.h"

#include <spdlog/fmt/fmt.h>

#include <algorithm>
#include <array>
#include <cmath>

namespace helix::thumbs {

namespace {

struct Vec3 {
    float x, y, z;
};

float dot(const Vec3& a, const Vec3& b) {
    return a.x * b.x + a.y * b.y + a.z * b.z;
}

Vec3 cross(const Vec3& a, const Vec3& b) {
    return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x};
}

Vec3 normalized(const Vec3& v) {
    const float len = std::sqrt(dot(v, v));
    return {v.x / len, v.y / len, v.z / len};
}

/// The view: from the front-right, 35 degrees above the bed, close to the
/// isometric camera slicers draw their thumbnails with.
struct Camera {
    Vec3 toward_viewer; ///< unit vector from the part to the eye
    Vec3 right;
    Vec3 up;
};

Camera make_camera() {
    constexpr float kAzimuth = 0.7853982f;   // 45 degrees
    constexpr float kElevation = 0.6108652f; // 35 degrees
    Camera c;
    c.toward_viewer = {std::cos(kElevation) * std::sin(kAzimuth),
                       -std::cos(kElevation) * std::cos(kAzimuth), std::sin(kElevation)};
    c.right = {std::cos(kAzimuth), std::sin(kAzimuth), 0.0f};
    c.up = cross(c.toward_viewer, c.right);
    return c;
}

/// One visible box face, projected: a parallelogram on screen whose depth
/// varies linearly across it.
struct Face {
    float ox, oy;         ///< screen position of the face's origin corner
    float inv[4];         ///< screen offset -> (a, b) along its two edges
    float depth0, da, db; ///< nearness at the origin and per unit a, b
    float min_x, max_x, min_y, max_y;
    std::array<float, 3> color; ///< shaded RGB, 0-255
};

/// Light from above, slightly front-left: the top is brightest, the front
/// face mid, the right face darkest, as a slicer's default lighting reads.
std::array<float, 3> shade(uint32_t rgb, const Vec3& normal) {
    static const Vec3 kLight = normalized({-0.2f, -0.5f, 1.0f});
    constexpr float kAmbient = 0.45f;
    constexpr float kDiffuse = 0.55f;
    constexpr float kHighlight = 0.12f;
    // Lifts near-black filament off the background so its faces stay apart.
    constexpr float kFloor = 40.0f;
    const float lambert = std::max(0.0f, dot(normal, kLight));
    const float lit = kAmbient + kDiffuse * lambert;
    const float shine = kHighlight * lambert * lambert;
    std::array<float, 3> out{};
    const float channels[3] = {static_cast<float>((rgb >> 16) & 0xFF),
                               static_cast<float>((rgb >> 8) & 0xFF),
                               static_cast<float>(rgb & 0xFF)};
    for (int k = 0; k < 3; ++k) {
        const float base = kFloor + channels[k] * (255.0f - kFloor) / 255.0f;
        out[k] = std::min(255.0f, base * lit + (255.0f - base) * shine);
    }
    return out;
}

} // namespace

Image render(const std::vector<Box>& boxes, uint32_t rgb, int size) {
    Image img;
    if (boxes.empty() || size <= 0) {
        return img;
    }
    const Camera cam = make_camera();
    auto screen = [&cam](const Vec3& p) {
        return std::array<float, 2>{dot(p, cam.right), -dot(p, cam.up)};
    };

    // Fit every corner into the square with a margin.
    float min_x = INFINITY, max_x = -INFINITY, min_y = INFINITY, max_y = -INFINITY;
    for (const Box& b : boxes) {
        for (int corner = 0; corner < 8; ++corner) {
            const Vec3 p{corner & 1 ? b.x1 : b.x0, corner & 2 ? b.y1 : b.y0,
                         corner & 4 ? b.z1 : b.z0};
            const auto s = screen(p);
            min_x = std::min(min_x, s[0]);
            max_x = std::max(max_x, s[0]);
            min_y = std::min(min_y, s[1]);
            max_y = std::max(max_y, s[1]);
        }
    }
    const float extent = std::max(max_x - min_x, max_y - min_y);
    if (!(extent > 0.0f)) {
        return img;
    }
    constexpr float kMargin = 0.06f;
    const float scale = static_cast<float>(size) * (1.0f - 2.0f * kMargin) / extent;
    const float shift_x = static_cast<float>(size) / 2.0f - scale * (min_x + max_x) / 2.0f;
    const float shift_y = static_cast<float>(size) / 2.0f - scale * (min_y + max_y) / 2.0f;
    auto to_pixels = [&](const Vec3& p) {
        const auto s = screen(p);
        return std::array<float, 2>{s[0] * scale + shift_x, s[1] * scale + shift_y};
    };

    std::vector<Face> faces;
    faces.reserve(boxes.size() * 3);
    for (const Box& b : boxes) {
        const Vec3 dx{b.x1 - b.x0, 0.0f, 0.0f};
        const Vec3 dy{0.0f, b.y1 - b.y0, 0.0f};
        const Vec3 dz{0.0f, 0.0f, b.z1 - b.z0};
        const Vec3 lo{b.x0, b.y0, b.z0};
        const Vec3 hi{b.x1, b.y1, b.z1};
        struct Side {
            Vec3 normal, origin, e1, e2;
        };
        const Side sides[6] = {
            {{0, 0, 1}, {lo.x, lo.y, hi.z}, dx, dy}, {{0, 0, -1}, lo, dx, dy},
            {{1, 0, 0}, {hi.x, lo.y, lo.z}, dy, dz}, {{-1, 0, 0}, lo, dy, dz},
            {{0, 1, 0}, {lo.x, hi.y, lo.z}, dx, dz}, {{0, -1, 0}, lo, dx, dz},
        };
        for (const Side& s : sides) {
            if (dot(s.normal, cam.toward_viewer) <= 1e-4f) {
                continue;
            }
            const auto o = to_pixels(s.origin);
            const auto p1 =
                to_pixels({s.origin.x + s.e1.x, s.origin.y + s.e1.y, s.origin.z + s.e1.z});
            const auto p2 =
                to_pixels({s.origin.x + s.e2.x, s.origin.y + s.e2.y, s.origin.z + s.e2.z});
            const float e1x = p1[0] - o[0], e1y = p1[1] - o[1];
            const float e2x = p2[0] - o[0], e2y = p2[1] - o[1];
            const float det = e1x * e2y - e1y * e2x;
            if (std::fabs(det) < 1e-6f) {
                continue;
            }
            Face f{};
            f.ox = o[0];
            f.oy = o[1];
            f.inv[0] = e2y / det;
            f.inv[1] = -e2x / det;
            f.inv[2] = -e1y / det;
            f.inv[3] = e1x / det;
            f.depth0 = dot(s.origin, cam.toward_viewer);
            f.da = dot(s.e1, cam.toward_viewer);
            f.db = dot(s.e2, cam.toward_viewer);
            const float xs[4] = {o[0], p1[0], p2[0], p1[0] + e2x};
            const float ys[4] = {o[1], p1[1], p2[1], p1[1] + e2y};
            f.min_x = *std::min_element(xs, xs + 4);
            f.max_x = *std::max_element(xs, xs + 4);
            f.min_y = *std::min_element(ys, ys + 4);
            f.max_y = *std::max_element(ys, ys + 4);
            f.color = shade(rgb, s.normal);
            faces.push_back(f);
        }
    }

    img.width = size;
    img.height = size;
    img.rgba.assign(static_cast<size_t>(size) * static_cast<size_t>(size) * 4, 0);

    // Each pixel takes kSamples x kSamples samples; at each, the nearest face
    // covering it wins. Coverage becomes alpha, so edges blend into whatever
    // the thumbnail is drawn on. One pixel row of samples is resolved at a
    // time, and each face only visits the samples its parallelogram covers on
    // each sample row, solved exactly, so empty space and the inside test cost
    // nothing.
    constexpr int kSamples = 4;
    constexpr float kStep = 1.0f / kSamples;
    const int band_w = size * kSamples;
    std::vector<float> band_depth(static_cast<size_t>(band_w) * kSamples);
    std::vector<int32_t> band_face(static_cast<size_t>(band_w) * kSamples);
    std::vector<const Face*> row_faces;
    row_faces.reserve(faces.size());
    for (int py = 0; py < size; ++py) {
        const float row_top = static_cast<float>(py);
        row_faces.clear();
        float span_lo = static_cast<float>(size);
        float span_hi = 0.0f;
        for (const Face& f : faces) {
            if (f.max_y >= row_top && f.min_y <= row_top + 1.0f) {
                row_faces.push_back(&f);
                span_lo = std::min(span_lo, f.min_x);
                span_hi = std::max(span_hi, f.max_x);
            }
        }
        if (row_faces.empty()) {
            continue;
        }
        const int px_lo = std::clamp(static_cast<int>(std::floor(span_lo)), 0, size - 1);
        const int px_hi = std::clamp(static_cast<int>(std::ceil(span_hi)), 0, size - 1);
        for (int sy = 0; sy < kSamples; ++sy) {
            float* depth_row = &band_depth[static_cast<size_t>(sy) * band_w];
            int32_t* face_row = &band_face[static_cast<size_t>(sy) * band_w];
            std::fill(depth_row + px_lo * kSamples, depth_row + (px_hi + 1) * kSamples, -INFINITY);
            std::fill(face_row + px_lo * kSamples, face_row + (px_hi + 1) * kSamples,
                      static_cast<int32_t>(-1));
            const float y = row_top + (static_cast<float>(sy) + 0.5f) * kStep;
            for (const Face* f : row_faces) {
                // Along this sample row both edge coordinates are linear in x;
                // the face covers the x range where both stay in [0, 1].
                const float ry = y - f->oy;
                float lo = -INFINITY;
                float hi = INFINITY;
                bool empty = false;
                auto clip = [&](float slope, float at_ox) {
                    if (std::fabs(slope) < 1e-9f) {
                        empty = empty || at_ox < 0.0f || at_ox > 1.0f;
                        return;
                    }
                    float x0 = f->ox - at_ox / slope;
                    float x1 = f->ox + (1.0f - at_ox) / slope;
                    if (x0 > x1) {
                        std::swap(x0, x1);
                    }
                    lo = std::max(lo, x0);
                    hi = std::min(hi, x1);
                };
                clip(f->inv[0], f->inv[1] * ry);
                clip(f->inv[2], f->inv[3] * ry);
                if (empty || lo > hi) {
                    continue;
                }
                const int s_lo =
                    std::max(px_lo * kSamples,
                             static_cast<int>(std::ceil(lo * static_cast<float>(kSamples) - 0.5f)));
                const int s_hi = std::min(
                    (px_hi + 1) * kSamples - 1,
                    static_cast<int>(std::floor(hi * static_cast<float>(kSamples) - 0.5f)));
                const int32_t id = static_cast<int32_t>(f - faces.data());
                for (int s = s_lo; s <= s_hi; ++s) {
                    const float x = (static_cast<float>(s) + 0.5f) * kStep;
                    const float rx = x - f->ox;
                    const float a = f->inv[0] * rx + f->inv[1] * ry;
                    const float b = f->inv[2] * rx + f->inv[3] * ry;
                    const float depth = f->depth0 + a * f->da + b * f->db;
                    if (depth > depth_row[s]) {
                        depth_row[s] = depth;
                        face_row[s] = id;
                    }
                }
            }
        }
        for (int px = px_lo; px <= px_hi; ++px) {
            float sum[3] = {0.0f, 0.0f, 0.0f};
            int hits = 0;
            for (int sy = 0; sy < kSamples; ++sy) {
                const int32_t* face_row = &band_face[static_cast<size_t>(sy) * band_w];
                for (int sx = 0; sx < kSamples; ++sx) {
                    const int32_t id = face_row[px * kSamples + sx];
                    if (id < 0) {
                        continue;
                    }
                    ++hits;
                    const auto& c = faces[static_cast<size_t>(id)].color;
                    sum[0] += c[0];
                    sum[1] += c[1];
                    sum[2] += c[2];
                }
            }
            if (hits == 0) {
                continue;
            }
            uint8_t* out = &img.rgba[(static_cast<size_t>(py) * size + px) * 4];
            for (int k = 0; k < 3; ++k) {
                out[k] = static_cast<uint8_t>(std::lround(sum[k] / static_cast<float>(hits)));
            }
            out[3] = static_cast<uint8_t>(hits * 255 / (kSamples * kSamples));
        }
    }
    return img;
}

std::vector<uint8_t> render_png(const std::vector<Box>& boxes, uint32_t rgb, int size) {
    const Image img = render(boxes, rgb, size);
    if (img.rgba.empty()) {
        return {};
    }
    std::vector<uint8_t> png;
    auto sink = [](void* ctx, void* data, int len) {
        auto* out = static_cast<std::vector<uint8_t>*>(ctx);
        const auto* bytes = static_cast<const uint8_t*>(data);
        out->insert(out->end(), bytes, bytes + len);
    };
    if (stbi_write_png_to_func(sink, &png, img.width, img.height, 4, img.rgba.data(),
                               img.width * 4) == 0) {
        return {};
    }
    return png;
}

std::string thumbnail_blocks(const std::vector<Box>& boxes, uint32_t rgb) {
    // The line length PrusaSlicer and OrcaSlicer wrap their base64 at.
    constexpr size_t kLineChars = 78;
    std::string out;
    for (int size : kThumbnailSizes) {
        const std::vector<uint8_t> png = render_png(boxes, rgb, size);
        if (png.empty()) {
            continue;
        }
        const std::string b64 =
            encode_b64_field(std::string(reinterpret_cast<const char*>(png.data()), png.size()));
        out += fmt::format(";\n; thumbnail begin {}x{} {}\n", size, size, b64.size());
        for (size_t at = 0; at < b64.size(); at += kLineChars) {
            out += "; ";
            out.append(b64, at, kLineChars);
            out += '\n';
        }
        out += "; thumbnail end\n";
    }
    if (!out.empty()) {
        out += ";\n";
    }
    return out;
}

std::string insert_after_header(const std::string& gcode, const std::string& blocks) {
    size_t at = 0;
    while (at < gcode.size() && gcode[at] == ';') {
        const size_t eol = gcode.find('\n', at);
        if (eol == std::string::npos) {
            at = gcode.size();
            break;
        }
        at = eol + 1;
    }
    std::string out;
    out.reserve(gcode.size() + blocks.size() + 1);
    out.append(gcode, 0, at);
    if (!out.empty() && out.back() != '\n') {
        out += '\n';
    }
    out += blocks;
    out.append(gcode, at, std::string::npos);
    return out;
}

std::string with_thumbnails(const std::string& gcode, const std::vector<Box>& boxes,
                            std::optional<uint32_t> rgb) {
    const std::string blocks = thumbnail_blocks(boxes, rgb.value_or(kDefaultPartColor));
    if (blocks.empty()) {
        return gcode;
    }
    return insert_after_header(gcode, blocks);
}

void with_thumbnails_async(std::string gcode, std::vector<Box> boxes, std::optional<uint32_t> rgb,
                           std::function<void(std::string)> done) {
    auto& pool = http::HttpExecutor::fast();
    if (!pool.running()) {
        done(with_thumbnails(gcode, boxes, rgb));
        return;
    }
    pool.submit([gcode = std::move(gcode), boxes = std::move(boxes), rgb,
                 done = std::move(done)]() { done(with_thumbnails(gcode, boxes, rgb)); });
}

} // namespace helix::thumbs
