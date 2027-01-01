#include "pico_body.h"

#include "app/strings.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>

#include "rc/platform.h"

namespace rv {

namespace {

template <typename T>
T Proc(XrInstance instance, const char* name) {
    PFN_xrVoidFunction f = nullptr;
    if (XR_FAILED(xrGetInstanceProcAddr(instance, name, &f))) return nullptr;
    return reinterpret_cast<T>(f);
}

using rc::BodyTracker;
constexpr int Role(BodyTracker t) { return int(t); }

// Same order as rc::BodyTracker. Each limb joint is the joint itself: the knee, the elbow, the
// shoulder; a foot is its ankle.
const XrBodyJointBD kJoints[rc::kBodyTrackerCount] = {
    XR_BODY_JOINT_PELVIS_BD,
    XR_BODY_JOINT_SPINE3_BD,
    XR_BODY_JOINT_LEFT_ANKLE_BD,
    XR_BODY_JOINT_RIGHT_ANKLE_BD,
    XR_BODY_JOINT_LEFT_KNEE_BD,
    XR_BODY_JOINT_RIGHT_KNEE_BD,
    XR_BODY_JOINT_LEFT_ELBOW_BD,
    XR_BODY_JOINT_RIGHT_ELBOW_BD,
    XR_BODY_JOINT_LEFT_SHOULDER_BD,
    XR_BODY_JOINT_RIGHT_SHOULDER_BD,
};

void Put(rc::Pose& p, const XrPosef& x) {
    const auto& q = x.orientation;
    const float len2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    const float invLen = (std::isfinite(len2) && len2 > 1e-6f) ? (1.0f / std::sqrt(len2)) : 1.0f;
    p.orientation[0] = q.x * invLen;
    p.orientation[1] = q.y * invLen;
    p.orientation[2] = q.z * invLen;
    p.orientation[3] = q.w * invLen;
    p.position[0] = x.position.x;
    p.position[1] = x.position.y;
    p.position[2] = x.position.z;
}

bool Valid(const XrPosef& p) {
    const auto& q = p.orientation;
    const auto& pos = p.position;
    if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z) || !std::isfinite(q.w)) return false;
    if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z)) return false;
    const float len2 = q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w;
    return std::isfinite(len2) && len2 > 0.5f && len2 < 2.0f;
}

}  // namespace

void PicoBody::Init(XrContext& xr) {
    Stop();
    m_connectState = nullptr;
    m_locations = nullptr;
    m_setConfig = nullptr;
    m_trackers = false;
    m_create = nullptr;
    m_destroy = nullptr;
    m_locate = nullptr;
    m_bodySupported = false;
    m_state = nullptr;
    m_calibrate = nullptr;

    if (xr.HasExtension(kBdMotionTrackingExtension) && xr.HasExtension(kPicoConfigurationExtension)) {
        m_connectState = Proc<PFN_xrGetMotionTrackerConnectStateBD>(xr.Instance(), "xrGetMotionTrackerConnectStateBD");
        m_locations = Proc<PFN_xrGetMotionTrackerLocationsBD>(xr.Instance(), "xrGetMotionTrackerLocationsBD");
        m_setConfig = Proc<PFN_xrSetConfigPICO>(xr.Instance(), "xrSetConfigPICO");
        m_trackers = m_connectState && m_locations && m_setConfig;
    }
    if (xr.HasExtension(XR_BD_BODY_TRACKING_EXTENSION_NAME)) {
        XrSystemBodyTrackingPropertiesBD body{XR_TYPE_SYSTEM_BODY_TRACKING_PROPERTIES_BD};
        XrSystemProperties props{XR_TYPE_SYSTEM_PROPERTIES};
        props.next = &body;
        m_create = Proc<PFN_xrCreateBodyTrackerBD>(xr.Instance(), "xrCreateBodyTrackerBD");
        m_destroy = Proc<PFN_xrDestroyBodyTrackerBD>(xr.Instance(), "xrDestroyBodyTrackerBD");
        m_locate = Proc<PFN_xrLocateBodyJointsBD>(xr.Instance(), "xrLocateBodyJointsBD");
        m_bodySupported = XR_SUCCEEDED(xrGetSystemProperties(xr.Instance(), xr.System(), &props)) &&
                          body.supportsBodyTracking && m_create && m_destroy && m_locate;
    }
    // Only the registered extension's versions: older PICO builds have functions of the same
    // name that take other arguments.
    if (xr.HasExtension(XR_BD_BODY_TRACKING_AUXILIARY_METRICS_EXTENSION_NAME)) {
        m_state = Proc<PFN_xrGetBodyTrackingStateBD>(xr.Instance(), "xrGetBodyTrackingStateBD");
        m_calibrate = Proc<PFN_xrStartBodyTrackingCalibrationAppBD>(xr.Instance(), "xrStartBodyTrackingCalibrationAppBD");
    }
    RC_LOGI("PICO body: trackers %d, whole body %d, calibration %d", m_trackers, m_bodySupported, m_calibrate != nullptr);
}

