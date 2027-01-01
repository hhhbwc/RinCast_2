// RinCast module for VRCFaceTracking: the face and eye tracking a Quest sends through RinCast,
// read from the shared memory RinCast Streamer keeps (layout: pc/common/face_tracking.h).
using System.Diagnostics;
using System.IO.MemoryMappedFiles;
using Microsoft.Extensions.Logging;
using VRCFaceTracking;
using VRCFaceTracking.Core.Params.Expressions;
using VRCFaceTracking.Core.Types;

namespace RinCast.VRCFaceTracking;

public class RinCastModule : ExtTrackingModule
{
    const string BlockName = "RinCastFaceTracking";
    const uint Magic = 0x54464352;  // "RCFT"
    const uint Version = 1;

    // Offsets in the block, as in face_tracking.h.
    const int OffMagic = 0, OffVersion = 4, OffSequence = 8, OffUpdated = 16, OffFlags = 24;
    const int OffExpressions = 36, OffLeftGaze = 316, OffRightGaze = 328, BlockSize = 348;
    const int OffUpperFaceConfidence = 28, OffLowerFaceConfidence = 32;
    const int OffLeftGazeConfidence = 340, OffRightGazeConfidence = 344;
    const int ExpressionCount = 70;

    const uint FaceValid = 1, LeftEyeValid = 4, RightEyeValid = 8;
    const long StaleNs = 500_000_000;  // the headset stopped sending
    // Stale alone does not justify a reopen: the streamer is usually still alive, the same block is
    // still mapped, and updatedQpcNs simply stopped advancing, so OpenExisting would hand back the
    // identical mapping. Only a stall this long makes "the streamer restarted and created a new
    // block" the likely explanation, and that is the one case a reopen can actually fix.
    const long StaleReopenNs = 10_000_000_000;
    const long ReopenIntervalNs = 1_000_000_000;  // rebind mapping if streamer restarted
    const long MaxReopenIntervalNs = 30_000_000_000;  // cap reopen backoff while headset is idle

    readonly object _lock = new();
    MemoryMappedFile? _file;
    MemoryMappedViewAccessor? _view;
    bool _active;
    bool _eyeEnabled, _expressionEnabled;
    long _lastReopenNs;
    long _reopenIntervalNs = ReopenIntervalNs;
    readonly float[] _w = new float[ExpressionCount];
    readonly float[] _left = new float[3], _right = new float[3];
    float _upperFaceConf, _lowerFaceConf, _leftGazeConf, _rightGazeConf;
    readonly System.Threading.ManualResetEventSlim _stopEvent = new(false);

    public override (bool SupportsEye, bool SupportsExpression) Supported => (true, true);

    public override (bool eyeSuccess, bool expressionSuccess) Initialize(bool eyeAvailable, bool expressionAvailable)
    {
        ModuleInformation.Name = "RinCast";
        _eyeEnabled = eyeAvailable;
        _expressionEnabled = expressionAvailable;
        // The block appears when a headset first sends its face; until then, keep looking.
        lock (_lock)
        {
            _active = true;
            _reopenIntervalNs = ReopenIntervalNs;
            _lastReopenNs = 0;
            _stopEvent.Reset();
            // VRCFT can initialize a module again after a teardown; start from no mapping so a
            // block from a previous session is never carried over. TryOpenLocked deliberately keeps
            // the current mapping when an open fails, so it will not do this for us.
            DisposeMappingLocked();
            TryOpenLocked();
        }
        return (eyeAvailable, expressionAvailable);
    }

    public override void Update()
    {
        Thread.Sleep(10);
        uint flags;
        long updatedNs;
        bool notReady = false;
        lock (_lock)
        {
            if (!_active) return;
            // Sampled inside the lock. Teardown or another Update can hold it, and MMF I/O below
            // takes time, so a clock read from before the wait would systematically understate how
            // old the data we compare it against is.
            long nowNs = NowNs();
            if (_view == null && !TryOpenLocked())
            {
                notReady = true;
                flags = 0;
                updatedNs = 0;
            }
            else if (!ReadLocked(out flags, out updatedNs))
            {
                // Every seqlock attempt was interrupted, or the mapping is gone. The mapping itself
                // is what is suspect here, so reopening is the right answer.
                ReopenThrottledLocked(nowNs);
                return;
            }
            else
            {
                nowNs = NowNs();  // re-read: the value above predates the MMF read
                if (nowNs - updatedNs > StaleNs)
                {
                    if (nowNs - updatedNs > StaleReopenNs) ReopenThrottledLocked(nowNs);
                    return;  // keeps the last face rather than snapping it shut
                }
            }
            _reopenIntervalNs = ReopenIntervalNs;
        }
        if (notReady)
        {
            _stopEvent.Wait(1000);
            return;
        }

        if ((flags & FaceValid) != 0) MapExpressions();
        if (_eyeEnabled && (flags & LeftEyeValid) != 0 && ConfOk(_leftGazeConf))
            UnifiedTracking.Data.Eye.Left.Gaze = Gaze(_left);
        if (_eyeEnabled && (flags & RightEyeValid) != 0 && ConfOk(_rightGazeConf))
            UnifiedTracking.Data.Eye.Right.Gaze = Gaze(_right);
    }

