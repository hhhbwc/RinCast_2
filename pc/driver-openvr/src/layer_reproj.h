#pragma once

#include <cmath>
#include <cstdint>
#include <deque>
#include <vector>

#include "openvr/openvr_driver.h"
#include "vr_bridge.h"

namespace rcvr {

// Score of MatchHistoryPose: the L1 distance over the nine rotation and three translation
// components of a float32 pose pair. A normalised quaternion expanded to a matrix agrees with
// itself to ~1e-7, so 0.01 is already five orders of magnitude of slack - within it the layer
// matrix *is* that tracking sample. One threshold, no grey band: the previous 0.01/0.05 pair
// left samples that were neither a match nor a fallback tagged with a sequence number nobody
// could justify.
inline constexpr double kLayerPoseMatchTolerance = 0.01;

struct PoseMatchResult {
    bool matched = false;
    double score = 1e30;
    rcvr::TrackingSnapshot snapshot{};
};

inline PoseMatchResult MatchHistoryPose(
    const vr::HmdMatrix34_t& m,
    const std::deque<rcvr::TrackingSnapshot>& history,
    const rcvr::TrackingSnapshot& fallback = {}) {
    if (history.empty()) {
        return {false, 1e30, fallback};
    }
    const rcvr::TrackingSnapshot* best = nullptr;
    double bestScore = 1e30;
    for (const auto& t : history) {
        double qx = t.hmd.orientation[0];
        double qy = t.hmd.orientation[1];
        double qz = t.hmd.orientation[2];
        double qw = t.hmd.orientation[3];
        const double pos[3] = {t.hmd.position[0], t.hmd.position[1], t.hmd.position[2]};
        if (!std::isfinite(qx) || !std::isfinite(qy) || !std::isfinite(qz) || !std::isfinite(qw) ||
            !std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) {
            continue;
        }
        const double qNormSq = qx * qx + qy * qy + qz * qz + qw * qw;
        if (qNormSq <= 1e-12) continue;
        const double invNorm = 1.0 / std::sqrt(qNormSq);
        qx *= invNorm;
        qy *= invNorm;
        qz *= invNorm;
        qw *= invNorm;

        const double r[3][3] = {
            {1.0 - 2.0 * (qy * qy + qz * qz), 2.0 * (qx * qy - qz * qw), 2.0 * (qx * qz + qy * qw)},
            {2.0 * (qx * qy + qz * qw), 1.0 - 2.0 * (qx * qx + qz * qz), 2.0 * (qy * qz - qx * qw)},
            {2.0 * (qx * qz - qy * qw), 2.0 * (qy * qz + qx * qw), 1.0 - 2.0 * (qx * qx + qy * qy)}
        };

        double score = 0.0;
        for (int i = 0; i < 3; i++) {
            score += std::fabs(m.m[i][3] - pos[i]);
            for (int j = 0; j < 3; j++) {
                score += std::fabs(m.m[i][j] - r[i][j]);
            }
        }
        if (score <= bestScore) {
            bestScore = score;
            best = &t;
        }
    }
    const bool matched = (bestScore <= kLayerPoseMatchTolerance);
    return {matched, bestScore, best ? *best : fallback};
}

struct ValidLayerEntry {
    size_t originalIndex = 0;
    vr::HmdMatrix34_t pose{};
};

struct LayerSelectionResult {
    size_t targetIdx = 0;
    vr::HmdMatrix34_t targetPose{};
    rcvr::TrackingSnapshot targetTracking{};
    // The base layer's submitted matrix converted to a pose - the pose the composite was really
    // drawn in, which is what the headset and the motion field have to reproject against.
    rcvr::BridgePose renderPose{};
    bool renderPoseValid = false;   // targetPose was finite and rigid enough to convert
    bool trackingMatched = false;   // targetTracking.sequence is justified by targetPose
    double matchScore = 1e30;       // L1 pose match score of the selected base layer
};

inline bool IsIdentityLayerPose(const vr::HmdMatrix34_t& m) {
    for (int r = 0; r < 3; r++) {
        if (!std::isfinite(m.m[r][3]) || std::fabs(m.m[r][3]) > 1e-4f) return false;
        for (int c = 0; c < 3; c++) {
            const float expected = (r == c) ? 1.0f : 0.0f;
            if (!std::isfinite(m.m[r][c]) || std::fabs(m.m[r][c] - expected) > 1e-4f) return false;
        }
    }
    return true;
}

// A layer pose can only be the composite's base if it is a real rigid transform (finite,
// rotation part orthonormal, right handed). SteamVR can hand over an all-zero / non-finite
// mHmdPose for a layer it has no pose for, which must not become the base while another layer has
// a usable pose.
//
// The determinant test closes the hole the orthonormality test leaves: a mirrored basis
// (det = -1) is orthonormal, so it passed, and a matrix that was scaled/sheared by a broken
// plugin could too. Reprojecting against a mirrored pose warps the picture inside out, and
// MatchHistoryPose would happily match it against a normal sample (the score is an L1 distance,
// insensitive to which side of the mirror it is on). Legitimate OpenVR layer poses are always
// right handed, so rejecting det <= 0.5 can only ever discard data that was already corrupt.
//
// The identity matrix (zero translation, identity rotation) is deliberately NOT rejected, even
// though it looks like "uninitialised memory": it is what OpenVR really reports for the HMD
// while the runtime has no pose yet (first frames after launch, straight after a recenter, or a
// game that submits a fixed camera), and layer poses inherit it. Rejecting it would leave no
// usable base layer on exactly those frames and hand the composite base to an overlay - the
// Round31 bug returning. All-zero and non-finite matrices stay rejected by the tests above.
inline bool IsUsableLayerPose(const vr::HmdMatrix34_t& m) {
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 4; c++) {
            if (!std::isfinite(m.m[r][c])) return false;
        }
    }
    for (int a = 0; a < 3; a++) {
        for (int b = a; b < 3; b++) {
            double dot = 0.0;
            for (int k = 0; k < 3; k++) dot += double(m.m[k][a]) * double(m.m[k][b]);
            const double expected = (a == b) ? 1.0 : 0.0;
            if (std::fabs(dot - expected) > 0.1) return false;
        }
    }
    // Chirality + non-degeneracy: det(R) = +1 for a rotation, -1 for a mirror, 0 for a collapse.
    // The loop above bounds the Gram matrix G = R^T R inside a box (diagonal 0.9..1.1, off-diagonal
    // +-0.1), and det(R)^2 = det(G) >= 0.7 there (worst case diag 0.9 / off-diag -0.1, eigenvalues
    // 0.7, 1.0, 1.0) - so every matrix that reaches this line has |det| in [0.84, 1.15] and the
    // 0.5 cut sits in a dead zone: it cannot reject a pose the orthonormality test accepted as
    // right handed, and a mirror (det <= -0.84) or a collapsed axis is always caught.
    const double det =
        double(m.m[0][0]) * (double(m.m[1][1]) * m.m[2][2] - double(m.m[1][2]) * m.m[2][1]) -
        double(m.m[0][1]) * (double(m.m[1][0]) * m.m[2][2] - double(m.m[1][2]) * m.m[2][0]) +
        double(m.m[0][2]) * (double(m.m[1][0]) * m.m[2][1] - double(m.m[1][1]) * m.m[2][0]);
    if (det <= 0.5) return false;
    return true;
}