void PicoBody::Stop() {
    if (m_body && m_destroy) m_destroy(m_body);
    m_body = XR_NULL_HANDLE;
    m_retryFrames = 0;
    m_originSet = false;
    // ROUND32 H6: a restart asks for the tracking origin at once; the old process-wide stamp could
    // hold the first attempt of a new session for up to a second.
    m_lastOriginAttemptNs.store(0, std::memory_order_relaxed);
    // Turned on again, the trackers may be worn somewhere else.
    for (Assigned& a : m_assigned) {
        a.serial.clear();
        a.role = -1;
    }
}

bool PicoBody::Locate(XrContext& xr, XrTime time, rc::BodyTrackingPayload& out) {
    out = {};
    if (m_trackers && LocateTrackers(xr, time, out)) {
        // Trackers came (back) online: the whole-body tracker from the fallback is no longer used.
        if (m_body && m_destroy) {
            m_destroy(m_body);
            m_body = XR_NULL_HANDLE;
            m_retryFrames = 0;
        }
        return true;
    }
    if (m_bodySupported) return LocateWholeBody(xr, time, out);
    return false;
}

int PicoBody::ConnectedTrackers(XrContext& xr) {
    if (!m_trackers || !m_connectState || xr.Instance() == XR_NULL_HANDLE) return 0;
    MotionTrackerConnectStateBD state{};
    if (XR_FAILED(m_connectState(xr.Instance(), &state))) return 0;
    const int maxCount = std::min(kMotionTrackerUsed, static_cast<int>(sizeof(state.serials) / sizeof(state.serials[0])));
    return std::clamp(int(state.trackerCount), 0, maxCount);
}

int PicoBody::AssignRole(XrContext& xr, XrTime time, const XrPosef& pose) const {
    Pose head;
    const bool haveHead = xr.LocateSpace(xr.ViewSpace(), time, head) &&
                          std::isfinite(head.position.x) && std::isfinite(head.position.y) &&
                          std::isfinite(head.position.z);
    const Vec3 p{pose.position.x, pose.position.y, pose.position.z};
    const float headY = haveHead ? head.position.y : 1.65f;
    // Which side of the head, looking ahead on the level.
    bool left = false;
    if (haveHead) {
        Vec3 right = head.Right();
        if (std::isfinite(right.x) && std::isfinite(right.y) && std::isfinite(right.z)) {
            const float horizLen2 = right.x * right.x + right.z * right.z;
            if (horizLen2 > 1e-6f) {
                right.y = 0.0f;
                left = Dot(p - head.position, right) < 0.0f;
            } else if (right.y * right.y > 1e-6f) {
                left = Dot(p - head.position, right) < 0.0f;
            }
        }
    }
    int order[rc::kBodyTrackerCount];
    int n = 0;
    const auto want = [&](BodyTracker t) {
        const int r = Role(t);
        for (int i = 0; i < n; i++) {
            if (order[i] == r) return;
        }
        if (n < rc::kBodyTrackerCount) order[n++] = r;
    };
    if (p.y < 0.3f) {
        want(left ? BodyTracker::LeftFoot : BodyTracker::RightFoot);
        want(left ? BodyTracker::RightFoot : BodyTracker::LeftFoot);
    } else if (p.y < 0.65f) {
        want(left ? BodyTracker::LeftKnee : BodyTracker::RightKnee);
        want(left ? BodyTracker::RightKnee : BodyTracker::LeftKnee);
    } else if (p.y > headY - 0.55f) {
        want(BodyTracker::Chest);
    }
    want(BodyTracker::Waist);
    want(BodyTracker::Chest);
    for (BodyTracker t : {BodyTracker::LeftFoot, BodyTracker::RightFoot, BodyTracker::LeftKnee, BodyTracker::RightKnee})
        want(t);
    for (int i = 0; i < n; i++) {
        bool taken = false;
        for (const Assigned& a : m_assigned) {
            if (!a.serial.empty() && a.role == order[i]) {
                taken = true;
                break;
            }
        }
        if (!taken) return order[i];
    }
    return -1;
}

