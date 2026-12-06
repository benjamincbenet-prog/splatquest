// Minimal vector math: column-major 4x4 matrices (GLSL layout), right-handed, Y up, -Z forward.
#pragma once
#include <cmath>

struct Vec3 {
  float x = 0, y = 0, z = 0;
  Vec3() = default;
  Vec3(float x_, float y_, float z_) : x(x_), y(y_), z(z_) {}
  Vec3 operator+(Vec3 o) const { return {x + o.x, y + o.y, z + o.z}; }
  Vec3 operator-(Vec3 o) const { return {x - o.x, y - o.y, z - o.z}; }
  Vec3 operator*(float s) const { return {x * s, y * s, z * s}; }
  Vec3 operator-() const { return {-x, -y, -z}; }
  Vec3& operator+=(Vec3 o) { x += o.x; y += o.y; z += o.z; return *this; }
  Vec3& operator-=(Vec3 o) { x -= o.x; y -= o.y; z -= o.z; return *this; }
};
inline float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
inline Vec3 cross(Vec3 a, Vec3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
inline float length(Vec3 a) { return std::sqrt(dot(a, a)); }
inline Vec3 normalize(Vec3 a) { float l = length(a); return l > 0 ? a * (1 / l) : Vec3(0, 0, 0); }

struct Quat {
  float x = 0, y = 0, z = 0, w = 1;
  Quat() = default;
  Quat(float x_, float y_, float z_, float w_) : x(x_), y(y_), z(z_), w(w_) {}
  static Quat axisAngle(Vec3 axis, float a) {
    float s = std::sin(a / 2);
    return {axis.x * s, axis.y * s, axis.z * s, std::cos(a / 2)};
  }
  Quat operator*(Quat b) const {
    return {w * b.x + x * b.w + y * b.z - z * b.y, w * b.y - x * b.z + y * b.w + z * b.x,
            w * b.z + x * b.y - y * b.x + z * b.w, w * b.w - x * b.x - y * b.y - z * b.z};
  }
  Quat conj() const { return {-x, -y, -z, w}; }
  Vec3 rotate(Vec3 v) const {
    Vec3 q(x, y, z);
    Vec3 t = cross(q, v) * 2;
    return v + t * w + cross(q, t);
  }
  Quat normalized() const {
    float l = std::sqrt(x * x + y * y + z * z + w * w);
    return l > 0 ? Quat(x / l, y / l, z / l, w / l) : Quat();
  }
  // Shortest rotation taking direction a to direction b.
  static Quat fromTo(Vec3 a, Vec3 b) {
    a = normalize(a);
    b = normalize(b);
    float d = dot(a, b);
    if (d < -0.99999f) {
      Vec3 axis = cross(Vec3(1, 0, 0), a);
      if (dot(axis, axis) < 1e-6f) axis = cross(Vec3(0, 1, 0), a);
      return axisAngle(normalize(axis), 3.14159265f);
    }
    Vec3 c = cross(a, b);
    return Quat(c.x, c.y, c.z, 1 + d).normalized();
  }
  static Quat slerp(Quat a, Quat b, float t) {
    float d = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (d < 0) { b = Quat(-b.x, -b.y, -b.z, -b.w); d = -d; }
    if (d > 0.9995f)
      return Quat(a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t).normalized();
    float th = std::acos(d), s = std::sin(th);
    float wa = std::sin((1 - t) * th) / s, wb = std::sin(t * th) / s;
    return Quat(a.x * wa + b.x * wb, a.y * wa + b.y * wb, a.z * wa + b.z * wb, a.w * wa + b.w * wb);
  }
};

// Yaw (rotation about +Y) of a quaternion's forward vector.
inline float yawOf(Quat q) {
  Vec3 f = q.rotate({0, 0, -1});
  return std::atan2(-f.x, -f.z);
}

struct Mat4 {
  float m[16];  // column-major
  static Mat4 identity() {
    Mat4 r{};
    r.m[0] = r.m[5] = r.m[10] = r.m[15] = 1;
    return r;
  }
  float& at(int row, int col) { return m[col * 4 + row]; }
  float at(int row, int col) const { return m[col * 4 + row]; }
  Mat4 operator*(const Mat4& b) const {
    Mat4 r{};
    for (int c = 0; c < 4; c++)
      for (int rr = 0; rr < 4; rr++) {
        float s = 0;
        for (int k = 0; k < 4; k++) s += at(rr, k) * b.at(k, c);
        r.m[c * 4 + rr] = s;
      }
    return r;
  }
  Vec3 point(Vec3 p) const {
    return {at(0, 0) * p.x + at(0, 1) * p.y + at(0, 2) * p.z + at(0, 3),
            at(1, 0) * p.x + at(1, 1) * p.y + at(1, 2) * p.z + at(1, 3),
            at(2, 0) * p.x + at(2, 1) * p.y + at(2, 2) * p.z + at(2, 3)};
  }
  Vec3 dir(Vec3 p) const {
    return {at(0, 0) * p.x + at(0, 1) * p.y + at(0, 2) * p.z, at(1, 0) * p.x + at(1, 1) * p.y + at(1, 2) * p.z,
            at(2, 0) * p.x + at(2, 1) * p.y + at(2, 2) * p.z};
  }
  // Translation * rotation * uniform scale.
  static Mat4 trs(Vec3 t, Quat q, float s) {
    Mat4 r = identity();
    float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
    float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z, wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
    r.at(0, 0) = (1 - 2 * (yy + zz)) * s; r.at(0, 1) = 2 * (xy - wz) * s;       r.at(0, 2) = 2 * (xz + wy) * s;
    r.at(1, 0) = 2 * (xy + wz) * s;       r.at(1, 1) = (1 - 2 * (xx + zz)) * s; r.at(1, 2) = 2 * (yz - wx) * s;
    r.at(2, 0) = 2 * (xz - wy) * s;       r.at(2, 1) = 2 * (yz + wx) * s;       r.at(2, 2) = (1 - 2 * (xx + yy)) * s;
    r.at(0, 3) = t.x; r.at(1, 3) = t.y; r.at(2, 3) = t.z;
    return r;
  }
  // Translation * rotation * per-axis scale.
  static Mat4 trs3(Vec3 t, Quat q, Vec3 s) {
    Mat4 r = trs(t, q, 1);
    for (int i = 0; i < 3; i++) {
      r.at(i, 0) *= s.x;
      r.at(i, 1) *= s.y;
      r.at(i, 2) *= s.z;
    }
    return r;
  }
  Vec3 translation() const { return {at(0, 3), at(1, 3), at(2, 3)}; }
  Vec3 axisLengths() const {
    return {length(Vec3(at(0, 0), at(1, 0), at(2, 0))), length(Vec3(at(0, 1), at(1, 1), at(2, 1))),
            length(Vec3(at(0, 2), at(1, 2), at(2, 2)))};
  }
  // Rotation part (scale removed), as a quaternion.
  Quat rotation() const {
    Vec3 s = axisLengths();
    float m00 = at(0, 0) / s.x, m01 = at(0, 1) / s.y, m02 = at(0, 2) / s.z;
    float m10 = at(1, 0) / s.x, m11 = at(1, 1) / s.y, m12 = at(1, 2) / s.z;
    float m20 = at(2, 0) / s.x, m21 = at(2, 1) / s.y, m22 = at(2, 2) / s.z;
    float tr = m00 + m11 + m22;
    Quat q;
    if (tr > 0) {
      float k = std::sqrt(tr + 1) * 2;
      q = Quat((m21 - m12) / k, (m02 - m20) / k, (m10 - m01) / k, 0.25f * k);
    } else if (m00 > m11 && m00 > m22) {
      float k = std::sqrt(1 + m00 - m11 - m22) * 2;
      q = Quat(0.25f * k, (m01 + m10) / k, (m02 + m20) / k, (m21 - m12) / k);
    } else if (m11 > m22) {
      float k = std::sqrt(1 + m11 - m00 - m22) * 2;
      q = Quat((m01 + m10) / k, 0.25f * k, (m12 + m21) / k, (m02 - m20) / k);
    } else {
      float k = std::sqrt(1 + m22 - m00 - m11) * 2;
      q = Quat((m02 + m20) / k, (m12 + m21) / k, 0.25f * k, (m10 - m01) / k);
    }
    return q.normalized();
  }
  // General inverse (affine matrices).
  Mat4 inverse() const {
    // 3x3 inverse of the linear part, then the translation.
    float a = at(0, 0), b = at(0, 1), c = at(0, 2), d = at(1, 0), e = at(1, 1), f = at(1, 2), g = at(2, 0), h = at(2, 1), i = at(2, 2);
    float A = e * i - f * h, B = -(d * i - f * g), C = d * h - e * g;
    float det = a * A + b * B + c * C;
    float inv = std::fabs(det) > 1e-20f ? 1 / det : 0;
    Mat4 r = identity();
    r.at(0, 0) = A * inv; r.at(0, 1) = -(b * i - c * h) * inv; r.at(0, 2) = (b * f - c * e) * inv;
    r.at(1, 0) = B * inv; r.at(1, 1) = (a * i - c * g) * inv;  r.at(1, 2) = -(a * f - c * d) * inv;
    r.at(2, 0) = C * inv; r.at(2, 1) = -(a * h - b * g) * inv; r.at(2, 2) = (a * e - b * d) * inv;
    Vec3 t = r.dir(translation());
    r.at(0, 3) = -t.x; r.at(1, 3) = -t.y; r.at(2, 3) = -t.z;
    return r;
  }
  // Inverse of a TRS matrix with uniform scale.
  Mat4 inverseTRS() const {
    float s2 = at(0, 0) * at(0, 0) + at(1, 0) * at(1, 0) + at(2, 0) * at(2, 0);
    Mat4 r = identity();
    for (int i = 0; i < 3; i++)
      for (int j = 0; j < 3; j++) r.at(i, j) = at(j, i) / s2;
    Vec3 t(at(0, 3), at(1, 3), at(2, 3));
    Vec3 it = r.dir(t);
    r.at(0, 3) = -it.x; r.at(1, 3) = -it.y; r.at(2, 3) = -it.z;
    return r;
  }
  // Vulkan clip space (y down, z in [0,1]) from OpenXR asymmetric field-of-view angles.
  static Mat4 projection(float left, float right, float up, float down, float nearZ) {
    float l = std::tan(left), r = std::tan(right), u = std::tan(up), d = std::tan(down);
    float w = r - l, h = d - u;  // h negative: flips y for Vulkan
    Mat4 p{};
    p.at(0, 0) = 2 / w; p.at(0, 2) = (r + l) / w;
    p.at(1, 1) = 2 / h; p.at(1, 2) = (u + d) / h;
    // Infinite far plane, reversed Z: z_ndc = near / -z_view
    p.at(2, 2) = 0; p.at(2, 3) = nearZ;
    p.at(3, 2) = -1;
    return p;
  }
};
