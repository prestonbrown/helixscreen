// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <glm/glm.hpp>
#include <iterator>
#include <vector>

namespace helix {
namespace gcode {

/**
 * @brief Slicer-emitted feature/section type (from ;TYPE: comments).
 *
 * Slicers annotate each region of extrusion with a `;TYPE:NAME` comment.
 * We normalize across OrcaSlicer/PrusaSlicer/Bambu (space-separated, e.g.
 * "Outer wall") and Cura (hyphenated UPPERCASE, e.g. "WALL-OUTER") into
 * a single enum so callers can filter (e.g. exclude purge from bounding
 * box) without slicer-specific string compares.
 *
 * Stored as int8_t in ToolpathSegment to fill existing padding.
 */
enum class FeatureType : int8_t {
    Unknown = -1,  ///< No ;TYPE: seen, or unrecognized value
    Custom = 0,    ///< Start/end gcode, priming, manual purge (auxiliary)
    Skirt,         ///< Skirt loop (physical, included in bounds)
    Brim,          ///< Brim (physical, included in bounds)
    OuterWall,     ///< Outer perimeter
    InnerWall,     ///< Inner perimeter
    OverhangWall,  ///< Overhanging perimeter
    SparseInfill,  ///< Sparse (low-density) infill
    SolidInfill,   ///< Solid infill, top/bottom skin
    TopSurface,    ///< Top surface
    BottomSurface, ///< Bottom surface
    Bridge,        ///< Bridging extrusion
    GapInfill,     ///< Gap fill between features
    Support,       ///< Support material (included — it's physical)
    WipeTower,     ///< Multi-color purge tower (auxiliary)
};

/**
 * @brief Is this feature type auxiliary geometry, not the print itself?
 *
 * True for types that produce extrusion outside the user's intended print
 * object: Custom (start/end gcode purge), WipeTower (multi-color purge
 * structure). False for everything else, including Skirt and Brim which are
 * physical and inside the user's mental model of the print.
 *
 * The answer applies everywhere the question is asked - every fit bound
 * (global, per-layer, index stats) and every draw pass (foreground, cache
 * build, ghost silhouette). The name says geometry rather than any one
 * consumer so no caller treats it as bounds-only or draw-only.
 */
constexpr bool is_auxiliary_geometry(FeatureType t) {
    return t == FeatureType::Custom || t == FeatureType::WipeTower;
}

/// Outer walls, overhangs included: the perimeter that forms the part's skin. One
/// rule for the 2D and GLES rim lights and the 2D crease shading.
constexpr bool is_outer_wall(FeatureType t) {
    return t == FeatureType::OuterWall || t == FeatureType::OverhangWall;
}

/**
 * @brief Is this feature type visible on the outside of the print?
 *
 * The moving mesh keeps only these: what the eye reads as the model's shape.
 * False for interior mass (InnerWall, infill of any density) and for Unknown,
 * which means the file carried no ;TYPE: comments at all - a file that never
 * names features keeps every extrusion rather than losing the whole mesh.
 */
constexpr bool is_exterior_feature(FeatureType t) {
    return is_outer_wall(t) || t == FeatureType::TopSurface || t == FeatureType::BottomSurface ||
           t == FeatureType::Bridge || t == FeatureType::Skirt || t == FeatureType::Brim ||
           t == FeatureType::Support;
}

/**
 * @brief Is this feature a horizontal skin seen from outside (a top, a bottom, a bridge)?
 *
 * A skin exists on one layer, so a mesh that keeps every n-th layer loses most of them and
 * the model reads as hollow. The moving mesh keeps these on every layer, one layer tall.
 */
constexpr bool is_surface_feature(FeatureType t) {
    return t == FeatureType::TopSurface || t == FeatureType::BottomSurface ||
           t == FeatureType::Bridge;
}

/**
 * @brief Does the moving mesh draw this feature as a band-tall shell?
 *
 * Exterior features other than skins, plus Unknown: a file with no ;TYPE: comments keeps
 * every extrusion rather than losing the whole mesh.
 */
constexpr bool is_band_shell_feature(FeatureType t) {
    return (t == FeatureType::Unknown || is_exterior_feature(t)) && !is_surface_feature(t);
}

/**
 * @brief One move, as readers and builders handle it.
 *
 * Files keep their moves in a ToolpathList, which stores less; see there for what it rounds
 * and leaves out.
 */
struct ToolpathSegment {
    glm::vec3 start{0.0f, 0.0f, 0.0f};              ///< Start point (X, Y, Z)
    glm::vec3 end{0.0f, 0.0f, 0.0f};                ///< End point (X, Y, Z)
    float width{0.0f};                              ///< Extrusion width (mm), 0 = default
    int16_t object_name_index{-1};                  ///< Index into string table (-1 = no object)
    uint16_t layer_index{0};                        ///< Set by the geometry builder; not stored
    int8_t tool_index{0};                           ///< Which tool/extruder printed this (0-15)
    bool is_extrusion{false};                       ///< true if extruding, false if travel move
    FeatureType feature_type{FeatureType::Unknown}; ///< Slicer-annotated section type
};

/**
 * @brief The one draw decision for a segment, minus where its inputs come from.
 *
 * Auxiliary geometry never draws - no pass, foreground or background. Support
 * visibility follows the caller's answer (the foreground resolves it from the
 * segment, the ghost worker from a pre-resolved object name), and everything
 * else follows its motion class. Callers hand in their own show-toggles; the
 * rule itself lives only here.
 */
inline bool segment_drawable(const ToolpathSegment& seg, bool is_support, bool show_support,
                             bool show_extrusion, bool show_travel) {
    if (is_auxiliary_geometry(seg.feature_type)) {
        return false;
    }
    if (seg.is_extrusion) {
        return is_support ? show_support : show_extrusion;
    }
    return show_travel;
}

/**
 * @brief The moves of a layer, 24 bytes each.
 *
 * A parsed file holds one entry per move for as long as its preview is open, so this is most
 * of what a preview costs. Coordinates and width are whole micrometers, which is what G-code
 * is written in: a coordinate of up to three decimals reads back as the same float. Coordinates
 * reach 8.3 m either way. ToolpathSegment::layer_index is not kept: the layer knows its own.
 *
 * Reading yields ToolpathSegment values, so `for (const auto& seg : list)` works and nothing
 * can be changed through the loop variable; set() replaces an entry.
 */
class ToolpathList {
    struct Packed {
        uint16_t low[6]; ///< start x y z, end x y z: the low 16 bits
        int8_t high[6];  ///< and the high 8, signed
        uint16_t width;  ///< micrometers
        int16_t object_name_index;
        int8_t tool_index;
        uint8_t kind; ///< bit 7 is_extrusion, the rest feature_type + 1
    };
    static_assert(sizeof(Packed) == 24, "a move should stay 24 bytes");