bool PicoBody::LocateTrackers(XrContext& xr, XrTime time, rc::BodyTrackingPayload& out) {
    if (!m_connectState || !m_locations || !m_setConfig || xr.Instance() == XR_NULL_HANDLE) return false;
    if (!m_originSet && xr.Session() != XR_NULL_HANDLE) {
        const int64_t now = rc::NowNs();
        // ROUND32 H6 (review C-11): per-instance gate (m_lastOriginAttemptNs), not a process static.
        const int64_t prev = m_lastOriginAttemptNs.load(std::memory_order_relaxed);
        if (prev == 0 || now < prev || now - prev >= 1'000'000'000) {
            m_lastOriginAttemptNs.store(now, std::memory_order_relaxed);
            // Puts the trackers' poses in the stage, the app's space on PICO (see PreferStageSpace).
            const XrResult r = m_setConfig(xr.Session(), kPicoConfigTrackingOrigin, "1");
            if (XR_SUCCEEDED(r)) {
                m_originSet = true;
            } else {
                RC_LOGW("PICO tracking origin not set (%d)", int(r));
            }
        }
    }
    // AssignRole classifies a tracker by its height (floor / knee / chest), which only means
    // something once the origin is the stage: with the still-eye-level local origin every y is
    // below 0.3 and every tracker would be bound to a foot role for good.
    if (!m_originSet) return false;
    MotionTrackerConnectStateBD state{};
    if (XR_FAILED(m_connectState(xr.Instance(), &state))) return false;
    const int maxCount = std::min(kMotionTrackerUsed, static_cast<int>(sizeof(state.serials) / sizeof(state.serials[0])));
    const int count = std::clamp(int(state.trackerCount), 0, maxCount);

    std::string serials[kMotionTrackerUsed];
    for (int i = 0; i < count; i++) {
        const size_t len = strnlen(state.serials[i].serial, sizeof(state.serials[i].serial));
        if (len > 0) serials[i].assign(state.serials[i].serial, len);
    }
    for (Assigned& a : m_assigned) {
        if (a.serial.empty()) continue;
        bool stillConnected = false;
        for (int i = 0; i < count; i++) {
            if (a.serial == serials[i]) {
                stillConnected = true;
                break;
            }
        }
        if (!stillConnected) {
            RC_LOGI("Motion Tracker %s disconnected (was body part %d)", a.serial.c_str(), a.role);
            a.serial.clear();
            a.role = -1;
        }
    }

    for (int i = 0; i < count; i++) {
        if (serials[i].empty()) continue;
        MotionTrackerLocationsBD loc{};
        if (XR_FAILED(m_locations(xr.Instance(), time, &state.serials[i], &loc)) || !Valid(loc.localPose.pose)) continue;
        const std::string& serial = serials[i];
        Assigned* slot = nullptr;
        for (Assigned& a : m_assigned) {
            if (a.serial == serial) {
                slot = &a;
                break;
            }
        }
        if (!slot) {
            for (Assigned& a : m_assigned) {
                if (a.serial.empty()) {
                    slot = &a;
                    break;
                }
            }
            if (!slot) continue;
            const int role = AssignRole(xr, time, loc.localPose.pose);
            if (role < 0 || role >= rc::kBodyTrackerCount) continue;
            slot->role = role;
            slot->serial = serial;
            RC_LOGI("Motion Tracker %s worn as body part %d", serial.c_str(), slot->role);
        }
        if (slot->role < 0 || slot->role >= rc::kBodyTrackerCount) continue;
        out.validMask |= uint16_t(1u << slot->role);
        Put(out.poses[slot->role], loc.localPose.pose);
    }
    return out.validMask != 0;
}

