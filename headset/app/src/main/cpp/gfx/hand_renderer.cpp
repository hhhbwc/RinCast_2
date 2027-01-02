#include "hand_renderer.h"

#include <cstddef>
#include <cmath>

#include "rc/platform.h"

namespace rv {

static const char* kHandVs = R"(
layout(location = 0) in vec3 aPosition;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in ivec4 aJoints;
layout(location = 3) in vec4 aWeights;
uniform mat4 uViewProj;
uniform mat4 uJoints[26];
out vec3 vPosition;
out vec3 vNormal;
void main() {
    mat4 skin = uJoints[aJoints.x] * aWeights.x + uJoints[aJoints.y] * aWeights.y
              + uJoints[aJoints.z] * aWeights.z + uJoints[aJoints.w] * aWeights.w;
    vec4 p = skin * vec4(aPosition, 1.0);
    vPosition = p.xyz;
    vNormal = mat3(skin) * aNormal;
    gl_Position = uViewProj * p;
}
)";

static const char* kHandFs = R"(
in vec3 vPosition;
in vec3 vNormal;
uniform vec3 uEye;
out vec4 oColor;
void main() {
    vec3 n = normalize(vNormal);
    if (!gl_FrontFacing) n = -n;
    float light = 0.35 + 0.65 * max(dot(n, normalize(vec3(-0.3, 0.8, 0.5))), 0.0);
    float rim = pow(1.0 - max(dot(n, normalize(uEye - vPosition)), 0.0), 3.0);
    vec3 color = vec3(0.58, 0.68, 0.82) * light + vec3(0.15, 0.28, 0.42) * rim;
    oColor = vec4(color, 1.0);
}
)";

bool HandRenderer::Init() {
    static_assert(XR_HAND_JOINT_COUNT_EXT == 26);
    m_program = std::make_unique<Program>();
    m_ready = m_program->Build(kHandVs, kHandFs, "tracked hands");
    return m_ready;
}

void HandRenderer::Destroy() {
    for (auto& h : m_hands) {
        if (h.vao) glDeleteVertexArrays(1, &h.vao);
        if (h.vbo) glDeleteBuffers(1, &h.vbo);
        if (h.ibo) glDeleteBuffers(1, &h.ibo);
        h = {};
    }
    m_ready = false;
    m_program.reset();
}

bool HandRenderer::LoadMesh(const XrInput& input, int side) {
    XrHandTrackingMeshFB mesh{XR_TYPE_HAND_TRACKING_MESH_FB};
    if (!input.GetHandMesh(side, mesh)) return false;
    if (mesh.jointCountOutput != XR_HAND_JOINT_COUNT_EXT || !mesh.vertexCountOutput ||
        mesh.vertexCountOutput > 65535 || !mesh.indexCountOutput || mesh.indexCountOutput > 1000000 ||
        mesh.indexCountOutput % 3) return false;

    XrPosef bind[XR_HAND_JOINT_COUNT_EXT];
    float radii[XR_HAND_JOINT_COUNT_EXT];
    XrHandJointEXT parents[XR_HAND_JOINT_COUNT_EXT];
    std::vector<XrVector3f> positions(mesh.vertexCountOutput), normals(mesh.vertexCountOutput);
    std::vector<XrVector2f> uvs(mesh.vertexCountOutput);
    std::vector<XrVector4sFB> joints(mesh.vertexCountOutput);
    std::vector<XrVector4f> weights(mesh.vertexCountOutput);
    std::vector<int16_t> indices(mesh.indexCountOutput);
    mesh.jointCapacityInput = XR_HAND_JOINT_COUNT_EXT;
    mesh.jointBindPoses = bind;
    mesh.jointRadii = radii;
    mesh.jointParents = parents;
    mesh.vertexCapacityInput = uint32_t(positions.size());
    mesh.vertexPositions = positions.data();
    mesh.vertexNormals = normals.data();
    mesh.vertexUVs = uvs.data();
    mesh.vertexBlendIndices = joints.data();
    mesh.vertexBlendWeights = weights.data();
    mesh.indexCapacityInput = uint32_t(indices.size());
    mesh.indices = indices.data();
    if (!input.GetHandMesh(side, mesh)) return false;

    std::vector<Vertex> vertices(positions.size());
    for (size_t i = 0; i < vertices.size(); i++) {
        auto& v = vertices[i];
        v.position = positions[i];
        v.normal = normals[i];
        const auto& j = joints[i];
        const auto& w = weights[i];
        const int16_t ji[] = {j.x, j.y, j.z, j.w};
        const float wi[] = {w.x, w.y, w.z, w.w};
        float sum = 0;
        for (int k = 0; k < 4; k++) {
            if (!std::isfinite(wi[k]) || wi[k] < 0) return false;
            // Zero-weight influences may have no joint. The shader still indexes them.
            if (wi[k] > 0 && (ji[k] < 0 || ji[k] >= XR_HAND_JOINT_COUNT_EXT)) return false;
            v.joints[k] = wi[k] > 0 ? ji[k] : 0;
            v.weights[k] = wi[k];
            sum += wi[k];
        }
        if (sum < 1e-6f || !std::isfinite(sum)) return false;
        for (float& wgt : v.weights) wgt /= sum;
    }
    for (int16_t index : indices)
        if (uint16_t(index) >= vertices.size()) return false;

    auto& h = m_hands[side];
    for (int j = 0; j < XR_HAND_JOINT_COUNT_EXT; j++) h.inverseBind[j] = Mat4::FromPose(ToPose(bind[j]).Inverse());
    glGenVertexArrays(1, &h.vao);
    glGenBuffers(1, &h.vbo);
    glGenBuffers(1, &h.ibo);
    glBindVertexArray(h.vao);
    glBindBuffer(GL_ARRAY_BUFFER, h.vbo);
    glBufferData(GL_ARRAY_BUFFER, vertices.size() * sizeof(Vertex), vertices.data(), GL_STATIC_DRAW);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, h.ibo);
    glBufferData(GL_ELEMENT_ARRAY_BUFFER, indices.size() * sizeof(int16_t), indices.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, position)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, normal)));
    glEnableVertexAttribArray(2);
    glVertexAttribIPointer(2, 4, GL_SHORT, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, joints)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), reinterpret_cast<void*>(offsetof(Vertex, weights)));
    glBindVertexArray(0);
    h.indexCount = GLsizei(indices.size());
    RC_LOGI("Hand mesh %s: %zu vertices, %zu triangles", side ? "right" : "left", vertices.size(), indices.size() / 3);
    h.vertices = std::move(vertices);
    h.indices = std::move(indices);
    return true;
}

