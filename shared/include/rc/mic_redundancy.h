// Cache for application-layer single-frame redundancy on the headset mic -> PC
// audio stream. The headset sends every Opus frame twice (original plus a
// MicToPcRedundancy copy); when the original is lost the receiver decodes the copy
// instead of concealing the frame, so a dropped packet no longer sounds robotic.
//
// Threading contract: MicPlayer::PushPacket and MicPlayer::PushRedundancy both run
// on ClientSession's single dispatch thread (under ClientSession::m_mutex), so this
// cache needs no internal locking. Header-only, no heap, no exceptions, no RTTI.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "rc/protocol.h"

namespace rc {

class MicRedundancyCache {
   public:
    // 48 kbps mono 10 ms frames are ~60 bytes, but a louder passage plus libopus
    // overhead can reach a few hundred; 960 bytes leaves room for any sane setting.
    static constexpr size_t kMaxPayload = 960;
    static constexpr size_t kSlots = 4;

    // Copies one frame in. Oversized or empty payloads are ignored (never stored) and
    // return false. Re-storing a sequence that is already cached overwrites it in place.
    bool Store(const AudioPacketHeader& h, const uint8_t* payload, size_t size) {
        if (!payload || size == 0 || size > kMaxPayload) return false;
        size_t slot = m_next;
        for (size_t i = 0; i < kSlots; ++i) {
            if (m_slots[i].size != 0 && m_slots[i].sequence == h.sequence) {
                slot = i;
                break;
            }
        }
        Slot& s = m_slots[slot];
        s.sequence = h.sequence;
        s.frameSamples = h.frameSamples;
        s.channels = h.channels;
        s.size = uint16_t(size);
        std::memcpy(s.bytes, payload, size);
        if (slot == m_next) m_next = (m_next + 1) % kSlots;
        return true;
    }

    // Hands back the stored payload for `sequence`. The pointer stays valid until the
    // next Store/Clear on this thread, so decode immediately. Repeated lookups for the
    // same sequence keep working (lookups do not evict), which keeps callers simple.
    bool Take(uint32_t sequence, const uint8_t** payload, uint16_t* size, uint16_t* frameSamples = nullptr) const {
        for (const Slot& s : m_slots) {
            if (s.size != 0 && s.sequence == sequence) {
                if (payload) *payload = s.bytes;
                if (size) *size = s.size;
                if (frameSamples) *frameSamples = s.frameSamples;
                return true;
            }
        }
        return false;
    }

    void Clear() {
        for (Slot& s : m_slots) {
            s.sequence = 0;
            s.frameSamples = 0;
            s.channels = 0;
            s.size = 0;
        }
        m_next = 0;
    }

   private:
    struct Slot {
        uint32_t sequence = 0;
        uint16_t frameSamples = 0;
        uint8_t channels = 0;
        uint16_t size = 0;  // 0 means empty
        uint8_t bytes[kMaxPayload] = {};
    };
    std::array<Slot, kSlots> m_slots{};
    size_t m_next = 0;
};

}  // namespace rc
