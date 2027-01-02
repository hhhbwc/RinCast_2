// Publishes the headset's face and eye tracking in shared memory (pc/common/face_tracking.h),
// where VRCFaceTracking's RinCast module reads it.
#pragma once

#include "win_compat.h"

#include <cmath>
#include <mutex>

#include "face_tracking.h"
#include "rc/protocol.h"

namespace rcs {

// Copies a 3D gaze vector if all components are finite; otherwise clears out to zero and returns false.
// Prevents NaN/Inf wire values from poisoning the RinCastFaceTracking shared memory consumed by VRCFaceTracking.
// Called by FaceShare::Write() in face_share.cpp and unit-tested by rincast-streamer-tests.
inline bool SanitizeFaceGaze(const float in[3], float out[3]) {
    if (!in || !std::isfinite(in[0]) || !std::isfinite(in[1]) || !std::isfinite(in[2])) {
        out[0] = out[1] = out[2] = 0.f;
        return false;
    }
    out[0] = in[0];
    out[1] = in[1];
    out[2] = in[2];
    return true;
}

class FaceShare {
   public:
    static FaceShare& Get();
    // Network thread; creates the block on the first call.
    void Publish(const rc::FaceTrackingPayload& face);
    // The headset stopped (disconnected): readers see nothing tracked.
    void Clear();

   private:
    ~FaceShare();
    bool Open();
    void Write(const rc::FaceTrackingPayload* face);

    std::mutex m_mutex;
#ifdef _WIN32
    HANDLE m_mapping = nullptr;
#endif
    rcvr::FaceTrackingState* m_state = nullptr;
};

}  // namespace rcs