void HandRenderer::Update(const XrInput& input, XrTime time, bool visible) {
    const int64_t now = rc::NowNs();
    for (int side = 0; side < 2; side++) {
        auto& h = m_hands[side];
        h.visible = false;
        const auto& in = input.Hand(side);
        if (!m_ready || !visible || !in.active || !in.isHand || in.held) continue;
        // Permission may be granted after startup. Geometry is immutable once loaded.
        if (!h.vao && now >= h.retryNs) {
            h.retryNs = now + 1'000'000'000LL;
            LoadMesh(input, side);
        }
        if (!h.vao) continue;
        rc::Pose joints[rc::kHandJointCount];
        float scale = 1;
        if (!input.LocateHandJoints(side, time, joints, &scale) || !std::isfinite(scale) || scale <= 0) continue;
        for (int j = 0; j < XR_HAND_JOINT_COUNT_EXT; j++) {
            const auto& p = joints[j];
            const Pose pose{{p.orientation[0], p.orientation[1], p.orientation[2], p.orientation[3]},
                            {p.position[0], p.position[1], p.position[2]}};
            // Joint translations already include the runtime's hand size; scale the bind-space offsets too.
            h.skin[j] = Mat4::FromPose(pose, {scale, scale, scale}) * h.inverseBind[j];
        }
        h.visible = true;
    }
}

void HandRenderer::AppendPassthroughMesh(std::vector<XrVector3f>& positions, std::vector<uint32_t>& indices,float margin) const {
    for (const auto& h : m_hands) {
        if (!h.visible) continue;
        const uint32_t base = uint32_t(positions.size());
        for (const auto& v : h.vertices) {
            Vec3 p, n;
            const Vec3 rest{v.position.x, v.position.y, v.position.z};
            const Vec3 normal{v.normal.x, v.normal.y, v.normal.z};
            for (int k = 0; k < 4; k++) {
                const Mat4& skin = h.skin[v.joints[k]];
                p += skin.TransformPoint(rest) * v.weights[k];
                n += (skin.TransformPoint(normal) - skin.TransformPoint({})) * v.weights[k];
            }
            // A small margin covers camera/tracking misalignment at the silhouette.
            p += Normalize(n) * margin;
            positions.push_back({p.x, p.y, p.z});
        }
        for (int16_t i : h.indices) indices.push_back(base + uint16_t(i));
    }
}

void HandRenderer::Draw(const Mat4& viewProj, const Vec3& eye) {
    if (!m_ready || (!m_hands[0].visible && !m_hands[1].visible)) return;
    const bool depth = glIsEnabled(GL_DEPTH_TEST), cull = glIsEnabled(GL_CULL_FACE), blend = glIsEnabled(GL_BLEND);
    GLboolean depthMask;
    GLint depthFunc;
    glGetBooleanv(GL_DEPTH_WRITEMASK, &depthMask);
    glGetIntegerv(GL_DEPTH_FUNC, &depthFunc);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glDepthMask(GL_TRUE);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    m_program->Use();
    glUniformMatrix4fv(m_program->Uniform("uViewProj"), 1, GL_FALSE, viewProj.m);
    glUniform3f(m_program->Uniform("uEye"), eye.x, eye.y, eye.z);
    for (const auto& h : m_hands) {
        if (!h.visible) continue;
        glUniformMatrix4fv(m_program->Uniform("uJoints[0]"), XR_HAND_JOINT_COUNT_EXT, GL_FALSE, h.skin[0].m);
        glBindVertexArray(h.vao);
        glDrawElements(GL_TRIANGLES, h.indexCount, GL_UNSIGNED_SHORT, nullptr);
    }
    glBindVertexArray(0);
    glDepthMask(depthMask);
    glDepthFunc(depthFunc);
    if (!depth) glDisable(GL_DEPTH_TEST);
    if (cull) glEnable(GL_CULL_FACE);
    if (blend) glEnable(GL_BLEND);
}

}  // namespace rv