bool PicoBody::LocateWholeBody(XrContext& xr, XrTime time, rc::BodyTrackingPayload& out) {
    if (!m_create || !m_locate || xr.Session() == XR_NULL_HANDLE || xr.AppSpace() == XR_NULL_HANDLE) return false;
    if (!m_body) {
        if (m_retryFrames-- > 0) return false;
        m_retryFrames = 120;
        XrBodyTrackerCreateInfoBD ci{XR_TYPE_BODY_TRACKER_CREATE_INFO_BD};
        ci.jointSet = XR_BODY_JOINT_SET_FULL_BODY_JOINTS_BD;
        const XrResult r = m_create(xr.Session(), &ci, &m_body);
        if (XR_FAILED(r)) {
            RC_LOGW("PICO body tracking did not start (%d)", int(r));
            m_body = XR_NULL_HANDLE;
            return false;
        }
        m_retryFrames = 0;
        RC_LOGI("PICO body tracking started");
    }
    XrBodyJointLocationBD joints[XR_BODY_JOINT_COUNT_BD]{};
    XrBodyJointLocationsBD locations{XR_TYPE_BODY_JOINT_LOCATIONS_BD};
    locations.jointLocationCount = XR_BODY_JOINT_COUNT_BD;
    locations.jointLocations = joints;
    XrBodyJointsLocateInfoBD info{XR_TYPE_BODY_JOINTS_LOCATE_INFO_BD};
    info.baseSpace = xr.AppSpace();
    info.time = time;
    const XrResult lr = m_locate(m_body, &info, &locations);
    if (XR_FAILED(lr)) {
        if (lr == XR_ERROR_HANDLE_INVALID) {
            m_body = XR_NULL_HANDLE;
            m_retryFrames = 120;
        }
        return false;
    }
    constexpr XrSpaceLocationFlags kValid = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    for (int i = 0; i < rc::kBodyTrackerCount; i++) {
        const uint32_t jointIdx = static_cast<uint32_t>(kJoints[i]);
        if (jointIdx >= XR_BODY_JOINT_COUNT_BD || jointIdx >= locations.jointLocationCount) continue;
        const XrBodyJointLocationBD& j = joints[jointIdx];
        if ((j.locationFlags & kValid) != kValid || !Valid(j.pose)) continue;
        out.validMask |= uint16_t(1u << i);
        Put(out.poses[i], j.pose);
    }
    return out.validMask != 0;
}

std::string PicoBody::Status(XrContext& xr) {
    if (m_trackers) {
        const int n = ConnectedTrackers(xr);
        if (n > 0) {
            return Trf(n == 1 ? "device.pico.trackerOne" : "device.pico.trackerMany", {{"n", std::to_string(n)}});
        }
    }
    if (m_bodySupported && m_state && xr.Session() != XR_NULL_HANDLE) {
        XrBodyTrackingStateBD state{XR_TYPE_BODY_TRACKING_STATE_BD};
        if (XR_SUCCEEDED(m_state(xr.Session(), &state))) {
            switch (state.message) {
                case XR_BODY_TRACKING_MESSAGE_TRACKER_NOT_CALIBRATED_BD: return Tr("device.pico.calibrate");
                case XR_BODY_TRACKING_MESSAGE_TRACKER_NUM_NOT_ENOUGH_BD: return Tr("device.pico.moreTrackers");
                default: break;
            }
            if (state.status == XR_BODY_TRACKING_STATUS_VALID_BD) return Tr("device.pico.trackingBody");
        }
    }
    if (m_trackers) return Tr("device.pico.pairTrackers");
    return Tr("device.pico.bodyHint");
}

void PicoBody::Calibrate(XrContext& xr) {
    if (!m_calibrate || xr.Session() == XR_NULL_HANDLE) return;
    const XrResult r = m_calibrate(xr.Session());
    if (XR_FAILED(r)) RC_LOGW("PICO calibration app did not open (%d)", int(r));
}

}  // namespace rv