// HmdMatrix34_t -> BridgePose, the exact inverse of the rotation expansion MatchHistoryPose
// uses (row-major R from x/y/z/w, translation in column 3), so a pose converted here scores ~0
// against the tracking sample it came from. Shepperd's branch method, because it never divides
// by a diagonal term that happens to be near zero. Velocities are not derivable from a single
// matrix and are left at zero: nothing downstream reads them out of FrameSlot::renderPose.
inline bool MatrixToBridgePose(const vr::HmdMatrix34_t& m, rcvr::BridgePose& out) {
    if (!IsUsableLayerPose(m)) return false;
    const double r[3][3] = {{m.m[0][0], m.m[0][1], m.m[0][2]},
                            {m.m[1][0], m.m[1][1], m.m[1][2]},
                            {m.m[2][0], m.m[2][1], m.m[2][2]}};
    double x = 0.0, y = 0.0, z = 0.0, w = 1.0;
    const double trace = r[0][0] + r[1][1] + r[2][2];
    int branch;
    if (trace > 0.0) branch = 3;
    else if (r[0][0] >= r[1][1] && r[0][0] >= r[2][2]) branch = 0;
    else if (r[1][1] >= r[2][2]) branch = 1;
    else branch = 2;
    // sqrt of a slightly negative argument (float rounding on an orthonormal matrix) -> 0, and a
    // zero divisor is handled by leaving the identity default in place.
    auto root = [](double v) { return v > 0.0 ? std::sqrt(v) * 2.0 : 0.0; };
    if (branch == 3) {
        const double s = root(trace + 1.0);
        if (s > 1e-9) {
            w = 0.25 * s;
            x = (r[2][1] - r[1][2]) / s;
            y = (r[0][2] - r[2][0]) / s;
            z = (r[1][0] - r[0][1]) / s;
        }
    } else if (branch == 0) {
        const double s = root(1.0 + r[0][0] - r[1][1] - r[2][2]);
        if (s > 1e-9) {
            x = 0.25 * s;
            y = (r[0][1] + r[1][0]) / s;
            z = (r[0][2] + r[2][0]) / s;
            w = (r[2][1] - r[1][2]) / s;
        }
    } else if (branch == 1) {
        const double s = root(1.0 + r[1][1] - r[0][0] - r[2][2]);
        if (s > 1e-9) {
            y = 0.25 * s;
            x = (r[0][1] + r[1][0]) / s;
            z = (r[1][2] + r[2][1]) / s;
            w = (r[0][2] - r[2][0]) / s;
        }
    } else {
        const double s = root(1.0 + r[2][2] - r[0][0] - r[1][1]);
        if (s > 1e-9) {
            z = 0.25 * s;
            x = (r[0][2] + r[2][0]) / s;
            y = (r[1][2] + r[2][1]) / s;
            w = (r[1][0] - r[0][1]) / s;
        }
    }
    const double n = std::sqrt(x * x + y * y + z * z + w * w);
    if (n > 1e-6) {
        x /= n; y /= n; z /= n; w /= n;
    } else {
        x = 0.0; y = 0.0; z = 0.0; w = 1.0;
    }
    out.orientation[0] = float(x);
    out.orientation[1] = float(y);
    out.orientation[2] = float(z);
    out.orientation[3] = float(w);
    out.position[0] = float(m.m[0][3]);
    out.position[1] = float(m.m[1][3]);
    out.position[2] = float(m.m[2][3]);
    out.linearVelocity[0] = out.linearVelocity[1] = out.linearVelocity[2] = 0.0f;
    out.angularVelocity[0] = out.angularVelocity[1] = out.angularVelocity[2] = 0.0f;
    return true;
}

