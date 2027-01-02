#include "quest_body.h"
#include "../headset.h"

#include <cmath>
#include <cstring>

#include "rc/platform.h"

namespace rv {

namespace {

template <typename T>
T Proc(XrInstance instance, const char* name) {
    PFN_xrVoidFunction f = nullptr;
    xrGetInstanceProcAddr(instance, name, &f);
    return reinterpret_cast<T>(f);
}

// Same order as rc::BodyTracker. Each limb joint starts at the named body part: the lower
// arm at the elbow, the lower leg at the knee, the upper arm at the shoulder.
const int kFullBodyJoints[rc::kBodyTrackerCount] = {
    XR_FULL_BODY_JOINT_HIPS_META,
    XR_FULL_BODY_JOINT_CHEST_META,
    XR_FULL_BODY_JOINT_LEFT_FOOT_ANKLE_META,
    XR_FULL_BODY_JOINT_RIGHT_FOOT_ANKLE_META,
    XR_FULL_BODY_JOINT_LEFT_LOWER_LEG_META,
    XR_FULL_BODY_JOINT_RIGHT_LOWER_LEG_META,
    XR_FULL_BODY_JOINT_LEFT_ARM_LOWER_META,
    XR_FULL_BODY_JOINT_RIGHT_ARM_LOWER_META,
    XR_FULL_BODY_JOINT_LEFT_ARM_UPPER_META,
    XR_FULL_BODY_JOINT_RIGHT_ARM_UPPER_META,
};

// Upper-body fallback when XR_META_body_tracking_full_body is unavailable (-1: not present).
const int kUpperBodyJoints[rc::kBodyTrackerCount] = {
    XR_BODY_JOINT_HIPS_FB,
    XR_BODY_JOINT_CHEST_FB,
    -1,
    -1,
    -1,
    -1,
    XR_BODY_JOINT_LEFT_ARM_LOWER_FB,
    XR_BODY_JOINT_RIGHT_ARM_LOWER_FB,
    XR_BODY_JOINT_LEFT_ARM_UPPER_FB,
    XR_BODY_JOINT_RIGHT_ARM_UPPER_FB,
};

}  // namespace

bool QuestBody::Supported(const XrContext& xr) {
    if (!xr.HasExtension(XR_FB_BODY_TRACKING_EXTENSION_NAME)) return false;
    if (xr.Instance() == XR_NULL_HANDLE || xr.System() == XR_NULL_SYSTEM_ID) return false;
    XrSystemBodyTrackingPropertiesFB body{XR_TYPE_SYSTEM_BODY_TRACKING_PROPERTIES_FB};
    XrSystemProperties props{XR_TYPE_SYSTEM_PROPERTIES};
    props.next = &body;
    return XR_SUCCEEDED(xrGetSystemProperties(xr.Instance(), xr.System(), &props)) && body.supportsBodyTracking;
}

void QuestBody::Stop() {
    if (m_tracker && m_destroy) m_destroy(m_tracker);
    m_tracker = XR_NULL_HANDLE;
    m_fullBody = false;
    m_retryFrames = 0;
    m_time = 0;
    m_valid = false;
}

bool QuestBody::LocateJoints(XrContext& xr, XrTime time) {
    if (m_time == time) return m_valid;
    m_time = time;
    m_valid = false;
    if (!xr.HasExtension(XR_FB_BODY_TRACKING_EXTENSION_NAME)) return false;
    if (xr.Instance() == XR_NULL_HANDLE || xr.Session() == XR_NULL_HANDLE || xr.AppSpace() == XR_NULL_HANDLE)
        return false;
    if (!m_tracker) {
        // Fails until the permission is granted.
        if (m_retryFrames-- > 0) return false;
        m_retryFrames = 120;
        auto create = Proc<PFN_xrCreateBodyTrackerFB>(xr.Instance(), "xrCreateBodyTrackerFB");
        m_destroy = Proc<PFN_xrDestroyBodyTrackerFB>(xr.Instance(), "xrDestroyBodyTrackerFB");
        m_locate = Proc<PFN_xrLocateBodyJointsFB>(xr.Instance(), "xrLocateBodyJointsFB");
        if (!create || !m_destroy || !m_locate) return false;
        XrResult r = XR_ERROR_FEATURE_UNSUPPORTED;
        m_fullBody = false;
        if (xr.HasExtension(XR_META_BODY_TRACKING_FULL_BODY_EXTENSION_NAME)) {
            XrBodyTrackerCreateInfoFB ci{XR_TYPE_BODY_TRACKER_CREATE_INFO_FB};
            ci.bodyJointSet = XR_BODY_JOINT_SET_FULL_BODY_META;
            r = create(xr.Session(), &ci, &m_tracker);
            if (XR_SUCCEEDED(r)) {
                m_fullBody = true;
            } else {
                RC_LOGW("Quest full-body tracking did not start (%d), falling back to upper-body", int(r));
                m_tracker = XR_NULL_HANDLE;
            }
        }
        if (!m_tracker) {
            XrBodyTrackerCreateInfoFB ci{XR_TYPE_BODY_TRACKER_CREATE_INFO_FB};
            ci.bodyJointSet = XR_BODY_JOINT_SET_DEFAULT_FB;
            r = create(xr.Session(), &ci, &m_tracker);
            if (XR_FAILED(r)) {
                RC_LOGW("Body tracking did not start (%d)", int(r));
                m_tracker = XR_NULL_HANDLE;
                return false;
            }
        }
        RC_LOGI("Body tracking started (%s)", m_fullBody ? "full-body" : "upper-body fallback");
        // Uses the Quest 3's downward cameras for the upper body, where it can.
        if (xr.HasExtension(XR_META_BODY_TRACKING_FIDELITY_EXTENSION_NAME)) {
            if (auto fidelity = Proc<PFN_xrRequestBodyTrackingFidelityMETA>(xr.Instance(), "xrRequestBodyTrackingFidelityMETA"))
                fidelity(m_tracker, XR_BODY_TRACKING_FIDELITY_HIGH_META);
        }
    }
    // ROUND32 H6 (review C-12): zero-filled so a short runtime write can't leave stack garbage.
    std::memset(m_joints, 0, sizeof(m_joints));
    XrBodyJointLocationsFB locations{XR_TYPE_BODY_JOINT_LOCATIONS_FB};
    locations.jointCount = m_fullBody ? uint32_t(XR_FULL_BODY_JOINT_COUNT_META) : uint32_t(XR_BODY_JOINT_COUNT_FB);
    locations.jointLocations = m_joints;
    XrBodyJointsLocateInfoFB info{XR_TYPE_BODY_JOINTS_LOCATE_INFO_FB};
    info.baseSpace = xr.AppSpace();  // the same space as the head and the controllers
    info.time = time;
    const XrResult lr = m_locate(m_tracker, &info, &locations);
    if (XR_FAILED(lr)) {
        if (lr == XR_ERROR_HANDLE_INVALID) {
            m_tracker = XR_NULL_HANDLE;
            m_fullBody = false;
            m_retryFrames = 120;
        }
        return false;
    }
    if (!locations.isActive) return false;
    m_valid = locations.confidence > 0;
    return m_valid;
}

bool QuestBody::LocateArms(XrContext& xr, XrTime time, TrackedArm (&out)[2]) {
    out[0] = out[1] = {};
    if (!LocateJoints(xr, time)) return false;
    const XrBodyJointFB ids[2][3] = {
        {XR_BODY_JOINT_LEFT_ARM_UPPER_FB, XR_BODY_JOINT_LEFT_ARM_LOWER_FB, XR_BODY_JOINT_LEFT_HAND_WRIST_FB},
        {XR_BODY_JOINT_RIGHT_ARM_UPPER_FB, XR_BODY_JOINT_RIGHT_ARM_LOWER_FB, XR_BODY_JOINT_RIGHT_HAND_WRIST_FB}};
    for (int side = 0; side < 2; side++) {
        // Body joints can be inferred even while the body tracker is active. The API's
        // valid positions are usable; don't require optical tracking of every shoulder.
        constexpr auto valid = XR_SPACE_LOCATION_POSITION_VALID_BIT;
        bool ok = true;
        Vec3 p[3];
        for (int j = 0; j < 3; j++) {
            const auto& joint = m_joints[ids[side][j]];
            ok = ok && (joint.locationFlags & valid) == valid;
            p[j] = {joint.pose.position.x, joint.pose.position.y, joint.pose.position.z};
        }
        out[side] = {ok, p[0], p[1], p[2]};
    }
    return out[0].valid || out[1].valid;
}

bool QuestBody::Locate(XrContext& xr, XrTime time, rc::BodyTrackingPayload& out) {
    if (!LocateJoints(xr, time)) return false;
    out = {};
    constexpr XrSpaceLocationFlags kValid = XR_SPACE_LOCATION_ORIENTATION_VALID_BIT | XR_SPACE_LOCATION_POSITION_VALID_BIT;
    const int* jointMap = m_fullBody ? kFullBodyJoints : kUpperBodyJoints;
    for (int i = 0; i < rc::kBodyTrackerCount; i++) {
        const int idx = jointMap[i];
        if (idx < 0 || uint32_t(idx) >= (m_fullBody ? uint32_t(XR_FULL_BODY_JOINT_COUNT_META)
                                                    : uint32_t(XR_BODY_JOINT_COUNT_FB)))
            continue;
        const XrBodyJointLocationFB& j = m_joints[idx];
        if ((j.locationFlags & kValid) != kValid) continue;
        const XrPosef& pose = j.pose;
        if (!std::isfinite(pose.orientation.x) || !std::isfinite(pose.orientation.y) ||
            !std::isfinite(pose.orientation.z) || !std::isfinite(pose.orientation.w) ||
            !std::isfinite(pose.position.x) || !std::isfinite(pose.position.y) || !std::isfinite(pose.position.z))
            continue;
        out.validMask |= uint16_t(1u << i);
        rc::Pose& p = out.poses[i];
        p.orientation[0] = pose.orientation.x;
        p.orientation[1] = pose.orientation.y;
        p.orientation[2] = pose.orientation.z;
        p.orientation[3] = pose.orientation.w;
        p.position[0] = pose.position.x;
        p.position[1] = pose.position.y;
        p.position[2] = pose.position.z;
    }
    return out.validMask != 0;
}

}  // namespace rv
