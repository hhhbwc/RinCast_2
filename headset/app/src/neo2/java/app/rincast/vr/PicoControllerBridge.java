package app.rincast.vr;

import android.app.Activity;
import android.content.Context;
import android.os.SystemClock;
import android.util.Log;
import android.view.WindowManager;

import com.picovr.picovrlib.cvcontrollerclient.BindControllerCallback;
import com.picovr.picovrlib.cvcontrollerclient.ControllerClient;

/**
 * Neo 2 / Neo 2 Eye CV controller service bridge (compiled only in the neo2 flavor).
 * Defers startControllerThread(1, 1) until both controllers stay connected for
 * CTRL_SETTLE_MS so the service does not bind handedness with a single controller.
 */
public final class PicoControllerBridge {
    private static final String TAG = "RinCastNeo2Ctrl";
    private static final String CTRL_UNITY_VERSION = "2.8.6.9";
    private static final long CTRL_SETTLE_MS = 1500L;
    private static final long CTRL_RECLAIM_SETTLE_MS = 300L;
    private static final long SINGLE_CTRL_FALLBACK_MS = 4000L;

    private static final int EXT_JOY_X = 0;
    private static final int EXT_JOY_Y = 5;
    private static final int EXT_MENU = 15;
    private static final int EXT_JOY_CLICK = 20;
    private static final int EXT_TRIGGER = 35;
    private static final int EXT_BATTERY = 40;
    private static final int EXT_AX = 45;
    private static final int EXT_BY = 50;
    private static final int EXT_GRIP_RIGHT = 55;
    private static final int EXT_GRIP_LEFT = 60;
    private static final int LEGACY_TRIG = 7;

    private static volatile boolean sRunning = false;
    private static volatile boolean sBindRequested = false;
    private static volatile boolean sServiceBound = false;
    private static volatile long sBindGen = 0L;
    private static volatile boolean sForeground = true;
    private static volatile boolean sConn0 = false;
    private static volatile boolean sConn1 = false;
    private static volatile boolean sStarted = false;
    private static volatile long sSettleMs = CTRL_SETTLE_MS;
    private static long sBothConnSinceMs = 0L;
    private static long sAnyConnSinceMs = 0L;
    private static Thread sThread;
    private static Context sAppContext;
    private static Activity sActivity;

    private PicoControllerBridge() {}

    private static void setKeepScreenOn(final boolean keepOn) {
        final Activity act = sActivity;
        if (act == null) return;
        try {
            act.runOnUiThread(() -> {
                try {
                    if (act.isFinishing() || act.isDestroyed()) return;
                    if (keepOn) {
                        act.getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                    } else {
                        act.getWindow().clearFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
                    }
                } catch (Throwable ignored) {}
            });
        } catch (Throwable ignored) {}
    }

    private static native void nativeLog(int level, String msg);

    private static native void nativeOnControllerState(
            int hand, int connected, float[] sensor, float[] angVel, int[] keys);

    private static native void nativeGetHeadData(float[] out7);

    private static void log(int level, String msg) {
        if (level >= Log.ERROR) Log.e(TAG, msg);
        else if (level == Log.WARN) Log.w(TAG, msg);
        else Log.i(TAG, msg);
        try {
            nativeLog(level, msg);
        } catch (Throwable ignored) {}
    }

    public static synchronized void start(Context context) {
        if (context == null || sRunning || sBindRequested) return;
        sBindRequested = true;
        final long gen = ++sBindGen;
        sAppContext = context.getApplicationContext();
        sActivity = (context instanceof Activity) ? (Activity) context : null;
        sForeground = true;
        sStarted = false;
        sSettleMs = CTRL_SETTLE_MS;
        sBothConnSinceMs = 0L;
        sAnyConnSinceMs = 0L;
        setKeepScreenOn(true);
        try {
            log(Log.INFO, "bindControllerService starting");
            ControllerClient.registerBindCallback(new BindControllerCallback() {
                @Override
                public void bindSuccess() {
                    synchronized (PicoControllerBridge.class) {
                        if (!sBindRequested || gen != sBindGen) return;
                        sServiceBound = true;
                        log(Log.INFO, "bindControllerService success");
                        try {
                            ControllerClient.setUnityVersion(CTRL_UNITY_VERSION);
                        } catch (Throwable t) {
                            log(Log.WARN, "setUnityVersion failed: " + t.getMessage());
                        }
                        startPollThread();
                    }
                }

                @Override
                public void unbindSuccess() {
                    final Thread t;
                    synchronized (PicoControllerBridge.class) {
                        if (gen != sBindGen) return;
                        sBindRequested = false;
                        sServiceBound = false;
                        log(Log.INFO, "unbindControllerService success");
                        t = detachPollThreadLocked();
                    }
                    joinPollThread(t);
                }

                @Override
                public void controllerConnectStateChanged(int hand, int state) {
                    if (gen != sBindGen) return;
                    if (hand == 0) sConn0 = (state == 1);
                    else if (hand == 1) sConn1 = (state == 1);
                    log(Log.INFO, "controllerConnectStateChanged hand=" + hand + " state=" + state);
                }
            });
            ControllerClient.bindControllerService(sAppContext);
        } catch (Throwable t) {
            sBindRequested = false;
            sServiceBound = false;
            ++sBindGen;
            log(Log.ERROR, "bindControllerService failed: " + t.getMessage());
        }
    }