inline LayerSelectionResult SelectCompositeTargetLayer(
    const std::vector<ValidLayerEntry>& validLayers,
    const std::deque<rcvr::TrackingSnapshot>& history,
    const rcvr::TrackingSnapshot& fallback = {}) {
    if (validLayers.empty()) {
        // The driver drops this case before publishing; keep the result self-consistent anyway.
        LayerSelectionResult none;
        none.targetTracking = fallback;
        none.renderPose = fallback.hmd;
        none.renderPoseValid = fallback.sequence != 0;
        return none;
    }

    struct EvaluatedLayer {
        size_t originalIndex;
        vr::HmdMatrix34_t pose;
        PoseMatchResult match;
    };

    std::vector<EvaluatedLayer> evaluated;
    evaluated.reserve(validLayers.size());

    for (const auto& l : validLayers) {
        PoseMatchResult res = MatchHistoryPose(l.pose, history, fallback);
        evaluated.push_back({l.originalIndex, l.pose, res});
    }

    // SteamVR submits the application's scene (game) layer first (index 0) and stacks
    // overlays (dashboards, wrist panels, OVR-Overlay-Translator, ...) after it. The
    // composite is laid out in the base layer's view, so the base must stay the submitted
    // game layer even when an overlay reports the same or a newer tracking sequence /
    // pose: letting an overlay win made the game layer get reprojected (resampled) onto
    // the overlay's pose on every frame that had an overlay in it, which looked like the
    // game picture being pulled / smeared. Pick the lowest original layer index with a
    // usable pose; a later layer only becomes the base when the game layer was not
    // submitted (not in validLayers), has no driver texture, or its pose is unusable.
    size_t baseIdx = 0;
    bool foundUsable = false;
    for (size_t i = 0; i < evaluated.size(); i++) {
        if (!IsUsableLayerPose(evaluated[i].pose)) continue;
        if (!foundUsable || evaluated[i].originalIndex < evaluated[baseIdx].originalIndex) {
            baseIdx = i;
            foundUsable = true;
        }
    }
    if (foundUsable && !evaluated[baseIdx].match.matched && IsIdentityLayerPose(evaluated[baseIdx].pose)) {
        // An unmatched exact-identity layer 0 (uninitialised/empty scene placeholder while
        // the HMD is actively tracked away from the origin) must not override a tracked layer
        // whose pose matches history; otherwise overlays get reprojected onto identity and
        // clipped to black, and every frame loses its tracking sequence.
        size_t matchedIdx = baseIdx;
        bool foundMatched = false;
        for (size_t i = 0; i < evaluated.size(); i++) {
            if (!IsUsableLayerPose(evaluated[i].pose) || !evaluated[i].match.matched) continue;
            if (!foundMatched || evaluated[i].originalIndex < evaluated[matchedIdx].originalIndex) {
                matchedIdx = i;
                foundMatched = true;
            }
        }
        if (foundMatched) baseIdx = matchedIdx;
    }
    if (!foundUsable) {
        // No layer has a usable pose: keep the old lowest-layer fallback.
        for (size_t i = 1; i < evaluated.size(); i++) {
            if (evaluated[i].originalIndex < evaluated[baseIdx].originalIndex) baseIdx = i;
        }
    }

    const EvaluatedLayer& base = evaluated[baseIdx];
    LayerSelectionResult out;
    out.targetIdx = base.originalIndex;
    out.targetPose = base.pose;
    out.renderPoseValid = MatrixToBridgePose(base.pose, out.renderPose);
    out.trackingMatched = base.match.matched;
    out.matchScore = base.match.score;

    // The timing sample and the pose are two separate facts and must not be traded for each
    // other (P1-5). The old rule replaced the snapshot with history.back() whenever the nearest
    // score exceeded 0.05, so a base layer that no tracking sample explained still went out
    // wearing the newest sample's sequence number and pose. Headset ATW/DIATW (app.cpp) and the
    // streamer's HeadTurn (vr_stream.cpp) then reprojected the picture around a head turn that
    // had not happened - the smear the review saw while the game layer renders at an older pose
    // than the newest sample (slow/locked camera, or SteamVR presenting a stale pose).
    rcvr::TrackingSnapshot snap = base.match.snapshot;
    if (!base.match.matched) {
        if (!history.empty()) snap = history.back();  // best available *clock* reference
        // sequence 0 is the bridge's existing "no tracking frame" value: VrBridgeHost::
        // LookupTracking -> TrackingTargetCache::Get refuses 0, so SelectPredictedDisplay takes
        // the estimated-display-time path instead of trusting a label nobody justified.
        snap.sequence = 0;
    }
    out.targetTracking = snap;
    if (!out.renderPoseValid) {
        // Corrupt/unusable base matrix: a zero pose would park the picture at the world origin on
        // the headset, so report the tracking pose we do have and leave the sequence at 0 - the
        // timing is still an estimate, not a justified render pose.
        out.renderPose = snap.hmd;
    }
    return out;
}