    public override void Teardown()
    {
        lock (_lock)
        {
            _active = false;
            _stopEvent.Set();
            DisposeMappingLocked();
        }
    }

    // One backoff for both reopen reasons. Previously the read-failure path throttled on a fixed
    // 1s interval and never grew it, so a persistent seqlock failure destroyed and rebuilt the
    // mapping every second forever; the stale path had its own doubling interval. Both now share
    // _reopenIntervalNs, which Update resets to ReopenIntervalNs as soon as fresh data arrives.
    bool ReopenThrottledLocked(long nowNs)
    {
        if (nowNs - _lastReopenNs < _reopenIntervalNs) return false;
        _lastReopenNs = nowNs;
        _reopenIntervalNs = Math.Min(_reopenIntervalNs * 2, MaxReopenIntervalNs);
        return TryOpenLocked(logConnect: false);
    }

    void DisposeMappingLocked()
    {
        _view?.Dispose();
        _file?.Dispose();
        _view = null;
        _file = null;
    }

    // Opens the replacement first and only then releases what we have. Reopening is triggered by a
    // suspect or stale block, i.e. exactly when the streamer may be mid-restart, so the open can
    // legitimately fail; disposing first turned one transient FileNotFoundException into "no mapping
    // at all", dropping face tracking for a frame plus the ~1s not-ready sleep. Now a failed reopen
    // leaves the previous, still readable mapping untouched.
    bool TryOpenLocked(bool logConnect = true)
    {
        MemoryMappedFile? file = null;
        MemoryMappedViewAccessor? view = null;
        try
        {
            file = MemoryMappedFile.OpenExisting(BlockName, MemoryMappedFileRights.Read);
            view = file.CreateViewAccessor(0, BlockSize, MemoryMappedFileAccess.Read);
            // Capacity alongside magic/version: the offsets above are hand-aligned to
            // pc/common/face_tracking.h, whose C++ side has static_assert(sizeof(...) == 348) and
            // this side has nothing, so a shrunken block should at least be reported rather than
            // read past its end.
            if (view.Capacity < BlockSize || view.ReadUInt32(OffMagic) != Magic ||
                view.ReadUInt32(OffVersion) != Version)
            {
                Logger.LogWarning("RinCast: the shared face tracking has another layout; update the module or the streamer");
                view.Dispose();
                file.Dispose();
                return false;  // _file/_view stay exactly as they were
            }
        }
        catch (FileNotFoundException)
        {
            view?.Dispose();
            file?.Dispose();
            return false;  // RinCast Streamer isn't running, or no face sent yet
        }
        catch (Exception ex) when (ex is UnauthorizedAccessException or IOException or ArgumentOutOfRangeException)
        {
            Logger.LogWarning(ex, "RinCast: could not open shared face tracking memory");
            view?.Dispose();
            file?.Dispose();
            return false;
        }
        DisposeMappingLocked();
        _file = file;
        _view = view;
        _lastReopenNs = NowNs();
        if (logConnect) Logger.LogInformation("RinCast: connected to RinCast Streamer");
        return true;
    }

    // A consistent copy: the streamer makes the sequence odd while it writes.
    bool ReadLocked(out uint flags, out long updatedNs)
    {
        flags = 0;
        updatedNs = 0;
        var v = _view;
        if (v == null) return false;
        for (int attempt = 0; attempt < 4; attempt++)
        {
            long before = v.ReadInt64(OffSequence);
            Thread.MemoryBarrier();
            if ((before & 1) != 0) continue;
            flags = v.ReadUInt32(OffFlags);
            updatedNs = v.ReadInt64(OffUpdated);
            v.ReadArray(OffExpressions, _w, 0, ExpressionCount);
            v.ReadArray(OffLeftGaze, _left, 0, 3);
            v.ReadArray(OffRightGaze, _right, 0, 3);
            _upperFaceConf = v.ReadSingle(OffUpperFaceConfidence);
            _lowerFaceConf = v.ReadSingle(OffLowerFaceConfidence);
            _leftGazeConf = v.ReadSingle(OffLeftGazeConfidence);
            _rightGazeConf = v.ReadSingle(OffRightGazeConfidence);
            Thread.MemoryBarrier();
            if (v.ReadInt64(OffSequence) == before) return true;
        }
        return false;
    }

