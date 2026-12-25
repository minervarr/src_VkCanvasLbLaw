#include "vce_color.hh"

#include <cmath>

float srgbToLinear(float v) {
  const float m = std::fabs(v);
  const float l = m <= 0.04045f ? m / 12.92f : std::pow((m + 0.055f) / 1.055f, 2.4f);
  return v < 0.0f ? -l : l;
}

float linearToSrgb(float v) {
  const float m = std::fabs(v);
  const float s = m <= 0.0031308f ? m * 12.92f : 1.055f * std::pow(m, 1.0f / 2.4f) - 0.055f;
  return v < 0.0f ? -s : s;
}

Color toLinear(Color c) { return {srgbToLinear(c.r), srgbToLinear(c.g), srgbToLinear(c.b), c.a}; }
Color toSrgb(Color c) { return {linearToSrgb(c.r), linearToSrgb(c.g), linearToSrgb(c.b), c.a}; }

Color unpremultiply(Color c) {
  if (!(c.a > 0.0f)) return {0.0f, 0.0f, 0.0f, 0.0f};
  const float inv = 1.0f / c.a;
  return {c.r * inv, c.g * inv, c.b * inv, c.a};
}

Color authoredToOutput(Color c, OutputEncode enc) {
  return enc == OutputEncode::Srgb ? c : toLinear(c);
}