inline LayerSelectionResult SelectCompositeTargetLayer(
    const std::vector<vr::HmdMatrix34_t>& layerPoses,
    const std::deque<rcvr::TrackingSnapshot>& history,
    const rcvr::TrackingSnapshot& fallback = {}) {
    std::vector<ValidLayerEntry> entries;
    entries.reserve(layerPoses.size());
    for (size_t i = 0; i < layerPoses.size(); i++) {
        entries.push_back({i, layerPoses[i]});
    }
    return SelectCompositeTargetLayer(entries, history, fallback);
}

inline bool ComputeLayerReproj(
    const vr::HmdMatrix34_t& layerPose,
    const vr::HmdMatrix34_t& targetPose,
    float outRowMajor3x3[9]) {
    // M = R_layer^T * R_target
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            float sum = 0.0f;
            for (int k = 0; k < 3; k++) {
                sum += layerPose.m[k][r] * targetPose.m[k][c];
            }
            outRowMajor3x3[r * 3 + c] = sum;
        }
    }

    auto fillIdentity = [&]() {
        outRowMajor3x3[0] = 1.0f; outRowMajor3x3[1] = 0.0f; outRowMajor3x3[2] = 0.0f;
        outRowMajor3x3[3] = 0.0f; outRowMajor3x3[4] = 1.0f; outRowMajor3x3[5] = 0.0f;
        outRowMajor3x3[6] = 0.0f; outRowMajor3x3[7] = 0.0f; outRowMajor3x3[8] = 1.0f;
    };

    for (int i = 0; i < 9; i++) {
        if (!std::isfinite(outRowMajor3x3[i])) {
            fillIdentity();
            return false;
        }
    }

    const float det = outRowMajor3x3[0] * (outRowMajor3x3[4] * outRowMajor3x3[8] - outRowMajor3x3[5] * outRowMajor3x3[7])
                    - outRowMajor3x3[1] * (outRowMajor3x3[3] * outRowMajor3x3[8] - outRowMajor3x3[5] * outRowMajor3x3[6])
                    + outRowMajor3x3[2] * (outRowMajor3x3[3] * outRowMajor3x3[7] - outRowMajor3x3[4] * outRowMajor3x3[6]);

    if (std::fabs(det - 1.0f) > 0.05f) {
        fillIdentity();
        return false;
    }

    float maxDev = 0.0f;
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            const float expected = (r == c) ? 1.0f : 0.0f;
            const float dev = std::fabs(outRowMajor3x3[r * 3 + c] - expected);
            if (dev > maxDev) maxDev = dev;
        }
    }

    if (maxDev < 1e-5f) {
        fillIdentity();
        return false;
    }

    return true;
}

