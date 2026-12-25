#include "vce_geom.hh"

Transform2D Transform2D::rotate(float radians) {
  const float cs = std::cos(radians), sn = std::sin(radians);
  return {cs, sn, -sn, cs, 0.0f, 0.0f};
}

Transform2D Transform2D::operator*(const Transform2D& r) const {
  return {a * r.a + c * r.b,       b * r.a + d * r.b,
          a * r.c + c * r.d,       b * r.c + d * r.d,
          a * r.tx + c * r.ty + tx, b * r.tx + d * r.ty + ty};
}

bool Transform2D::inverse(Transform2D* out) const {
  const float det = determinant();
  if (!(std::fabs(det) > 1e-12f) || !out) return false;
  const float inv = 1.0f / det;
  Transform2D r;
  r.a  =  d * inv;
  r.b  = -b * inv;
  r.c  = -c * inv;
  r.d  =  a * inv;
  r.tx = -(r.a * tx + r.c * ty);
  r.ty = -(r.b * tx + r.d * ty);
  *out = r;
  return true;
}
