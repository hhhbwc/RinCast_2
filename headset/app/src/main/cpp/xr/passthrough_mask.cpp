#include "xr_context.h"

#include <algorithm>
#include "rc/platform.h"

namespace rv {
namespace {
template <typename T> T Proc(XrInstance instance, const char* name) {
    PFN_xrVoidFunction f = nullptr;
    xrGetInstanceProcAddr(instance, name, &f);
    return reinterpret_cast<T>(f);
}
constexpr uint32_t kMaxVertices = 16000, kMaxTriangles = 24000;
}

void XrContext::DestroyPassthroughMask() {
    if (m_maskLayer) Proc<PFN_xrPassthroughLayerPauseFB>(m_instance, "xrPassthroughLayerPauseFB")(m_maskLayer);
    if (m_maskGeometry) Proc<PFN_xrDestroyGeometryInstanceFB>(m_instance, "xrDestroyGeometryInstanceFB")(m_maskGeometry);
    if (m_maskMesh) Proc<PFN_xrDestroyTriangleMeshFB>(m_instance, "xrDestroyTriangleMeshFB")(m_maskMesh);
    if (m_maskLayer) Proc<PFN_xrDestroyPassthroughLayerFB>(m_instance, "xrDestroyPassthroughLayerFB")(m_maskLayer);
    m_maskGeometry = XR_NULL_HANDLE;
    m_maskMesh = XR_NULL_HANDLE;
    m_maskLayer = XR_NULL_HANDLE;
    m_maskVertexCapacity = m_maskTriangleCapacity = m_maskVertexCount = 0;
    m_maskIndices.clear();
    if (m_maskActive && !m_passthroughActive)
        Proc<PFN_xrPassthroughPauseFB>(m_instance, "xrPassthroughPauseFB")(m_passthrough);
    m_maskActive = false;
}

bool XrContext::UpdatePassthroughMask(const std::vector<XrVector3f>& vertices,
                                     const std::vector<uint32_t>& indices, XrTime time) {
    auto pause = [&] {
        if (m_maskActive) {
            Proc<PFN_xrPassthroughLayerPauseFB>(m_instance, "xrPassthroughLayerPauseFB")(m_maskLayer);
            if (!m_passthroughActive) Proc<PFN_xrPassthroughPauseFB>(m_instance, "xrPassthroughPauseFB")(m_passthrough);
        }
        m_maskActive = false;
    };
    if (!PassthroughMaskSupported() || vertices.empty() || indices.empty()) {
        pause();
        return false;
    }
    if (vertices.size() > kMaxVertices || indices.size() > kMaxTriangles * 3 || indices.size() % 3) {
        pause();
        m_maskError = "Passthrough mask exceeds the geometry limit";
        return false;
    }
    const int64_t now = rc::NowNs();
    if (now < m_maskRetryNs) { pause(); return false; }
    // Cache function addresses: this path runs at the headset's display rate.
    if (!m_maskBegin) {
        m_maskBegin = Proc<PFN_xrTriangleMeshBeginUpdateFB>(m_instance, "xrTriangleMeshBeginUpdateFB");
        m_maskGetVertices = Proc<PFN_xrTriangleMeshGetVertexBufferFB>(m_instance, "xrTriangleMeshGetVertexBufferFB");
        m_maskGetIndices = Proc<PFN_xrTriangleMeshGetIndexBufferFB>(m_instance, "xrTriangleMeshGetIndexBufferFB");
        m_maskEnd = Proc<PFN_xrTriangleMeshEndUpdateFB>(m_instance, "xrTriangleMeshEndUpdateFB");
        m_maskBeginVertices = Proc<PFN_xrTriangleMeshBeginVertexBufferUpdateFB>(m_instance, "xrTriangleMeshBeginVertexBufferUpdateFB");
        m_maskEndVertices = Proc<PFN_xrTriangleMeshEndVertexBufferUpdateFB>(m_instance, "xrTriangleMeshEndVertexBufferUpdateFB");
        m_maskTransform = Proc<PFN_xrGeometryInstanceSetTransformFB>(m_instance, "xrGeometryInstanceSetTransformFB");
    }
    auto fail = [&](const char* operation, XrResult result) {
        m_maskError = std::string(operation) + ": " + XrResultString(result);
        RC_LOGW("Passthrough mask failed at %s: %s (%d); %zu vertices, %zu triangles; retrying in five seconds",
                operation, XrResultString(result), int(result), vertices.size(), indices.size() / 3);
        DestroyPassthroughMask();
        m_maskRetryNs = now + 5'000'000'000LL;
        return false;
    };
    if (!m_maskBegin || !m_maskGetVertices || !m_maskGetIndices || !m_maskEnd || !m_maskTransform ||
        !m_maskBeginVertices || !m_maskEndVertices) return fail("Loading mesh functions", XR_ERROR_FUNCTION_UNSUPPORTED);
    // Reserve only the geometry we actually use. A fixed 16k/24k reservation can
    // exhaust passthrough resources even though a tracked hand is much smaller.
    if (m_maskMesh && (vertices.size() > m_maskVertexCapacity || indices.size() / 3 > m_maskTriangleCapacity))
        DestroyPassthroughMask();
    XrResult result;
    if (!m_maskLayer) {
        auto createLayer = Proc<PFN_xrCreatePassthroughLayerFB>(m_instance, "xrCreatePassthroughLayerFB");
        auto createMesh = Proc<PFN_xrCreateTriangleMeshFB>(m_instance, "xrCreateTriangleMeshFB");
        if (!createLayer || !createMesh) return fail("Loading creation functions", XR_ERROR_FUNCTION_UNSUPPORTED);
        XrPassthroughLayerCreateInfoFB layer{XR_TYPE_PASSTHROUGH_LAYER_CREATE_INFO_FB};
        layer.passthrough = m_passthrough;
        layer.purpose = XR_PASSTHROUGH_LAYER_PURPOSE_PROJECTED_FB;
        if (XR_FAILED(result = createLayer(m_session, &layer, &m_maskLayer))) return fail("xrCreatePassthroughLayerFB", result);
        auto setStyle = Proc<PFN_xrPassthroughLayerSetStyleFB>(m_instance, "xrPassthroughLayerSetStyleFB");
        if (!setStyle) return fail("xrPassthroughLayerSetStyleFB", XR_ERROR_FUNCTION_UNSUPPORTED);
        XrPassthroughStyleFB style{XR_TYPE_PASSTHROUGH_STYLE_FB};
        style.textureOpacityFactor = 1;
        if (XR_FAILED(result = setStyle(m_maskLayer, &style))) return fail("xrPassthroughLayerSetStyleFB", result);
        XrTriangleMeshCreateInfoFB mesh{XR_TYPE_TRIANGLE_MESH_CREATE_INFO_FB};
        mesh.flags = XR_TRIANGLE_MESH_MUTABLE_BIT_FB;
        mesh.windingOrder = XR_WINDING_ORDER_UNKNOWN_FB;
        mesh.vertexCount = uint32_t(vertices.size());
        mesh.triangleCount = uint32_t(indices.size() / 3);
        if (XR_FAILED(result = createMesh(m_session, &mesh, &m_maskMesh))) return fail("xrCreateTriangleMeshFB", result);
        m_maskVertexCapacity = mesh.vertexCount;
        m_maskTriangleCapacity = mesh.triangleCount;
    }
    const bool sameTopology = m_maskVertexCount == vertices.size() && m_maskIndices == indices;
    if (sameTopology) {
        uint32_t count = 0;
        if (XR_FAILED(result = m_maskBeginVertices(m_maskMesh, &count))) return fail("xrTriangleMeshBeginVertexBufferUpdateFB", result);
    } else if (XR_FAILED(result = m_maskBegin(m_maskMesh))) return fail("xrTriangleMeshBeginUpdateFB", result);
    XrVector3f* vertexBuffer = nullptr;
    uint32_t* indexBuffer = nullptr;
    if (XR_FAILED(result = m_maskGetVertices(m_maskMesh, &vertexBuffer))) return fail("xrTriangleMeshGetVertexBufferFB", result);
    std::copy(vertices.begin(), vertices.end(), vertexBuffer);
    if (sameTopology) {
        if (XR_FAILED(result = m_maskEndVertices(m_maskMesh))) return fail("xrTriangleMeshEndVertexBufferUpdateFB", result);
    } else {
        if (XR_FAILED(result = m_maskGetIndices(m_maskMesh, &indexBuffer))) return fail("xrTriangleMeshGetIndexBufferFB", result);
        std::copy(indices.begin(), indices.end(), indexBuffer);
        if (XR_FAILED(result = m_maskEnd(m_maskMesh, uint32_t(vertices.size()), uint32_t(indices.size() / 3))))
            return fail("xrTriangleMeshEndUpdateFB", result);
        m_maskVertexCount = uint32_t(vertices.size());
        m_maskIndices = indices;
    }
    if (!m_maskGeometry) {
        auto createGeometry = Proc<PFN_xrCreateGeometryInstanceFB>(m_instance, "xrCreateGeometryInstanceFB");
        if (!createGeometry) return fail("xrCreateGeometryInstanceFB", XR_ERROR_FUNCTION_UNSUPPORTED);
        XrGeometryInstanceCreateInfoFB geometry{XR_TYPE_GEOMETRY_INSTANCE_CREATE_INFO_FB};
        geometry.layer = m_maskLayer;
        geometry.mesh = m_maskMesh;
        geometry.baseSpace = m_appSpace;
        geometry.pose.orientation.w = 1;
        geometry.scale = {1, 1, 1};
        if (XR_FAILED(result = createGeometry(m_session, &geometry, &m_maskGeometry))) return fail("xrCreateGeometryInstanceFB", result);
    }
    XrGeometryInstanceTransformFB t{XR_TYPE_GEOMETRY_INSTANCE_TRANSFORM_FB};
    t.baseSpace = m_appSpace;
    t.time = time;
    t.pose.orientation.w = 1;
    t.scale = {1, 1, 1};
    if (XR_FAILED(result = m_maskTransform(m_maskGeometry, &t))) return fail("xrGeometryInstanceSetTransformFB", result);
    if (!m_maskActive) {
        if (!m_passthroughActive && XR_FAILED(result = Proc<PFN_xrPassthroughStartFB>(m_instance, "xrPassthroughStartFB")(m_passthrough)))
            return fail("xrPassthroughStartFB", result);
        if (XR_FAILED(result = Proc<PFN_xrPassthroughLayerResumeFB>(m_instance, "xrPassthroughLayerResumeFB")(m_maskLayer))) {
            if (!m_passthroughActive) Proc<PFN_xrPassthroughPauseFB>(m_instance, "xrPassthroughPauseFB")(m_passthrough);
            return fail("xrPassthroughLayerResumeFB", result);
        }
        m_maskActive = true;
        RC_LOGI("Passthrough hand/arm mask started: %zu vertices, %zu triangles", vertices.size(), indices.size() / 3);
    }
    m_maskError.clear();
    return true;
}
}  // namespace rv
