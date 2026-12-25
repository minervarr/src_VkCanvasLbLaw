#include "vce_paint.hh"

#include <algorithm>

namespace {
float clamp01(float v) { return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v); }

void fill(Paint& p, std::initializer_list<GradientStop> s) {
  for (const GradientStop& st : s) {
    if (p.stopCount >= Paint::kMaxStops) break;
    p.stops[p.stopCount++] = st;
  }
}
}  // namespace

Paint Paint::solid(Color c) {
  Paint p;
  p.color = c;
  return p;
}

Paint Paint::linear(Vec2 from, Vec2 to, std::initializer_list<GradientStop> s) {
  Paint p;
  p.kind = PaintKind::LinearGradient;
  p.p0 = from;
  p.p1 = to;
  fill(p, s);
  return p;
}

Paint Paint::radial(Vec2 centre, float r, std::initializer_list<GradientStop> s) {
  Paint p;
  p.kind = PaintKind::RadialGradient;
  p.p0 = centre;
  p.radius = r;
  fill(p, s);
  return p;
}

float Paint::parameterAt(float x, float y) const {
  if (kind == PaintKind::LinearGradient) {
    const Vec2 axis = p1 - p0;
    const float len2 = dot(axis, axis);
    if (!(len2 > 0.0f)) return 0.0f;
    return clamp01(dot(Vec2{x, y} - p0, axis) / len2);
  }
  if (kind == PaintKind::RadialGradient) {
    if (!(radius > 0.0f)) return 0.0f;
    return clamp01(length(Vec2{x, y} - p0) / radius);
  }
  return 0.0f;
}

Color Paint::colorAtT(float t) const {
  if (kind == PaintKind::Solid) return color;
  if (stopCount <= 0) return {0.0f, 0.0f, 0.0f, 0.0f};
  if (t <= stops[0].offset) return stops[0].color;
  for (int i = 1; i < stopCount; ++i) {
    if (t <= stops[i].offset) {
      const float span = stops[i].offset - stops[i - 1].offset;
      if (!(span > 0.0f)) return stops[i].color;
      return lerp(stops[i - 1].color, stops[i].color, (t - stops[i - 1].offset) / span);
    }
  }
  return stops[stopCount - 1].color;
}

Color Paint::colorAt(float x, float y) const {
  return kind == PaintKind::Solid ? color : colorAtT(parameterAt(x, y));
}