    public static synchronized void setForeground(boolean fg) {
        sForeground = fg;
        setKeepScreenOn(fg);
    }

    public static synchronized void reclaim() {
        if (!sRunning) return;
        try {
            ControllerClient.setUnityVersion(CTRL_UNITY_VERSION);
        } catch (Throwable t) {
            log(Log.WARN, "reclaim setUnityVersion failed: " + t.getMessage());
        }
        sSettleMs = CTRL_RECLAIM_SETTLE_MS;
        sBothConnSinceMs = 0L;
        sAnyConnSinceMs = 0L;
        sStarted = false;
        log(Log.INFO, "reclaiming CV controller link after surface return");
    }

    public static void stop() {
        final Thread t;
        final long stopGen;
        synchronized (PicoControllerBridge.class) {
            sBindRequested = false;
            stopGen = ++sBindGen;
            setKeepScreenOn(false);
            t = detachPollThreadLocked();
            sActivity = null;
        }
        joinPollThread(t);
        synchronized (PicoControllerBridge.class) {
            if (stopGen != sBindGen) return;
            if (t != null && t.isAlive()) {
                log(Log.WARN, "ctrl poll thread still alive after join timeout; deferring unbind");
                return;
            }
            if (sThread == t) sThread = null;
            sServiceBound = false;
            final Context ctx = sAppContext;
            sAppContext = null;
            if (ctx != null) {
                try {
                    ControllerClient.unbindControllerService(ctx);
                } catch (Throwable ignored) {}
            }
        }
    }

    public static void vibrate(int hand, float strength, int durationMs) {
        if (!sForeground || strength <= 0f || durationMs <= 0) return;
        try {
            float clamped = strength > 1f ? 1f : strength;
            ControllerClient.vibrateCV2ControllerStrength(clamped, durationMs, hand);
        } catch (Throwable ignored) {}
    }

    private static synchronized void maybeStartControllerThread() {
        if (!sRunning || sStarted) return;
        final long now = SystemClock.uptimeMillis();
        final boolean both = sConn0 && sConn1;
        final boolean any = sConn0 || sConn1;
        if (!any) {
            sBothConnSinceMs = 0L;
            sAnyConnSinceMs = 0L;
            return;
        }
        if (sAnyConnSinceMs == 0L) sAnyConnSinceMs = now;
        boolean ready = false;
        String reason = null;
        if (both) {
            if (sBothConnSinceMs == 0L) sBothConnSinceMs = now;
            if (now - sBothConnSinceMs >= sSettleMs) {
                ready = true;
                reason = "both controllers settled";
            }
        } else {
            sBothConnSinceMs = 0L;
            if (now - sAnyConnSinceMs >= SINGLE_CTRL_FALLBACK_MS) {
                ready = true;
                reason = "single-controller fallback";
            }
        }
        if (!ready) return;
        try {
            try {
                ControllerClient.setUnityVersion(CTRL_UNITY_VERSION);
            } catch (Throwable ignored) {}
            ControllerClient.startControllerThread(1, 1);
            sStarted = true;
            log(Log.INFO, "startControllerThread(1, 1) bound (" + reason + ")");
        } catch (Throwable t) {
            log(Log.ERROR, "startControllerThread failed: " + t.getMessage());
        }
    }

