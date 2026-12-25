#pragma once
// The one place the CPU-side record layouts are written down and pinned.
//
// Canvas emits three kinds of float/struct records that the GPU side (and the
// shaders) read by index. Nothing but these asserts notices if one drifts, so
// they all live here, and the emitters and the renderer take their constants
// from this header instead of restating them.
//
//   curve record  20 floats  overlay/tiling/coverage compute shaders
//   shape vertex  14 floats  shape_vert/shape_frag.slang
//   glyph vertex   9 floats  text pipeline (font engine owns the value; see
//                            canvas.cc / renderer_text_pipeline.cc)
//   ImageDraw     struct     ImageLayer
//   Color / Rect  plain 4-float values

#include "texture.hh"
#include "vce_color.hh"
#include "vce_geom.hh"

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace vce::rec {

// Curve record: [0] kind, [1..8] geometry, [9..12] rgba, [13] radius/width,
// [14..17] tile bounding box, [18] draw group (0 = legacy), [19] spare.
inline constexpr size_t kCurveFloats    = 20;
inline constexpr size_t kCurveColor     = 9;
inline constexpr size_t kCurveBBoxMinX  = 14;
inline constexpr size_t kCurveBBoxMinY  = 15;
inline constexpr size_t kCurveBBoxMaxX  = 16;
inline constexpr size_t kCurveBBoxMaxY  = 17;
inline constexpr size_t kCurveGroup     = 18;

// Shape vertex: pos.xy rgba kind data0.xyz data1.xyz pad (6 verts per quad).
inline constexpr uint32_t kShapeFloatsPerVert = 14;
inline constexpr uint32_t kShapeVertsPerQuad  = 6;

static_assert(kCurveFloats == 20, "curve record is 20 floats (overlay.cc, coverage.slang)");
static_assert(kCurveGroup + 1 < kCurveFloats && kCurveBBoxMaxY + 1 == kCurveGroup,
              "curve bbox sits directly before the group slot");
static_assert(kCurveColor + 4 <= kCurveBBoxMinX, "colour must not overlap the bbox");
static_assert(kShapeFloatsPerVert == 14, "shape vertex is 14 floats (shape_vert.slang)");

// Value types the records are built from.
static_assert(sizeof(Color) == 4 * sizeof(float) && offsetof(Color, r) == 0 &&
              offsetof(Color, g) == 4 && offsetof(Color, b) == 8 && offsetof(Color, a) == 12,
              "Color is four packed floats r,g,b,a");
static_assert(sizeof(Rect) == 4 * sizeof(float) && offsetof(Rect, x) == 0 &&
              offsetof(Rect, y) == 4 && offsetof(Rect, w) == 8 && offsetof(Rect, h) == 12,
              "Rect is four packed floats x,y,w,h");
static_assert(sizeof(Vec2) == 8, "Vec2 is two packed floats");
static_assert(std::is_standard_layout_v<Color> && std::is_trivially_copyable_v<Color>);
static_assert(std::is_standard_layout_v<Rect> && std::is_trivially_copyable_v<Rect>);

// ImageDraw: consumed field by field by ImageLayer, but its size is what the
// per-frame vector costs and its first fields are the quad.
static_assert(sizeof(ImageDraw) == 80, "ImageDraw size changed");
static_assert(offsetof(ImageDraw, tex) == 0 && offsetof(ImageDraw, x) == 4 &&
              offsetof(ImageDraw, u0) == 20 && offsetof(ImageDraw, hasClip) == 36 &&
              offsetof(ImageDraw, clipX) == 40 && offsetof(ImageDraw, exposure) == 56 &&
              offsetof(ImageDraw, whiteNits) == 72 && offsetof(ImageDraw, headroom) == 76,
              "ImageDraw field offsets changed");

}  // namespace vce::rec
