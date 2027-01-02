#include "../app/src/main/cpp/xr/xr_context.h"
#include "rc/platform.h"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static void Check(bool ok, const char* message) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}
static int64_t now = 1;
static int creations = 0, topologyUpdates = 0, vertexUpdates = 0, starts = 0, pauses = 0;
static uint32_t vertexCount = 0;
static bool rejectCreation = false;
static std::vector<XrVector3f> vertexBuffer;
static std::vector<uint32_t> indexBuffer;
namespace rc {
int64_t NowNs() { return now; }
void Log(LogLevel, const char*, ...) {}
}
namespace rv {
const char* XrResultString(XrResult) { return "mock runtime error"; }
bool XrContext::HasExtension(const char* name) const {
    return std::find(m_extensions.begin(), m_extensions.end(), name) != m_extensions.end();
}
struct PassthroughMaskTest {
    static void Init(XrContext& xr) {
        xr.m_passthrough = reinterpret_cast<XrPassthroughFB>(1);
        xr.m_extensions = {XR_FB_TRIANGLE_MESH_EXTENSION_NAME, XR_FB_HAND_TRACKING_MESH_EXTENSION_NAME};
    }
    static void Cleanup(XrContext& xr) { xr.DestroyPassthroughMask(); }
    static void Background(XrContext& xr, bool on) { xr.m_passthroughActive = on; }
};
}
static XrResult XRAPI_CALL CreateLayer(XrSession, const XrPassthroughLayerCreateInfoFB* ci, XrPassthroughLayerFB* out) {
    Check(ci->purpose == XR_PASSTHROUGH_LAYER_PURPOSE_PROJECTED_FB, "projected layer");
    *out = reinterpret_cast<XrPassthroughLayerFB>(2); return XR_SUCCESS;
}
static XrResult XRAPI_CALL Style(XrPassthroughLayerFB, const XrPassthroughStyleFB* s) {
    Check(s->textureOpacityFactor == 1, "camera is opaque inside the mask"); return XR_SUCCESS;
}
static XrResult XRAPI_CALL CreateMesh(XrSession, const XrTriangleMeshCreateInfoFB* ci, XrTriangleMeshFB* out) {
    creations++;
    // Simulate a device with a finite passthrough resource budget: the previous
    // fixed reservation fails here, while the actual hand geometry fits.
    if (rejectCreation || ci->vertexCount > 5000 || ci->triangleCount > 5000) return XR_ERROR_INSUFFICIENT_RESOURCES_PASSTHROUGH_FB;
    Check(!ci->vertexBuffer && !ci->indexBuffer, "mutable mesh starts without buffers");
    vertexBuffer.resize(ci->vertexCount); indexBuffer.resize(ci->triangleCount * 3);
    *out = reinterpret_cast<XrTriangleMeshFB>(3); return XR_SUCCESS;
}
static XrResult XRAPI_CALL Begin(XrTriangleMeshFB) { topologyUpdates++; return XR_SUCCESS; }
static XrResult XRAPI_CALL Vertices(XrTriangleMeshFB, XrVector3f** p) { *p = vertexBuffer.data(); return XR_SUCCESS; }
static XrResult XRAPI_CALL Indices(XrTriangleMeshFB, uint32_t** p) { *p = indexBuffer.data(); return XR_SUCCESS; }
static XrResult XRAPI_CALL End(XrTriangleMeshFB, uint32_t v, uint32_t t) {
    Check(v <= vertexBuffer.size() && t * 3 <= indexBuffer.size(), "committed geometry fits allocation");
    vertexCount = v; return XR_SUCCESS;
}
static XrResult XRAPI_CALL BeginVertices(XrTriangleMeshFB, uint32_t* n) { vertexUpdates++; *n = vertexCount; return XR_SUCCESS; }
static XrResult XRAPI_CALL EndVertices(XrTriangleMeshFB) { return XR_SUCCESS; }
static XrResult XRAPI_CALL Geometry(XrSession, const XrGeometryInstanceCreateInfoFB*, XrGeometryInstanceFB* out) {
    *out = reinterpret_cast<XrGeometryInstanceFB>(4); return XR_SUCCESS;
}
static XrResult XRAPI_CALL Transform(XrGeometryInstanceFB, const XrGeometryInstanceTransformFB*) { return XR_SUCCESS; }
static XrResult XRAPI_CALL Start(XrPassthroughFB) { starts++; return XR_SUCCESS; }
static XrResult XRAPI_CALL Pause(XrPassthroughFB) { pauses++; return XR_SUCCESS; }
static XrResult XRAPI_CALL LayerOp(XrPassthroughLayerFB) { return XR_SUCCESS; }
static XrResult XRAPI_CALL DestroyMesh(XrTriangleMeshFB) { return XR_SUCCESS; }
static XrResult XRAPI_CALL DestroyGeometry(XrGeometryInstanceFB) { return XR_SUCCESS; }
static XrResult XRAPI_CALL Resolve(XrInstance, const char* name, PFN_xrVoidFunction* out) {
#define MAP(n, f) if (!std::strcmp(name, n)) { *out = reinterpret_cast<PFN_xrVoidFunction>(f); return XR_SUCCESS; }
    MAP("xrCreatePassthroughLayerFB", CreateLayer)
    MAP("xrPassthroughLayerSetStyleFB", Style)
    MAP("xrCreateTriangleMeshFB", CreateMesh)
    MAP("xrTriangleMeshBeginUpdateFB", Begin)
    MAP("xrTriangleMeshGetVertexBufferFB", Vertices)
    MAP("xrTriangleMeshGetIndexBufferFB", Indices)
    MAP("xrTriangleMeshEndUpdateFB", End)
    MAP("xrTriangleMeshBeginVertexBufferUpdateFB", BeginVertices)
    MAP("xrTriangleMeshEndVertexBufferUpdateFB", EndVertices)
    MAP("xrCreateGeometryInstanceFB", Geometry)
    MAP("xrGeometryInstanceSetTransformFB", Transform)
    MAP("xrPassthroughStartFB", Start)
    MAP("xrPassthroughPauseFB", Pause)
    MAP("xrPassthroughLayerResumeFB", LayerOp)
    MAP("xrPassthroughLayerPauseFB", LayerOp)
    MAP("xrDestroyPassthroughLayerFB", LayerOp)
    MAP("xrDestroyTriangleMeshFB", DestroyMesh)
    MAP("xrDestroyGeometryInstanceFB", DestroyGeometry)
#undef MAP
    *out = nullptr; return XR_ERROR_FUNCTION_UNSUPPORTED;
}
PFN_xrGetInstanceProcAddr xrGetInstanceProcAddr = Resolve;

