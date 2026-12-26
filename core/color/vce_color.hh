#pragma once
// vce_color: Color, sRGB <-> linear conversion, premultiply helpers, the output
// colour-space policy and THE palette. Pure CPU, no dependencies.
//
// Convention: every Color authored by an application is straight-alpha,
// display-referred sRGB. Conversion to linear light happens only where the
// output policy asks for it (see authoredToOutput).

#include <cstdint>

struct Color {
  float r, g, b, a;
};

// ── Output colour-space policy ──────────────────────────────────────────────
// How a fragment stage must encode its output for the resolved swapchain
// target. The values mirror the OUTPUT_ENCODE specialization constant consumed
// by shaders_src/output_encode.slang; do not renumber. (Chosen by pickTarget()
// in the gpu layer, which includes this header.)
enum class OutputEncode {
  Srgb = 0,        // encode + dither + saturate (current behavior, byte-exact)
  LinearScRgb = 1, // linearize authored UI colors; image path skips saturate
  PQ = 2,          // tone-map to target range, then ST 2084 OETF
};

// Single-channel sRGB transfer functions (IEC 61966-2-1). Inputs are not
// clamped: values outside [0,1] are mirrored through the origin so HDR/scRGB
// data round-trips.
float srgbToLinear(float v);
float linearToSrgb(float v);

// RGB converted, alpha untouched.
Color toLinear(Color srgb);
Color toSrgb(Color linear);

// Straight <-> premultiplied alpha. unpremultiply of alpha 0 yields (0,0,0,0).
constexpr Color premultiply(Color c) { return {c.r * c.a, c.g * c.a, c.b * c.a, c.a}; }
Color unpremultiply(Color c);

constexpr Color withAlpha(Color c, float a) { return {c.r, c.g, c.b, a}; }
constexpr Color lerp(Color a, Color b, float t) {
  return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t,
          a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}

// Authored sRGB colour -> the value the shader must output for `enc`.
// Srgb: unchanged (the swapchain/shader encodes). LinearScRgb and PQ: linear
// light (PQ's OETF itself stays in the shader, after tone mapping).
Color authoredToOutput(Color authoredSrgb, OutputEncode enc);

// 8-bit helpers. fromRgba8 takes 0xRRGGBBAA; toBgr8 packs 0x00BBGGRR, the
// layout of Win32 COLORREF (alpha dropped), which app_shell's ColorRef uses.
// k / 255.0f for k = 0..255, built once at compile time with the very same division, so a lookup returns
// exactly the bits the division would (a division costs several times a load). Used by fromRgba8/fromBgr8.
namespace detail {
struct Div255Table {
  float v[256];
  constexpr Div255Table() : v() { for (int i = 0; i < 256; ++i) v[i] = static_cast<float>(i) / 255.0f; }
};
inline constexpr Div255Table kDiv255{};
}  // namespace detail
constexpr Color fromRgba8(uint32_t rrggbbaa) {
  return {detail::kDiv255.v[(rrggbbaa >> 24) & 0xFFu], detail::kDiv255.v[(rrggbbaa >> 16) & 0xFFu],
          detail::kDiv255.v[(rrggbbaa >> 8) & 0xFFu], detail::kDiv255.v[rrggbbaa & 0xFFu]};
}
// Quantise one channel to 8 bits (clamped, round-to-nearest).
constexpr uint32_t quantize8(float v) {
  return static_cast<uint32_t>((v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v)) * 255.0f + 0.5f);
}
constexpr uint32_t toRgba8(Color c) {
  return (quantize8(c.r) << 24) | (quantize8(c.g) << 16) | (quantize8(c.b) << 8) | quantize8(c.a);
}
constexpr uint32_t toBgr8(Color c) {
  return quantize8(c.r) | (quantize8(c.g) << 8) | (quantize8(c.b) << 16);
}
constexpr Color fromBgr8(uint32_t v) {
  return {detail::kDiv255.v[v & 0xFFu], detail::kDiv255.v[(v >> 8) & 0xFFu], detail::kDiv255.v[(v >> 16) & 0xFFu],
          1.0f};
}

// ── The palette ─────────────────────────────────────────────────────────────
// The one source of the engine's stock colours. Three names resolve to it:
//   col::     (canvas.hh)  namespace alias, the legacy widgets:: look
//   ui::Colors (theme.hh)  defaults are palette:: values
//   ColorRef  (app_shell/color.hh) converts with toBgr8()/fromBgr8()
namespace palette {
constexpr Color bg      = {0.0f, 0.0f, 0.0f, 1.0f};     // Pure black background
constexpr Color panel   = {0.11f, 0.11f, 0.14f, 1.0f};  // Elevated panel
constexpr Color text    = {0.96f, 0.96f, 0.98f, 1.0f};  // Crisp white
constexpr Color dim     = {0.45f, 0.45f, 0.50f, 1.0f};  // Dimmed text
constexpr Color green   = {0.18f, 0.85f, 0.40f, 1.0f};  // Vibrant mint green
constexpr Color red     = {0.95f, 0.25f, 0.35f, 1.0f};  // Punchy coral red
constexpr Color yellow  = {1.00f, 0.72f, 0.15f, 1.0f};  // Bright amber
constexpr Color btnIdle = {0.18f, 0.20f, 0.26f, 1.0f};  // Subtle indigo
constexpr Color btnRec  = {0.95f, 0.20f, 0.30f, 1.0f};  // Bright recording red
constexpr Color btnWait = {0.26f, 0.26f, 0.14f, 1.0f};
constexpr Color accent  = {0.30f, 0.55f, 0.95f, 1.0f};  // Selection / on-state blue
constexpr Color track   = {0.22f, 0.22f, 0.28f, 1.0f};  // Slider track / inset
constexpr Color thumb   = {0.82f, 0.84f, 0.90f, 1.0f};  // Slider thumb / knob
constexpr Color panel2  = {0.15f, 0.15f, 0.19f, 1.0f};  // Secondary panel / row
// Toolkit-theme tones that have no col:: equivalent.
constexpr Color white     = {1.0f, 1.0f, 1.0f, 1.0f};
constexpr Color secondary = {0.667f, 0.667f, 0.667f, 1.0f};  // 170/255
constexpr Color mutedUi   = {0.502f, 0.502f, 0.502f, 1.0f};  // 128/255

// Light variant of the toolkit theme.
namespace light {
constexpr Color background = {0.965f, 0.965f, 0.975f, 1.0f};
constexpr Color panel      = {0.925f, 0.925f, 0.940f, 1.0f};
constexpr Color panel2     = {0.890f, 0.890f, 0.910f, 1.0f};
constexpr Color primary    = {0.080f, 0.080f, 0.100f, 1.0f};
constexpr Color secondary  = {0.320f, 0.320f, 0.360f, 1.0f};
constexpr Color dim        = {0.480f, 0.480f, 0.520f, 1.0f};
constexpr Color accent     = {0.180f, 0.420f, 0.880f, 1.0f};
constexpr Color track      = {0.860f, 0.860f, 0.890f, 1.0f};
constexpr Color thumb      = {0.250f, 0.260f, 0.300f, 1.0f};
constexpr Color danger     = {0.820f, 0.150f, 0.230f, 1.0f};
}  // namespace light
}  // namespace palette
