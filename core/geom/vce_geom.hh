#pragma once
// vce_geom: 2D value geometry. Pure CPU, no dependencies beyond <cmath>.
//
// Rect keeps the exact layout it always had ({x, y, w, h}, four floats), so
// every existing aggregate initialiser and the layout code keep compiling.

#include <cmath>

struct Vec2 {
  float x = 0.0f, y = 0.0f;
};

constexpr Vec2 operator+(Vec2 a, Vec2 b) { return {a.x + b.x, a.y + b.y}; }
constexpr Vec2 operator-(Vec2 a, Vec2 b) { return {a.x - b.x, a.y - b.y}; }
constexpr Vec2 operator*(Vec2 a, float s) { return {a.x * s, a.y * s}; }
constexpr Vec2 operator*(float s, Vec2 a) { return {a.x * s, a.y * s}; }
constexpr float dot(Vec2 a, Vec2 b) { return a.x * b.x + a.y * b.y; }
constexpr float cross(Vec2 a, Vec2 b) { return a.x * b.y - a.y * b.x; }
inline float length(Vec2 a) { return std::sqrt(dot(a, a)); }

struct Rect {
  float x, y, w, h;
  bool contains(float px, float py) const {
    return px >= x && px <= x + w && py >= y && py <= y + h;
  }
  bool contains(Vec2 p) const { return contains(p.x, p.y); }
  Vec2 center() const { return {x + w * 0.5f, y + h * 0.5f}; }
};

// Affine 2D transform: p' = (a*x + c*y + tx, b*x + d*y + ty).
struct Transform2D {
  float a = 1.0f, b = 0.0f, c = 0.0f, d = 1.0f, tx = 0.0f, ty = 0.0f;

  static constexpr Transform2D identity() { return {}; }
  static constexpr Transform2D translate(float dx, float dy) {
    return {1.0f, 0.0f, 0.0f, 1.0f, dx, dy};
  }
  static constexpr Transform2D scale(float sx, float sy) {
    return {sx, 0.0f, 0.0f, sy, 0.0f, 0.0f};
  }
  // Counter-clockwise for a y-up frame (clockwise on screen, where y points down).
  static Transform2D rotate(float radians);

  constexpr Vec2 apply(Vec2 p) const {
    return {a * p.x + c * p.y + tx, b * p.x + d * p.y + ty};
  }
  // this * rhs: rhs is applied first, then this.
  Transform2D operator*(const Transform2D& rhs) const;
  constexpr float determinant() const { return a * d - b * c; }
  // False (and *out untouched) when the matrix is singular.
  bool inverse(Transform2D* out) const;
};
