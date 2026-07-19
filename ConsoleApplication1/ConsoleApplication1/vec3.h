// ==================== vec3.h ====================
#ifndef VEC3_H
#define VEC3_H

#include <cmath>

struct Vec3 {
    double x = 0, y = 0, z = 0;

    Vec3() = default;
    Vec3(double X, double Y, double Z) : x(X), y(Y), z(Z) {}

    Vec3& operator+=(const Vec3& b) { x += b.x; y += b.y; z += b.z; return *this; }
    Vec3& operator-=(const Vec3& b) { x -= b.x; y -= b.y; z -= b.z; return *this; }
    Vec3& operator*=(double s) { x *= s; y *= s; z *= s; return *this; }
    Vec3& operator/=(double s) { return *this *= (1.0 / s); }

    friend Vec3 operator+(Vec3 a, const Vec3& b) { a += b; return a; }
    friend Vec3 operator-(Vec3 a, const Vec3& b) { a -= b; return a; }
    friend Vec3 operator*(Vec3 a, double s) { a *= s; return a; }
    friend Vec3 operator*(double s, const Vec3& a) { return a * s; }
    friend Vec3 operator/(Vec3 a, double s) { a /= s; return a; }

    double magnitude() const { return std::sqrt(x * x + y * y + z * z); }
    double magnitude_squared() const { return x * x + y * y + z * z; }
    Vec3 normalized() const {
        double m = magnitude();
        return m > 0 ? (*this / m) : Vec3(0, 0, 0);
    }
    double dot(const Vec3& b) const { return x * b.x + y * b.y + z * b.z; }

    // NEW: Cross product
    Vec3 cross(const Vec3& b) const {
        return Vec3(
            y * b.z - z * b.y,
            z * b.x - x * b.z,
            x * b.y - y * b.x
        );
    }

    // NEW: Rotate around Z axis
    Vec3 rotate_z(double phi) const {
        double cos_phi = std::cos(phi);
        double sin_phi = std::sin(phi);
        return Vec3(
            x * cos_phi - y * sin_phi,
            x * sin_phi + y * cos_phi,
            z
        );
    }
};

#endif



