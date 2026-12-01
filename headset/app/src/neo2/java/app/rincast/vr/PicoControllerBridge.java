package app.rincast.vr;

import android.content.Context;
import android.os.SystemClock;
import android.util.Log;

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
    private static volatile boolean sForeground = true;
    private static volatile boolean sConn0 = false;
    private static volatile boolean sConn1 = false;
    private static volatile boolean sStarted = false;
    private static long sBothConnSinceMs = 0L;
    private static Thread sThread;
    private static Context sAppContext;

    private static final float[] sHeadData = new float[7];

    private PicoControllerBridge() {}

    private static native void nativeOnControllerState(
            int hand, int connected, float[] sensor, float[] angVel, int[] keys);

    private static native void nativeGetHeadData(float[] out7);

    public static synchronized void start(Context context) {
        if (context == null || sRunning) return;
        sAppContext = context.getApplicationContext();
        sForeground = true;
        sStarted = false;
        sBothConnSinceMs = 0L;
        try {
            ControllerClient.registerBindCallback(new BindControllerCallback() {
                @Override
                public void bindSuccess() {
                    try {
                        ControllerClient.setUnityVersion(CTRL_UNITY_VERSION);
                    } catch (Throwable t) {
                        Log.w(TAG, "setUnityVersion failed", t);
                    }
                    startPollThread();
                }

                @Override
                public void unbindSuccess() {
                    stopPollThread();
                }

                @Override
                public void controllerConnectStateChanged(int hand, int state) {
                    if (hand == 0) sConn0 = (state == 1);
                    else if (hand == 1) sConn1 = (state == 1);
                }
            });
            ControllerClient.bindControllerService(sAppContext);
        } catch (Throwable t) {
            Log.e(TAG, "bindControllerService failed", t);
        }
    }

    public static synchronized void setForeground(boolean fg) {
        sForeground = fg;
    }

    public static synchronized void stop() {
        stopPollThread();
        if (sAppContext != null) {
            try {
                ControllerClient.unbindControllerService(sAppContext);
            } catch (Throwable ignored) {}
            sAppContext = null;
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
        if (sStarted) return;
        if (!(sConn0 && sConn1)) {
            sBothConnSinceMs = 0L;
            return;
        }
        long now = SystemClock.uptimeMillis();
        if (sBothConnSinceMs == 0L) {
            sBothConnSinceMs = now;
            return;
        }
        if (now - sBothConnSinceMs < CTRL_SETTLE_MS) return;
        try {
            try {
                ControllerClient.setUnityVersion(CTRL_UNITY_VERSION);
            } catch (Throwable ignored) {}
            ControllerClient.startControllerThread(1, 1);
            sStarted = true;
            Log.i(TAG, "startControllerThread(1, 1) bound after settle");
        } catch (Throwable t) {
            Log.e(TAG, "startControllerThread failed", t);
        }
    }

    private static void startPollThread() {
        if (sRunning) return;
        sRunning = true;
        sThread = new Thread(() -> {
            while (sRunning) {
                if (!sStarted) {
                    try {
                        sConn0 = (ControllerClient.getControllerConnectionState(0) == 1);
                        sConn1 = (ControllerClient.getControllerConnectionState(1) == 1);
                        maybeStartControllerThread();
                    } catch (Throwable ignored) {}
                }
                for (int h = 0; h < 2; h++) {
                    try {
                        int conn = ControllerClient.getControllerConnectionState(h);
                        nativeGetHeadData(sHeadData);
                        float[] sensor = ControllerClient.getControllerSensorState(h, sHeadData);
                        float[] angVel = ControllerClient.getControllerAngularVelocity(h);
                        int[] ext = ControllerClient.getControllerKeyEventUnityExt(h);
                        int[] legacy = ControllerClient.getControllerKeyEvent(h);
                        int gripAnalog = 0;
                        try {
                            gripAnalog = ControllerClient.getControllerGripValue(h);
                        } catch (Throwable ignored) {}
                        int[] keys = new int[11];
                        keys[0] = pick(ext, EXT_JOY_X);
                        keys[1] = pick(ext, EXT_JOY_Y);
                        keys[2] = pick(ext, EXT_TRIGGER);
                        keys[3] = pick(ext, h == 1 ? EXT_GRIP_RIGHT : EXT_GRIP_LEFT);
                        keys[4] = pick(ext, EXT_JOY_CLICK);
                        keys[5] = pick(ext, EXT_MENU);
                        keys[6] = pick(ext, EXT_AX);
                        keys[7] = pick(ext, EXT_BY);
                        keys[8] = pick(legacy, LEGACY_TRIG);
                        keys[9] = gripAnalog;
                        keys[10] = pick(ext, EXT_BATTERY);
                        nativeOnControllerState(h, sForeground ? conn : 0, sensor, angVel, keys);
                    } catch (Throwable ignored) {}
                }
                try {
                    Thread.sleep(11L);
                } catch (InterruptedException e) {
                    break;
                }
            }
        }, "neo2-ctrl-poll");
        sThread.start();
    }

    private static void stopPollThread() {
        sRunning = false;
        if (sThread != null) {
            sThread.interrupt();
            sThread = null;
        }
        sStarted = false;
        sBothConnSinceMs = 0L;
    }

    private static int pick(int[] arr, int idx) {
        return (arr != null && idx >= 0 && idx < arr.length) ? arr[idx] : 0;
    }
}