int main() {
    rv::XrContext xr;
    rv::PassthroughMaskTest::Init(xr);
    std::vector<XrVector3f> v{{0, 0, -1}, {1, 0, -1}, {0, 1, -1}};
    std::vector<uint32_t> i{0, 1, 2};
    Check(xr.UpdatePassthroughMask(v, i, 1), "small mask starts on a constrained runtime");
    Check(vertexBuffer.size() == 3 && indexBuffer.size() == 3, "reserve only actual geometry");
    v[0].x = 0.25f;
    Check(xr.UpdatePassthroughMask(v, i, 2), "animated mask updates");
    Check(topologyUpdates == 1 && vertexUpdates == 1 && vertexBuffer[0].x == 0.25f, "animation only updates vertices");
    v.push_back({1, 1, -1}); i.insert(i.end(), {1, 2, 3});
    Check(xr.UpdatePassthroughMask(v, i, 3), "mask grows when another hand or arm appears");
    Check(creations == 2 && vertexBuffer.size() == 4, "growth reallocates capacity");
    xr.UpdatePassthroughMask({}, {}, 4);
    Check(!xr.PassthroughMaskActive() && pauses > 0, "tracking loss stops camera mask");
    Check(xr.UpdatePassthroughMask(v, i, 5), "tracking resumes");
    rv::PassthroughMaskTest::Background(xr, true);
    const int beforePause = pauses;
    xr.UpdatePassthroughMask({}, {}, 6);
    Check(pauses == beforePause, "tracking loss keeps full-room passthrough running");
    rv::PassthroughMaskTest::Cleanup(xr);
    rejectCreation = true;
    Check(!xr.UpdatePassthroughMask(v, i, 7), "runtime resource failure handled");
    Check(xr.PassthroughMaskError().find("xrCreateTriangleMeshFB") != std::string::npos, "error names failing call");
    xr.UpdatePassthroughMask({}, {}, 8);
    Check(!xr.PassthroughMaskError().empty(), "diagnosis survives hands leaving camera view");
    const int beforeRetry = creations;
    Check(!xr.UpdatePassthroughMask(v, i, 9) && creations == beforeRetry, "failed startup retries are throttled");
    rejectCreation = false; now += 6'000'000'000LL;
    Check(xr.UpdatePassthroughMask(v, i, 10) && xr.PassthroughMaskError().empty(), "successful retry clears error");
    rv::PassthroughMaskTest::Cleanup(xr);
    std::puts("Passthrough runtime lifecycle tests passed");
}