inline bool ReprojectEyeUv(
    float u, float v,
    const float fovTan[4],
    const float m[9],
    float& outU, float& outV) {
    const float rx = -fovTan[0] + u * (fovTan[0] + fovTan[1]);
    const float ry =  fovTan[2] - v * (fovTan[2] + fovTan[3]);
    const float rz = -1.0f;
    const float lx = m[0] * rx + m[1] * ry + m[2] * rz;
    const float ly = m[3] * rx + m[4] * ry + m[5] * rz;
    const float lz = m[6] * rx + m[7] * ry + m[8] * rz;
    if (lz > -0.05f) return false;
    const float tx = lx / -lz;
    const float ty = ly / -lz;
    outU = (tx + fovTan[0]) / (fovTan[0] + fovTan[1]);
    outV = (fovTan[2] - ty) / (fovTan[2] + fovTan[3]);
    return outU >= 0.0f && outU <= 1.0f && outV >= 0.0f && outV <= 1.0f;
}

struct LayerConstants {
    float rect[4];     // uMin, vMin, uMax, vMax
    float fov[4];      // left, right, up, down
    float reproj0[4];  // row 0, w = enabled (0/1)
    float reproj1[4];  // row 1, w = isOverlay (0/1)
    float reproj2[4];  // row 2, w = 10-bit -> sRGB encode switch (see LinearToSrgb below)
};
static_assert(sizeof(LayerConstants) == 80, "LayerConstants must be 80 bytes");

