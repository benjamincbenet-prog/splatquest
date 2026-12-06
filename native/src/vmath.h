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