    private static synchronized void startPollThread() {
        if (sRunning || !sBindRequested) return;
        if (sThread != null && sThread.isAlive()) return;
        final long threadGen = sBindGen;
        sRunning = true;
        sThread = new Thread(() -> {
            final float[] headData = new float[7];
            final boolean[] loggedFirstCtrl = new boolean[2];
            final int[] pollErrStreak = new int[2];
            boolean loggedPollErr = false;
            try {
                while (sRunning && threadGen == sBindGen) {
                    if (!sStarted) {
                        try {
                            sConn0 = (ControllerClient.getControllerConnectionState(0) == 1);
                            sConn1 = (ControllerClient.getControllerConnectionState(1) == 1);
                            if (threadGen == sBindGen) maybeStartControllerThread();
                        } catch (Throwable ignored) {}
                    }
                    if (!sRunning || threadGen != sBindGen) break;
                    for (int h = 0; h < 2; h++) {
                        if (!sRunning || threadGen != sBindGen) break;
                        try {
                            int conn = ControllerClient.getControllerConnectionState(h);
                            if (!sRunning || threadGen != sBindGen) break;
                            nativeGetHeadData(headData);
                            float[] sensor = ControllerClient.getControllerSensorState(h, headData);
                            float[] angVel = ControllerClient.getControllerAngularVelocity(h);
                            int[] ext = ControllerClient.getControllerKeyEventUnityExt(h);
                            int[] legacy = ControllerClient.getControllerKeyEvent(h);
                            int gripAnalog = 0;
                            try {
                                gripAnalog = ControllerClient.getControllerGripValue(h);
                            } catch (Throwable ignored) {}
                            int[] keys = new int[11];
                            keys[0] = pick(ext, EXT_JOY_X, 128);
                            keys[1] = pick(ext, EXT_JOY_Y, 128);
                            keys[2] = pick(ext, EXT_TRIGGER);
                            keys[3] = pick(ext, h == 1 ? EXT_GRIP_RIGHT : EXT_GRIP_LEFT);
                            keys[4] = pick(ext, EXT_JOY_CLICK);
                            keys[5] = pick(ext, EXT_MENU);
                            keys[6] = pick(ext, EXT_AX);
                            keys[7] = pick(ext, EXT_BY);
                            keys[8] = pick(legacy, LEGACY_TRIG);
                            keys[9] = gripAnalog;
                            keys[10] = pick(ext, EXT_BATTERY);
                            if (!sRunning || threadGen != sBindGen) break;
                            if (conn == 1 && !loggedFirstCtrl[h] && sensor != null && sensor.length >= 7) {
                                loggedFirstCtrl[h] = true;
                                log(Log.INFO, String.format(java.util.Locale.US,
                                        "first ctrl%d raw: q=(%.3f,%.3f,%.3f,%.3f) p=(%.3f,%.3f,%.3f) joy=(%d,%d) trig=%d grip=%d bat=%d",
                                        h, sensor[0], sensor[1], sensor[2], sensor[3], sensor[4], sensor[5], sensor[6],
                                        keys[0], keys[1], keys[8], keys[9], keys[10]));
                            }
                            pollErrStreak[h] = 0;
                            nativeOnControllerState(h, sForeground ? conn : 0, sensor, angVel, keys);
                        } catch (Throwable t) {
                            pollErrStreak[h]++;
                            if (!loggedPollErr) {
                                loggedPollErr = true;
                                log(Log.WARN, "ctrl poll exception: " + t.getMessage());
                            }
                            if (pollErrStreak[h] == 3) {
                                log(Log.WARN, "ctrl" + h + " failed 3 consecutive polls; marking disconnected to avoid stuck buttons");
                                nativeOnControllerState(h, 0, null, null, null);
                            }
                        }
                    }
                    if (!sRunning || threadGen != sBindGen) break;
                    try {
                        Thread.sleep(11L);
                    } catch (InterruptedException e) {
                        break;
                    }
                }
            } finally {
                final Context unbindCtx;
                final long unbindGen;
                synchronized (PicoControllerBridge.class) {
                    if (sThread == Thread.currentThread()) sThread = null;
                    unbindGen = sBindGen;
                    if (sBindRequested && sServiceBound && !sRunning) {
                        // A fast stop() -> start() may have raced this thread's exit: bindSuccess()
                        // saw the old thread alive and skipped spawning a new one. Only restart
                        // once the service is really bound.
                        startPollThread();
                        unbindCtx = null;
                    } else if (!sBindRequested && sAppContext != null) {
                        // stop() deferred unbind because this thread was still alive past join().
                        unbindCtx = sAppContext;
                        sAppContext = null;
                    } else {
                        unbindCtx = null;
                    }
                }
                if (unbindCtx != null) {
                    // Serialize with start() and re-check the generation, so a newly bound session
                    // cannot be undone by a delayed unbind from the previous generation.
                    synchronized (PicoControllerBridge.class) {
                        if (sBindGen == unbindGen && !sBindRequested) {
                            sServiceBound = false;
                            try {
                                ControllerClient.unbindControllerService(unbindCtx);
                            } catch (Throwable ignored) {}
                        }
                    }
                }
            }
        }, "neo2-ctrl-poll");
        sThread.start();
    }

    private static synchronized Thread detachPollThreadLocked() {
        sRunning = false;
        final Thread t = sThread;
        // Keep sThread pointing at the live thread until its finally block (or confirmed exit)
        // so a fast restart cannot spawn a duplicate neo2-ctrl-poll thread.
        if (t != null && !t.isAlive()) sThread = null;
        sStarted = false;
        sBothConnSinceMs = 0L;
        sAnyConnSinceMs = 0L;
        if (t != null) {
            t.interrupt();
        }
        return t;
    }

    private static void joinPollThread(Thread t) {
        if (t != null && t != Thread.currentThread()) {
            try {
                t.join(200L);
            } catch (InterruptedException e) {
                Thread.currentThread().interrupt();
            }
        }
    }

    private static int pick(int[] arr, int idx) {
        return pick(arr, idx, 0);
    }

    private static int pick(int[] arr, int idx, int fallback) {
        return (arr != null && idx >= 0 && idx < arr.length) ? arr[idx] : fallback;
    }
}
