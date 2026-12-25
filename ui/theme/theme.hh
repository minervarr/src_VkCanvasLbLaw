#pragma once
#include "type_scale.hh"
#include "types.hh"

// Toolkit theme: colours, spacing, strokes, density and the type scale.
//
// This layer exists so an app does not author a palette and a type ladder as
// magic numbers. It is data, not a scene graph: widgets take their style structs
// and a `ui::Context` carries the theme. The stock `col::` constants remain the
// default look for the legacy `widgets::` API; new UI code uses this header.
//
// No Vulkan, no platform types: safe for a CPU-only build.

namespace ui {

struct Colors {
    Color background = palette::bg;
    Color panel      = palette::panel;
    Color panel2     = palette::panel2;
    Color primary    = palette::text;       // body text
    Color secondary  = palette::secondary;
    Color dim        = palette::mutedUi;
    Color accent     = palette::accent;
    Color onAccent   = palette::white;      // text/ink on `accent`
    Color track      = palette::track;
    Color thumb      = palette::thumb;
    Color danger     = palette::red;
};

inline constexpr Colors kDarkColors{};

inline constexpr Colors lightColors() {
    Colors c;
    c.background = palette::light::background;
    c.panel      = palette::light::panel;
    c.panel2     = palette::light::panel2;
    c.primary    = palette::light::primary;
    c.secondary  = palette::light::secondary;
    c.dim        = palette::light::dim;
    c.accent     = palette::light::accent;
    c.onAccent   = palette::white;
    c.track      = palette::light::track;
    c.thumb      = palette::light::thumb;
    c.danger     = palette::light::danger;
    return c;
}

inline constexpr Colors kLightColors = lightColors();

// A 4px base unit at density 1.0. `scaled()` applies density; the type scale is
// applied separately by `Context::space()`, so authored values stay readable.
struct Spacing {
    float unit = 4.0f;
    float xxs  = unit * 0.5f;
    float xs   = unit * 1.0f;
    float sm   = unit * 2.0f;
    float md   = unit * 3.0f;
    float lg   = unit * 4.0f;
    float xl   = unit * 6.0f;

    Spacing scaled(float factor) const {
        Spacing s;
        s.unit = unit * factor;
        s.xxs  = xxs * factor;
        s.xs   = xs * factor;
        s.sm   = sm * factor;
        s.md   = md * factor;
        s.lg   = lg * factor;
        s.xl   = xl * factor;
        return s;
    }
};

struct Strokes {
    float hairline = 1.0f;
    float thin     = 1.0f;
    float thick    = 2.0f;
};

struct Theme {
    Colors  colors{};
    Spacing spacing{};
    Strokes strokes{};
    float   radius  = 8.0f;
    float   density = 1.0f;   // 0.85 compact, 1.0 normal, 1.15 comfortable

    // Density is a token multiplier, not a global constant: a caller can swap
    // compact/comfortable themes without re-authoring every spacing value.
    Spacing scaledSpacing() const { return spacing.scaled(density); }

    Theme withDensity(float d) const {
        Theme t = *this;
        t.density = d;
        return t;
    }
};

inline constexpr Theme kDarkTheme{};

inline constexpr Theme lightTheme() {
    Theme t;
    t.colors = kLightColors;
    return t;
}

inline constexpr Theme kLightTheme = lightTheme();

// Type hierarchy roles. Sizes come from the one base-layer ladder; the role
// names are the toolkit's contract, the numbers are not.
enum class TypeRole { Caption, Secondary, Body, Title, Header };

// The type ladder is the base module's UiMetrics: the engine owns the maths,
// the app owns the legibility floor measured from its fonts.
using TypeScale = UiMetrics;

inline TypeScale typeScale(float contentShortSide, float minReadablePx) {
    return computeUiMetrics(contentShortSide, minReadablePx);
}

}  // namespace ui