    static long NowNs() => (long)(Stopwatch.GetTimestamp() * (1e9 / Stopwatch.Frequency));

    static float ClampUnit(float x) => float.IsFinite(x) ? Math.Clamp(x, 0f, 1f) : 0f;
    static bool ConfOk(float c) => float.IsFinite(c) && c > 0f;
    static float ClampSigned(float x) => float.IsFinite(x) ? Math.Clamp(x, -1f, 1f) : 0f;

    // Head-space direction (-z ahead) to VRCFaceTracking's gaze: left/right and up/down.
    static Vector2 Gaze(float[] d) => new(ClampSigned(d[0]), ClampSigned(d[1]));

    // XR_FB_face_tracking2's expressions, in its order.
    enum Fb
    {
        BrowLowererL, BrowLowererR, CheekPuffL, CheekPuffR, CheekRaiserL, CheekRaiserR, CheekSuckL, CheekSuckR,
        ChinRaiserB, ChinRaiserT, DimplerL, DimplerR, EyesClosedL, EyesClosedR, EyesLookDownL, EyesLookDownR,
        EyesLookLeftL, EyesLookLeftR, EyesLookRightL, EyesLookRightR, EyesLookUpL, EyesLookUpR, InnerBrowRaiserL,
        InnerBrowRaiserR, JawDrop, JawSidewaysLeft, JawSidewaysRight, JawThrust, LidTightenerL, LidTightenerR,
        LipCornerDepressorL, LipCornerDepressorR, LipCornerPullerL, LipCornerPullerR, LipFunnelerLB, LipFunnelerLT,
        LipFunnelerRB, LipFunnelerRT, LipPressorL, LipPressorR, LipPuckerL, LipPuckerR, LipStretcherL, LipStretcherR,
        LipSuckLB, LipSuckLT, LipSuckRB, LipSuckRT, LipTightenerL, LipTightenerR, LipsToward, LowerLipDepressorL,
        LowerLipDepressorR, MouthLeft, MouthRight, NoseWrinklerL, NoseWrinklerR, OuterBrowRaiserL, OuterBrowRaiserR,
        UpperLidRaiserL, UpperLidRaiserR, UpperLipRaiserL, UpperLipRaiserR, TongueTipInterdental, TongueTipAlveolar,
        TongueFrontDorsalPalate, TongueMidDorsalPalate, TongueBackDorsalVelar, TongueOut, TongueRetreat,
    }

    float W(Fb e) => ClampUnit(_w[(int)e]);

    static void Set(UnifiedExpressions u, float weight) => UnifiedTracking.Data.Shapes[(int)u].Weight = weight;

