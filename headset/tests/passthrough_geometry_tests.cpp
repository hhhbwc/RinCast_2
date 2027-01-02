#include "../app/src/main/cpp/gfx/passthrough_geometry.h"

#include <cstdio>
#include <cstdlib>
#include <limits>

using namespace rv;

static void Check(bool condition, const char* message) {
    if (!condition) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}

int main() {
    // Horizontal, vertical, diagonal, and reversed arms must all produce finite,
    // correctly bounded geometry, with triangles confined to the appended mesh.
    for (Vec3 direction : {Vec3{1, 0, 0}, Vec3{0, 1, 0}, Vec3{0, 0, -1}, Vec3{-1, -2, 3}}) {
        std::vector<Vec3> vertices{{8, 9, 10}};
        std::vector<uint32_t> indices;
        const Vec3 a{1, 1.4f, -0.3f}, axis = Normalize(direction), b = a + axis * 0.3f;
        AppendArmCapsule(a, b, 0.075f, 0.05f, vertices, indices);
        Check(!indices.empty() && indices.size() % 3 == 0, "arm has triangles");
        for (uint32_t i : indices) Check(i >= 1 && i < vertices.size(), "indices respect append offset");
        for (size_t i = 1; i < vertices.size(); i++) {
            const auto& p = vertices[i];
            Check(std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z), "finite vertices");
            const float t = std::clamp(Dot(p - a, axis), 0.f, 0.3f);
            Check(Length(p - (a + axis * t)) <= 0.0751f, "mask stays within arm radius");
            Check(Dot(p - a, axis) >= -0.0751f && Dot(p - b, axis) <= 0.0501f, "end caps stay bounded");
        }
        const size_t count = vertices.size(), firstIndices = indices.size();
        AppendArmCapsule(b, b + axis * 0.25f, 0.05f, 0.035f, vertices, indices);
        for (size_t i = firstIndices; i < indices.size(); i++)
            Check(indices[i] >= count && indices[i] < vertices.size(), "forearm indices independent of upper arm");
    }
    std::vector<Vec3> vertices;
    std::vector<uint32_t> indices;
    for (Vec3 bad : {Vec3{}, Vec3{0, 0.01f, 0}, Vec3{0, 2, 0},
                     Vec3{std::numeric_limits<float>::quiet_NaN(), 0, 0},
                     Vec3{0, std::numeric_limits<float>::infinity(), 0}})
        AppendArmCapsule({}, bad, 0.075f, 0.05f, vertices, indices);
    Check(vertices.empty() && indices.empty(), "invalid joint estimates don't reveal the room");
    std::puts("Passthrough arm geometry tests passed");
}
