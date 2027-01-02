// Skinned hands supplied by the OpenXR runtime, with no bundled model or SDK assets.
#pragma once

#include <memory>

#include "gl.h"
#include "math.h"
#include "../xr/xr_input.h"

namespace rv {

class HandRenderer {
   public:
    bool Init();
    void Destroy();  // before the GL context is destroyed
    void Update(const XrInput& input, XrTime time, bool visible);
    void Draw(const Mat4& viewProj, const Vec3& eye);
    bool Visible(int hand) const { return m_hands[hand].visible; }
    uint32_t VertexCount(int hand) const { return m_hands[hand].visible ? uint32_t(m_hands[hand].vertices.size()) : 0; }
    void AppendPassthroughMesh(std::vector<XrVector3f>& positions, std::vector<uint32_t>& indices,float margin=.005f) const;

   private:
    struct Vertex {
        XrVector3f position, normal;
        int16_t joints[4];
        float weights[4];
    };
    struct Hand {
        GLuint vao = 0, vbo = 0, ibo = 0;
        GLsizei indexCount = 0;
        bool visible = false;
        int64_t retryNs = 0;
        Mat4 inverseBind[XR_HAND_JOINT_COUNT_EXT];
        Mat4 skin[XR_HAND_JOINT_COUNT_EXT];
        std::vector<Vertex> vertices;
        std::vector<int16_t> indices;
    };
    bool LoadMesh(const XrInput& input, int side);
    std::unique_ptr<Program> m_program;
    bool m_ready = false;
    Hand m_hands[2];
};

}  // namespace rv
