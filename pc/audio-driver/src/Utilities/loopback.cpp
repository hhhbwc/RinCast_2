/*++

RinCast virtual audio: loopback ring buffer (see loopback.h).

Called from the WaveRT position-update paths, which run at DISPATCH_LEVEL
under the stream's own spin lock, so this uses a spin lock and non-paged
storage only.

--*/

#include "loopback.h"

namespace {

KSPIN_LOCK  g_Lock;
UCHAR        g_Buffer[RINCAST_LOOPBACK_BYTES];   // lives in the driver's non-paged data section
ULONG       g_Read = 0;
ULONG       g_Fill = 0;

} // namespace

#pragma code_seg()

VOID RinCastLoopbackInit()
{
    KeInitializeSpinLock(&g_Lock);
    g_Read = 0;
    g_Fill = 0;
}

VOID RinCastLoopbackReset()
{
    KIRQL irql;
    KeAcquireSpinLock(&g_Lock, &irql);
    g_Read = 0;
    g_Fill = 0;
    KeReleaseSpinLock(&g_Lock, irql);
}

VOID RinCastLoopbackWrite(_In_reads_bytes_(Size) const UCHAR* Data, _In_ ULONG Size)
{
    // Keep 4-byte frame alignment (48 kHz 16-bit stereo).
    Size -= Size % 4;
    if (Size == 0)
    {
        return;
    }

    KIRQL irql;
    KeAcquireSpinLock(&g_Lock, &irql);

    // Only the most recent audio matters for a live microphone.
    if (Size > RINCAST_LOOPBACK_BYTES)
    {
        Data += Size - RINCAST_LOOPBACK_BYTES;
        Size = RINCAST_LOOPBACK_BYTES;
    }

    ULONG write = (g_Read + g_Fill) % RINCAST_LOOPBACK_BYTES;
    ULONG remaining = Size;
    while (remaining > 0)
    {
        const ULONG run = min(remaining, RINCAST_LOOPBACK_BYTES - write);
        RtlCopyMemory(g_Buffer + write, Data, run);
        Data += run;
        remaining -= run;
        write = (write + run) % RINCAST_LOOPBACK_BYTES;
    }
    g_Fill += Size;
    if (g_Fill > RINCAST_LOOPBACK_BYTES)
    {
        g_Read = (g_Read + (g_Fill - RINCAST_LOOPBACK_BYTES)) % RINCAST_LOOPBACK_BYTES;
        g_Fill = RINCAST_LOOPBACK_BYTES;
    }

    // Bound latency (keep frame alignment: 4 bytes per stereo 16-bit frame).
    if (g_Fill > RINCAST_LOOPBACK_MAX_LAG)
    {
        ULONG drop = g_Fill - RINCAST_LOOPBACK_MAX_LAG / 2;
        drop -= drop % 4;
        g_Read = (g_Read + drop) % RINCAST_LOOPBACK_BYTES;
        g_Fill -= drop;
    }

    KeReleaseSpinLock(&g_Lock, irql);
}

VOID RinCastLoopbackRead(_Out_writes_bytes_(Size) UCHAR* Data, _In_ ULONG Size)
{
    // Ring stores 48 kHz 16-bit stereo (4 B/frame) from eMicFeedDevice;
    // MicArray capture expects 48 kHz 32-bit stereo (8 B/frame). Expand 16-bit -> 32-bit cleanly.
    KIRQL irql;
    KeAcquireSpinLock(&g_Lock, &irql);

    const ULONG requestedInBytes = (Size / 8) * 4;
    ULONG available = min(requestedInBytes, g_Fill);
    available -= available % 4;
    ULONG remaining = available;
    ULONG totalConsumed = 0;
    INT32* out32 = reinterpret_cast<INT32*>(Data);
    while (remaining >= 4)
    {
        const ULONG run = min(remaining, RINCAST_LOOPBACK_BYTES - g_Read);
        const ULONG frameCount = run / 4;
        const ULONG consumed = frameCount * 4;
        if (consumed == 0)
        {
            // Defensive guard: never spin if g_Read is ever unaligned at wrap boundary.
            break;
        }
        const ULONG sampleCount = frameCount * 2;
        const INT16* src16 = reinterpret_cast<const INT16*>(g_Buffer + g_Read);
        for (ULONG i = 0; i < sampleCount; ++i)
        {
            *out32++ = static_cast<INT32>(src16[i]) << 16;
        }
        remaining -= consumed;
        totalConsumed += consumed;
        g_Read = (g_Read + consumed) % RINCAST_LOOPBACK_BYTES;
    }
    g_Fill -= totalConsumed;

    KeReleaseSpinLock(&g_Lock, irql);

    // Underrun: silence.
    const ULONG writtenBytes = totalConsumed * 2;
    if (writtenBytes < Size)
    {
        RtlZeroMemory(Data + writtenBytes, Size - writtenBytes);
    }
}
