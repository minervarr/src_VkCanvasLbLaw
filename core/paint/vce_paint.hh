#pragma once
// vce_paint: how a shape is filled and stroked. Pure CPU; depends on vce_color
// and vce_geom only.
//
// A Paint is a value: solid colour, linear gradient or radial gradient.
// Gradients are evaluated on straight-alpha authored colours, interpolated
// component-wise, which is what the GPU does today with per-vertex COLOR0.

#include "vce_color.hh"
#include "vce_geom.hh"

#include <cstdint>
#include <initializer_list>

enum class PaintKind : uint8_t { Solid = 0, LinearGradient, RadialGradient };

struct GradientStop {
  float offset;  // 0..1; stops must be supplied in non-decreasing order
  Color color;
};

struct Paint {
  static constexpr int kMaxStops = 8;

  PaintKind    kind = PaintKind::Solid;
  Color        color = {0.0f, 0.0f, 0.0f, 1.0f};  // Solid
  Vec2         p0{}, p1{};                         // Linear: start/end. Radial: p0 = centre
  float        radius = 0.0f;                      // Radial
  GradientStop stops[kMaxStops] = {};              // Gradients
  int          stopCount = 0;

  static Paint solid(Color c);
  // Stops beyond kMaxStops are ignored. An empty list yields transparent black.
  static Paint linear(Vec2 from, Vec2 to, std::initializer_list<GradientStop> stops);
  static Paint radial(Vec2 centre, float radius, std::initializer_list<GradientStop> stops);

  bool isSolid() const { return kind == PaintKind::Solid; }
  // Gradient parameter at (x, y), clamped to [0,1]. 0 for solid / degenerate.
  float parameterAt(float x, float y) const;
  // Evaluate the colour at a point. Before the first stop and after the last the
  // end colours are held (pad).
  Color colorAt(float x, float y) const;
  Color colorAt(Vec2 p) const { return colorAt(p.x, p.y); }
  // Colour at gradient parameter t (0..1), ignoring geometry.
  Color colorAtT(float t) const;
};

enum class FillRule : uint8_t { NonZero = 0, EvenOdd };
enum class LineCap : uint8_t { Butt = 0, Round, Square };
enum class LineJoin : uint8_t { Miter = 0, Round, Bevel };

// Defaults are Round/Round because that is what the engine's capsule strokes
// render today; Stroke{} reproduces the historical output exactly.
struct Stroke {
  float    width = 1.0f;
  LineCap  cap   = LineCap::Round;
  LineJoin join  = LineJoin::Round;
  float    miterLimit = 4.0f;
};