inline constexpr const char* kBlitShader = R"(
Texture2D tex : register(t0);
SamplerState samp : register(s0);
cbuffer Layer : register(b0) {
    float4 rect;     // uMin, vMin, uMax, vMax
    float4 fov;      // left, right, up, down (positive tangents)
    float4 reproj0;  // row 0 of R_layer^T * R_target, w = reprojEnabled (0 or 1)
    float4 reproj1;  // row 1 of R_layer^T * R_target, w = isOverlay (0 or 1)
    float4 reproj2;  // row 2 of R_layer^T * R_target, w = 1 when the 10-bit output needs sRGB
};
struct V { float4 pos : SV_Position; float2 eyeUv : TEXCOORD0; };
V vs(uint id : SV_VertexID) {
    float2 c = float2((id << 1) & 2, id & 2);
    V o;
    o.pos = float4(c * float2(2, -2) + float2(-1, 1), 0, 1);
    o.eyeUv = c;
    return o;
}
float Lanczos2(float x) {
    x = abs(x);
    if (x < 1e-4) return 1.0;
    if (x >= 2.0) return 0.0;
    const float pi = 3.14159265;
    float px = pi * x;
    return (sin(px) / px) * (sin(px * 0.5) / (px * 0.5));
}
float3 LinearToSrgb(float3 c) {
    c = saturate(c);
    return lerp(c * 12.92, 1.055 * pow(max(c, 1e-6), 1.0 / 2.4) - 0.055, step(0.0031308, c));
}
float4 ps(V i) : SV_Target {
    float2 srcEyeUv = i.eyeUv;
    bool inBounds = true;
    if (reproj0.w > 0.5) {
        float3 ray = float3(-fov.x + i.eyeUv.x * (fov.x + fov.y),
                             fov.z - i.eyeUv.y * (fov.z + fov.w),
                            -1.0);
        float3 r = float3(dot(reproj0.xyz, ray), dot(reproj1.xyz, ray), dot(reproj2.xyz, ray));
        if (r.z > -0.05) {
            inBounds = false;
        } else {
            float tx = r.x / -r.z;
            float ty = r.y / -r.z;
            srcEyeUv = float2((tx + fov.x) / (fov.x + fov.y),
                              (fov.z - ty) / (fov.z + fov.w));
            if (any(srcEyeUv < 0.0) || any(srcEyeUv > 1.0)) {
                inBounds = false;
            }
        }
    }
    float2 uv = lerp(rect.xy, rect.zw, saturate(srcEyeUv));
    float w, h;
    tex.GetDimensions(w, h);
    const float2 covered = float2(abs(ddx(uv.x)) * w, abs(ddy(uv.y)) * h);
    if (!inBounds) {
        return float4(0, 0, 0, reproj1.w > 0.5 ? 0.0 : 1.0);
    }
    float4 res;
    if (covered.x <= 1.05 && covered.y <= 1.05) {
        res = tex.Sample(samp, uv);
    } else {
        const float2 stepUv = max(covered, 1.0) / (4.0 * float2(w, h));
        float4 sum = 0;
        float wSum = 0;
        float3 mn = float3(1e9, 1e9, 1e9);
        float3 mx = float3(-1e9, -1e9, -1e9);
        [unroll] for (int y = 0; y < 4; y++) {
            float dy = (float(y) - 1.5) * 0.5;
            float wy = Lanczos2(dy * 1.6);
            [unroll] for (int x = 0; x < 4; x++) {
                float dx = (float(x) - 1.5) * 0.5;
                float wt = Lanczos2(dx * 1.6) * wy;
                float4 s = tex.SampleLevel(samp, uv + (float2(x, y) - 1.5) * stepUv, 0);
                sum += s * wt;
                wSum += wt;
                if (x >= 1 && x <= 2 && y >= 1 && y <= 2) {
                    mn = min(mn, s.rgb);
                    mx = max(mx, s.rgb);
                }
            }
        }
        res = sum / max(wSum, 1e-5);
        float3 margin = (mx - mn) * 0.12;
        res.rgb = clamp(res.rgb, max(0.0, mn - margin), min(1.0, mx + margin));
    }
    if (reproj2.w > 0.5) res.rgb = LinearToSrgb(res.rgb);
    return res;
}
)";

}  // namespace rcvr