    void MapExpressions()
    {
        if (_eyeEnabled && ConfOk(_upperFaceConf))
        {
            // Written in full: the eye data may be structs, and a copy would change nothing.
            UnifiedTracking.Data.Eye.Left.Openness = 1f - W(Fb.EyesClosedL);
            UnifiedTracking.Data.Eye.Right.Openness = 1f - W(Fb.EyesClosedR);
        }
        if (!_expressionEnabled) return;

        if (ConfOk(_upperFaceConf))
        {
            Set(UnifiedExpressions.EyeWideLeft, W(Fb.UpperLidRaiserL));
            Set(UnifiedExpressions.EyeWideRight, W(Fb.UpperLidRaiserR));
            Set(UnifiedExpressions.EyeSquintLeft, W(Fb.LidTightenerL));
            Set(UnifiedExpressions.EyeSquintRight, W(Fb.LidTightenerR));
            Set(UnifiedExpressions.BrowLowererLeft, W(Fb.BrowLowererL));
            Set(UnifiedExpressions.BrowLowererRight, W(Fb.BrowLowererR));
            Set(UnifiedExpressions.BrowPinchLeft, W(Fb.BrowLowererL));
            Set(UnifiedExpressions.BrowPinchRight, W(Fb.BrowLowererR));
            Set(UnifiedExpressions.BrowInnerUpLeft, W(Fb.InnerBrowRaiserL));
            Set(UnifiedExpressions.BrowInnerUpRight, W(Fb.InnerBrowRaiserR));
            Set(UnifiedExpressions.BrowOuterUpLeft, W(Fb.OuterBrowRaiserL));
            Set(UnifiedExpressions.BrowOuterUpRight, W(Fb.OuterBrowRaiserR));
            Set(UnifiedExpressions.CheekPuffLeft, W(Fb.CheekPuffL));
            Set(UnifiedExpressions.CheekPuffRight, W(Fb.CheekPuffR));
            Set(UnifiedExpressions.CheekSuckLeft, W(Fb.CheekSuckL));
            Set(UnifiedExpressions.CheekSuckRight, W(Fb.CheekSuckR));
            Set(UnifiedExpressions.CheekSquintLeft, W(Fb.CheekRaiserL));
            Set(UnifiedExpressions.CheekSquintRight, W(Fb.CheekRaiserR));
            Set(UnifiedExpressions.NoseSneerLeft, W(Fb.NoseWrinklerL));
            Set(UnifiedExpressions.NoseSneerRight, W(Fb.NoseWrinklerR));
        }

        if (ConfOk(_lowerFaceConf))
        {
            Set(UnifiedExpressions.JawOpen, W(Fb.JawDrop));
            Set(UnifiedExpressions.JawLeft, W(Fb.JawSidewaysLeft));
            Set(UnifiedExpressions.JawRight, W(Fb.JawSidewaysRight));
            Set(UnifiedExpressions.JawForward, W(Fb.JawThrust));
            Set(UnifiedExpressions.MouthClosed, W(Fb.LipsToward));
            Set(UnifiedExpressions.MouthUpperUpLeft, W(Fb.UpperLipRaiserL));
            Set(UnifiedExpressions.MouthUpperUpRight, W(Fb.UpperLipRaiserR));
            Set(UnifiedExpressions.MouthLowerDownLeft, W(Fb.LowerLipDepressorL));
            Set(UnifiedExpressions.MouthLowerDownRight, W(Fb.LowerLipDepressorR));
            Set(UnifiedExpressions.MouthCornerPullLeft, W(Fb.LipCornerPullerL));
            Set(UnifiedExpressions.MouthCornerPullRight, W(Fb.LipCornerPullerR));
            Set(UnifiedExpressions.MouthCornerSlantLeft, W(Fb.LipCornerPullerL));
            Set(UnifiedExpressions.MouthCornerSlantRight, W(Fb.LipCornerPullerR));
            Set(UnifiedExpressions.MouthFrownLeft, W(Fb.LipCornerDepressorL));
            Set(UnifiedExpressions.MouthFrownRight, W(Fb.LipCornerDepressorR));
            Set(UnifiedExpressions.MouthStretchLeft, W(Fb.LipStretcherL));
            Set(UnifiedExpressions.MouthStretchRight, W(Fb.LipStretcherR));
            Set(UnifiedExpressions.MouthDimpleLeft, W(Fb.DimplerL));
            Set(UnifiedExpressions.MouthDimpleRight, W(Fb.DimplerR));
            Set(UnifiedExpressions.MouthRaiserUpper, W(Fb.ChinRaiserT));
            Set(UnifiedExpressions.MouthRaiserLower, W(Fb.ChinRaiserB));
            Set(UnifiedExpressions.MouthPressLeft, W(Fb.LipPressorL));
            Set(UnifiedExpressions.MouthPressRight, W(Fb.LipPressorR));
            Set(UnifiedExpressions.MouthTightenerLeft, W(Fb.LipTightenerL));
            Set(UnifiedExpressions.MouthTightenerRight, W(Fb.LipTightenerR));
            Set(UnifiedExpressions.MouthUpperLeft, W(Fb.MouthLeft));
            Set(UnifiedExpressions.MouthLowerLeft, W(Fb.MouthLeft));
            Set(UnifiedExpressions.MouthUpperRight, W(Fb.MouthRight));
            Set(UnifiedExpressions.MouthLowerRight, W(Fb.MouthRight));
            Set(UnifiedExpressions.LipFunnelUpperLeft, W(Fb.LipFunnelerLT));
            Set(UnifiedExpressions.LipFunnelUpperRight, W(Fb.LipFunnelerRT));
            Set(UnifiedExpressions.LipFunnelLowerLeft, W(Fb.LipFunnelerLB));
            Set(UnifiedExpressions.LipFunnelLowerRight, W(Fb.LipFunnelerRB));
            Set(UnifiedExpressions.LipPuckerUpperLeft, W(Fb.LipPuckerL));
            Set(UnifiedExpressions.LipPuckerLowerLeft, W(Fb.LipPuckerL));
            Set(UnifiedExpressions.LipPuckerUpperRight, W(Fb.LipPuckerR));
            Set(UnifiedExpressions.LipPuckerLowerRight, W(Fb.LipPuckerR));
            Set(UnifiedExpressions.LipSuckUpperLeft, W(Fb.LipSuckLT));
            Set(UnifiedExpressions.LipSuckUpperRight, W(Fb.LipSuckRT));
            Set(UnifiedExpressions.LipSuckLowerLeft, W(Fb.LipSuckLB));
            Set(UnifiedExpressions.LipSuckLowerRight, W(Fb.LipSuckRB));
            Set(UnifiedExpressions.TongueOut, W(Fb.TongueOut));
        }
    }

}