  public:
    static constexpr size_t kBytesPerSegment = sizeof(Packed);

    class const_iterator {
      public:
        using iterator_category = std::input_iterator_tag;
        using value_type = ToolpathSegment;
        using difference_type = std::ptrdiff_t;
        using pointer = const ToolpathSegment*;
        using reference = ToolpathSegment;

        explicit const_iterator(const Packed* at) : at_(at) {}
        ToolpathSegment operator*() const {
            return unpack(*at_);
        }
        const_iterator& operator++() {
            ++at_;
            return *this;
        }
        const_iterator operator++(int) {
            return const_iterator(at_++);
        }
        bool operator==(const const_iterator& other) const {
            return at_ == other.at_;
        }
        bool operator!=(const const_iterator& other) const {
            return at_ != other.at_;
        }

      private:
        const Packed* at_;
    };

    ToolpathList() = default;
    ToolpathList(const std::vector<ToolpathSegment>& segments) {
        reserve(segments.size());
        for (const auto& seg : segments) {
            push_back(seg);
        }
    }

    size_t size() const {
        return packed_.size();
    }
    size_t capacity() const {
        return packed_.capacity();
    }
    bool empty() const {
        return packed_.empty();
    }
    ToolpathSegment operator[](size_t i) const {
        return unpack(packed_[i]);
    }
    ToolpathSegment back() const {
        return unpack(packed_.back());
    }
    const_iterator begin() const {
        return const_iterator(packed_.data());
    }
    const_iterator end() const {
        return const_iterator(packed_.data() + packed_.size());
    }

    void push_back(const ToolpathSegment& seg) {
        packed_.push_back(pack(seg));
    }
    void set(size_t i, const ToolpathSegment& seg) {
        packed_[i] = pack(seg);
    }
    void append(const ToolpathList& other) {
        packed_.insert(packed_.end(), other.packed_.begin(), other.packed_.end());
    }
    void reserve(size_t n) {
        packed_.reserve(n);
    }
    void clear() {
        packed_.clear();
    }
    void shrink_to_fit() {
        packed_.shrink_to_fit();
    }

  private:
    /// @p mm in whole micrometers, held to [@p lo, @p hi]; NaN becomes @p lo.
    static int32_t micrometers(float mm, int32_t lo, int32_t hi) {
        const float um = mm * 1000.0f;
        if (!(um > static_cast<float>(lo))) {
            return lo;
        }
        return um < static_cast<float>(hi) ? static_cast<int32_t>(std::lround(um)) : hi;
    }

    static Packed pack(const ToolpathSegment& seg) {
        constexpr int32_t kMax = (1 << 23) - 1;
        Packed p;
        const float mm[6] = {seg.start.x, seg.start.y, seg.start.z,
                             seg.end.x,   seg.end.y,   seg.end.z};
        for (int i = 0; i < 6; ++i) {
            const int32_t um = micrometers(mm[i], -kMax, kMax);
            p.low[i] = static_cast<uint16_t>(um & 0xFFFF);
            p.high[i] = static_cast<int8_t>(um >> 16);
        }
        p.width = static_cast<uint16_t>(micrometers(seg.width, 0, UINT16_MAX));
        p.object_name_index = seg.object_name_index;
        p.tool_index = seg.tool_index;
        p.kind = static_cast<uint8_t>((static_cast<int>(seg.feature_type) + 1) |
                                      (seg.is_extrusion ? 0x80 : 0));
        return p;
    }

    static ToolpathSegment unpack(const Packed& p) {
        // Dividing, not multiplying by 0.001: the quotient of two exact floats is the float
        // nearest the decimal the file held.
        const auto mm = [&p](int i) {
            return static_cast<float>(p.high[i] * 65536 + p.low[i]) / 1000.0f;
        };
        ToolpathSegment seg;
        seg.start = glm::vec3(mm(0), mm(1), mm(2));
        seg.end = glm::vec3(mm(3), mm(4), mm(5));
        seg.width = static_cast<float>(p.width) / 1000.0f;
        seg.object_name_index = p.object_name_index;
        seg.tool_index = p.tool_index;
        seg.is_extrusion = (p.kind & 0x80) != 0;
        seg.feature_type = static_cast<FeatureType>((p.kind & 0x7F) - 1);
        return seg;
    }

    std::vector<Packed> packed_;
};

} // namespace gcode
} // namespace helix
