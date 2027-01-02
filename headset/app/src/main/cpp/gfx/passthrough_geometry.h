// Geometry for the projected camera mask. Arms are tapered capsules, not camera segmentation.
#pragma once

#include "math.h"
#include <cstdint>
#include <vector>

namespace rv {

template <typename Point>
void AppendArmCapsule(const Vec3& a, const Vec3& b, float ra, float rb,
                      std::vector<Point>& vertices, std::vector<uint32_t>& indices) {
    const float length = Length(b - a);
    if (!std::isfinite(length) || length < 0.08f || length > 0.65f) return;
    const Vec3 axis = (b - a) * (1.f / length);
    const Vec3 right = Normalize(Cross(axis, std::fabs(axis.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0}));
    const Vec3 up = Cross(axis, right);
    constexpr int segments = 12, rings = 6;
    const Vec3 centers[rings] = {a - axis * ra, a - axis * (ra * 0.7071f), a,
                                b, b + axis * (rb * 0.7071f), b + axis * rb};
    const float radii[rings] = {0, ra * 0.7071f, ra, rb, rb * 0.7071f, 0};
    const uint32_t base = uint32_t(vertices.size());
    for (int ring = 0; ring < rings; ring++) {
        for (int s = 0; s < segments; s++) {
            const float angle = 2 * kPi * s / segments;
            const Vec3 p = centers[ring] + (right * std::cos(angle) + up * std::sin(angle)) * radii[ring];
            vertices.push_back({p.x, p.y, p.z});
        }
    }
    for (int ring = 0; ring < rings - 1; ring++) {
        for (int s = 0; s < segments; s++) {
            const uint32_t a0 = base + ring * segments + s;
            const uint32_t a1 = base + ring * segments + (s + 1) % segments;
            indices.insert(indices.end(), {a0, a1, a0 + segments, a1, a1 + segments, a0 + segments});
        }
    }
}
}  // namespace rv
