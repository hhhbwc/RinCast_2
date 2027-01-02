package app.rincast.vr;

import android.Manifest;
import android.app.NativeActivity;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.media.AudioAttributes;
import android.media.AudioFormat;
import android.media.AudioTrack;
import android.media.MediaCodecInfo;
import android.media.MediaCodecList;
import android.net.ConnectivityManager;
import android.net.LinkProperties;
import android.net.Network;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.net.wifi.WifiManager;
import android.os.Build;
import android.os.Bundle;
import android.os.PowerManager;
import android.speech.tts.TextToSpeech;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.nio.charset.StandardCharsets;
import java.util.UUID;

/**
 * The whole app is native (OpenXR + OpenGL ES in librincast.so). This class only
 * provides the few platform services that have no NDK equivalent: HTTPS,
 * runtime permissions, Wi-Fi performance locks and a stable device id.
 * Native code calls these methods through JNI.
 */
public class MainActivity extends NativeActivity {
    // Packed level (low byte) and charging status; -1 means unavailable.
    public int getHeadsetBattery() {
        Intent state = registerReceiver(null, new android.content.IntentFilter(Intent.ACTION_BATTERY_CHANGED));
        if (state == null || !state.getBooleanExtra(android.os.BatteryManager.EXTRA_PRESENT, true)) return -1;
        int level = state.getIntExtra(android.os.BatteryManager.EXTRA_LEVEL, -1);
        int scale = state.getIntExtra(android.os.BatteryManager.EXTRA_SCALE, -1);
        if (level < 0 || scale <= 0 || level > scale) return -1;
        int status = state.getIntExtra(android.os.BatteryManager.EXTRA_STATUS, android.os.BatteryManager.BATTERY_STATUS_UNKNOWN);
        boolean known = status == android.os.BatteryManager.BATTERY_STATUS_CHARGING ||
            status == android.os.BatteryManager.BATTERY_STATUS_DISCHARGING ||
            status == android.os.BatteryManager.BATTERY_STATUS_NOT_CHARGING ||
            status == android.os.BatteryManager.BATTERY_STATUS_FULL;
        return Math.round(100f * level / scale) | (known ? 256 : 0) |
            (status == android.os.BatteryManager.BATTERY_STATUS_CHARGING ? 512 : 0);
    }
    static {
        System.loadLibrary("rincast");
    }

    private WifiManager.WifiLock wifiLock;
    private WifiManager.WifiLock wifiHighPerfLock;
    private WifiManager.MulticastLock multicastLock;
    private PowerManager.WakeLock wakeLock;
    private volatile boolean activityDestroyed = false;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        // Permissions are asked for by the native side once the first frame is up: PICO's VR
        // permission screen takes over the display, and asking here (before anything is drawn)
        // is what left the app looking like it wouldn't open after an update.
    }

    @Override
    protected void onDestroy() {
        activityDestroyed = true;
        setStreamingLocks(false);
        setUsbNetwork(false);
        synchronized (uiSoundsLock) {
            uiSoundsDestroyed = true;
            for (int i = 0; i < uiSounds.length; i++) {
                if (uiSounds[i] != null) {
                    try { uiSounds[i].release(); } catch (Throwable ignored) {}
                    uiSounds[i] = null;
                }
            }
        }
        pendingSpeech = null;
        if (tts != null) {
            try { tts.shutdown(); } catch (Throwable ignored) {}
            tts = null;
            ttsReady = false;
        }
        super.onDestroy();
    }

    // ---- A USB cable to the PC (Horizon OS 2.5+) ------------------------------------
    // The headset offers the cable as a network of its own: IPv6 link-local, no internet.
    // Asked for once; the user allows it in a system dialog, which only shows while RinCast is
    // in front. Native code polls usbNetworkState().

    private ConnectivityManager.NetworkCallback usbCallback;
    private volatile int usbState = 0;  // 0 off, 1 waiting for a cable, 2 connected, 3 not allowed
    private volatile long usbHandle = 0;
    private volatile String usbInterface = "";
    private volatile int usbKbps = 0;

    public synchronized void setUsbNetwork(boolean on) {
        final ConnectivityManager cm =
            (ConnectivityManager) getApplicationContext().getSystemService(Context.CONNECTIVITY_SERVICE);
        if (cm == null) return;
        if (!on) {
            if (usbCallback != null) {
                try { cm.unregisterNetworkCallback(usbCallback); } catch (Throwable ignored) { }
                usbCallback = null;
            }
            usbState = 0;
            usbHandle = 0;
            usbInterface = "";
            usbKbps = 0;
            return;
        }
        if (usbCallback != null || activityDestroyed) return;
        try {
            final NetworkRequest.Builder builder = new NetworkRequest.Builder();
            // NetworkCapabilities.TRANSPORT_USB was introduced in Android 12 (API 31).
            // On Android 10/11 (such as PICO OS based on Android 10), TRANSPORT_USB throws IllegalArgumentException: Invalid TransportType 8.
            if (Build.VERSION.SDK_INT >= 31) {
                builder.addTransportType(NetworkCapabilities.TRANSPORT_USB);
            } else {
                builder.addTransportType(NetworkCapabilities.TRANSPORT_ETHERNET);
            }
            builder.removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET);
            builder.removeCapability(NetworkCapabilities.NET_CAPABILITY_TRUSTED);
            final NetworkRequest request = builder.build();
            usbCallback = new ConnectivityManager.NetworkCallback() {
                @Override public void onAvailable(Network network) {
                    synchronized (MainActivity.this) {
                        if (usbCallback != this) return;
                        usbHandle = network.getNetworkHandle();
                        LinkProperties lp = cm.getLinkProperties(network);
                        if (lp != null && lp.getInterfaceName() != null) usbInterface = lp.getInterfaceName();
                        usbState = 2;
                    }
                }
                @Override public void onLinkPropertiesChanged(Network network, LinkProperties lp) {
                    synchronized (MainActivity.this) {
                        if (usbCallback != this) return;
                        if (lp != null && lp.getInterfaceName() != null) usbInterface = lp.getInterfaceName();
                    }
                }
                @Override public void onCapabilitiesChanged(Network network, NetworkCapabilities caps) {
                    synchronized (MainActivity.this) {
                        if (usbCallback != this) return;
                        if (caps != null) usbKbps = caps.getLinkDownstreamBandwidthKbps();
                    }
                }
                @Override public void onLost(Network network) {
                    synchronized (MainActivity.this) {
                        if (usbCallback != this) return;
                        usbHandle = 0;
                        usbInterface = "";
                        usbKbps = 0;
                        usbState = 1;
                    }
                }
                @Override public void onUnavailable() {
                    // Declined, or asked while in the background: the request is gone.
                    synchronized (MainActivity.this) {
                        if (usbCallback != this) return;
                        usbCallback = null;
                        usbHandle = 0;
                        usbInterface = "";
                        usbKbps = 0;
                        usbState = 3;
                    }
                }
            };
            usbState = 1;
            cm.requestNetwork(request, usbCallback);
        } catch (Throwable e) {
            usbCallback = null;
            usbHandle = 0;
            usbInterface = "";
            usbKbps = 0;
            usbState = 3;
        }
    }

    /** "state,handle,kbps,interface". */
    public String usbNetworkState() {
        return usbState + "," + usbHandle + "," + usbKbps + "," + usbInterface;
    }

    /**
     * Dynamically queries hardware decoder capabilities:
     * returns int[] of [h264, hevc, hevc10, av1, av110, maxWidth, maxHeight].
     */
    private static int maxHeightForWidth(MediaCodecInfo.VideoCapabilities vc, int width) {
        if (vc == null) return 0;
        if (width > 0) {
            try {
                return vc.getSupportedHeightsFor(width).getUpper();
            } catch (Throwable ignored) {}
        }
        try {
            return vc.getSupportedHeights().getUpper();
        } catch (Throwable ignored) {
            return 0;
        }
    }

    public int[] queryVideoDecoderCaps() {
        final int[] result = new int[]{1, 0, 0, 0, 0, 1920, 1920};
        try {
            int maxW = 0, maxH = 0;
            int hevcMaxW = 0, hevcMaxH = 0;
            int av1MaxW = 0, av1MaxH = 0;
            int h264MaxW = 0, h264MaxH = 0;
            boolean anyHw = false;
            boolean hasH264 = false, hasHevc = false, hasHevc10 = false, hasAv1 = false, hasAv110 = false;
            MediaCodecList list = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
            MediaCodecInfo[] codecInfos = list.getCodecInfos();
            if (codecInfos != null) {
                for (MediaCodecInfo info : codecInfos) {
                    if (info == null || info.isEncoder()) continue;
                    if (Build.VERSION.SDK_INT >= 29) {
                        try {
                            if (info.isSoftwareOnly() || info.isAlias()) continue;
                        } catch (Throwable ignored) {}
                    }
                    if (info.getName() == null) continue;
                    String name = info.getName().toLowerCase(java.util.Locale.ROOT);
                    if (name.contains(".secure") || name.startsWith("c2.android.") || name.startsWith("omx.google.") ||
                        name.startsWith("omx.ffmpeg.") || name.startsWith("c2.google.") ||
                        name.startsWith("c2.vda.") || name.startsWith("omx.ittiam.") ||
                        name.contains(".sw.") || name.endsWith("_sw")) {
                        continue;
                    }
                    String[] types = info.getSupportedTypes();
                    if (types == null) continue;
                    for (String type : types) {
                        if (type == null) continue;
                        if (type.equalsIgnoreCase("video/avc")) {
                            anyHw = true;
                            hasH264 = true;
                            try {
                                MediaCodecInfo.CodecCapabilities caps = info.getCapabilitiesForType(type);
                                if (caps != null && caps.getVideoCapabilities() != null) {
                                    MediaCodecInfo.VideoCapabilities vc = caps.getVideoCapabilities();
                                    int w = vc.getSupportedWidths().getUpper();
                                    int h = maxHeightForWidth(vc, w);
                                    h264MaxW = Math.max(h264MaxW, w);
                                    h264MaxH = Math.max(h264MaxH, h);
                                }
                            } catch (Throwable ignored) {}
                        } else if (type.equalsIgnoreCase("video/hevc")) {
                            anyHw = true;
                            hasHevc = true;
                            try {
                                MediaCodecInfo.CodecCapabilities caps = info.getCapabilitiesForType(type);
                                if (caps != null) {
                                    if (caps.profileLevels != null) {
                                        for (MediaCodecInfo.CodecProfileLevel pl : caps.profileLevels) {
                                            if (pl == null) continue;
                                            if (pl.profile == MediaCodecInfo.CodecProfileLevel.HEVCProfileMain10 ||
                                                pl.profile == 0x1000 || pl.profile == 0x2000) {
                                                hasHevc10 = true;
                                                break;
                                            }
                                        }
                                    }
                                    if (caps.getVideoCapabilities() != null) {
                                        MediaCodecInfo.VideoCapabilities vc = caps.getVideoCapabilities();
                                        int w = vc.getSupportedWidths().getUpper();
                                        int h = maxHeightForWidth(vc, w);
                                        hevcMaxW = Math.max(hevcMaxW, w);
                                        hevcMaxH = Math.max(hevcMaxH, h);
                                    }
                                }
                            } catch (Throwable ignored) {}
                        } else if (type.equalsIgnoreCase("video/av01")) {
                            anyHw = true;
                            hasAv1 = true;
                            try {
                                MediaCodecInfo.CodecCapabilities caps = info.getCapabilitiesForType(type);
                                if (caps != null) {
                                    if (caps.profileLevels != null) {
                                        for (MediaCodecInfo.CodecProfileLevel pl : caps.profileLevels) {
                                            if (pl == null) continue;
                                            if (pl.profile == 0x2 /* AV1ProfileMain10 */ ||
                                                pl.profile == 0x1000 || pl.profile == 0x2000) {
                                                hasAv110 = true;
                                                break;
                                            }
                                        }
                                    }
                                    if (caps.getVideoCapabilities() != null) {
                                        MediaCodecInfo.VideoCapabilities vc = caps.getVideoCapabilities();
                                        int w = vc.getSupportedWidths().getUpper();
                                        int h = maxHeightForWidth(vc, w);
                                        av1MaxW = Math.max(av1MaxW, w);
                                        av1MaxH = Math.max(av1MaxH, h);
                                    }
                                }
                            } catch (Throwable ignored) {}
                        }
                    }
                }
            }
            if (anyHw) {
                result[0] = hasH264 ? 1 : 0;
                result[1] = hasHevc ? 1 : 0;
            }
            if (hasHevc && hevcMaxW > 0 && hevcMaxH > 0) {
                maxW = hevcMaxW;
                maxH = hevcMaxH;
            } else if (hasAv1 && av1MaxW > 0 && av1MaxH > 0) {
                maxW = av1MaxW;
                maxH = av1MaxH;
            } else {
                maxW = h264MaxW;
                maxH = h264MaxH;
            }
            if (hasHevc10) result[2] = 1;
            if (hasAv1) result[3] = 1;
            if (hasAv110) result[4] = 1;
            if (maxW > 0) result[5] = maxW;
            if (maxH > 0) result[6] = maxH;
        } catch (Throwable ignored) {}
        return result;
    }

    /**
     * Reports whether a decoder for the given MIME type advertises the Android 11
     * (API 30) low-latency decode feature. The feature is API 30+, so older
     * builds report false instead of probing an unknown capability.
     */
    public boolean hasLowLatencyDecoder(String mime) {
        if (Build.VERSION.SDK_INT < 30 || mime == null) return false;
        try {
            MediaCodecList list = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
            MediaCodecInfo[] codecInfos = list.getCodecInfos();
            if (codecInfos == null) return false;
            for (MediaCodecInfo info : codecInfos) {
                if (info == null || info.isEncoder()) continue;
                try {
                    MediaCodecInfo.CodecCapabilities caps = info.getCapabilitiesForType(mime);
                    if (caps != null &&
                        caps.isFeatureSupported(MediaCodecInfo.CodecCapabilities.FEATURE_LowLatency)) {
                        return true;
                    }
                } catch (Throwable ignored) {}
            }
        } catch (Throwable ignored) {}
        return false;
    }

    /**
     * Checks whether any decoder for the MIME type supports the given resolution
     * and frame rate together: on XR2-class headsets the size and rate are not
     * independent limits, so the upper-width/height alone can mislead.
     */
    public boolean isVideoSizeAndRateSupported(String mime, int w, int h, double fps) {
        if (mime == null || w <= 0 || h <= 0 || fps <= 0) return false;
        try {
            MediaCodecList list = new MediaCodecList(MediaCodecList.REGULAR_CODECS);
            MediaCodecInfo[] codecInfos = list.getCodecInfos();
            if (codecInfos == null) return false;
            for (MediaCodecInfo info : codecInfos) {
                if (info == null || info.isEncoder()) continue;
                String[] types = info.getSupportedTypes();
                if (types == null) continue;
                boolean matches = false;
                for (String type : types) {
                    if (type != null && type.equalsIgnoreCase(mime)) { matches = true; break; }
                }
                if (!matches) continue;
                MediaCodecInfo.CodecCapabilities caps = info.getCapabilitiesForType(mime);
                if (caps == null) continue;
                MediaCodecInfo.VideoCapabilities vc = caps.getVideoCapabilities();
                if (vc == null) continue;
                try {
                    if (vc.getSupportedWidths().contains(w) &&
                        vc.getSupportedHeightsFor(w).contains(h) &&
                        vc.areSizeAndRateSupported(w, h, fps)) {
                        return true;
                    }
                } catch (Throwable ignored) {}
            }
        } catch (Throwable ignored) {}
        return false;
    }

    /** Stable random id for this installation (used to recognize the headset). */
    public synchronized String getRinCastDeviceId() {
        SharedPreferences prefs = getSharedPreferences("rincast", Context.MODE_PRIVATE);
        String id = prefs.getString("deviceId", null);
        if (id == null || id.isEmpty()) {
            id = UUID.randomUUID().toString().replace("-", "").substring(0, 24);
            prefs.edit().putString("deviceId", id).apply();
        }
        return id;
    }

    public String getDeviceModel() {
        return Build.MODEL != null ? Build.MODEL : "Android";
    }

    public String getFilesPath() {
        final File dir = getFilesDir();
        return dir != null ? dir.getAbsolutePath() : "";
    }

    /** The system's language as a BCP 47 tag, e.g. "zh-CN", for the UI's "auto" language. */
    public String getSystemLocale() {
        try {
            android.os.LocaleList locales = android.content.res.Resources.getSystem().getConfiguration().getLocales();
            if (locales != null && !locales.isEmpty() && locales.get(0) != null) {
                return locales.get(0).toLanguageTag();
            }
        } catch (Throwable ignored) {}
        try {
            return java.util.Locale.getDefault().toLanguageTag();
        } catch (Throwable ignored) {}
        return "en-US";
    }

    public boolean hasMicPermission() {
        return checkSelfPermission(Manifest.permission.RECORD_AUDIO) == PackageManager.PERMISSION_GRANTED;
    }

    /**
     * Keeps Wi-Fi in its low-latency mode and the CPU awake while streaming;
     * the multicast lock lets us receive LAN discovery broadcasts.
     */
    public synchronized void setStreamingLocks(boolean enable) {
        WifiManager wifi = null;
        try {
            wifi = (WifiManager) getApplicationContext().getSystemService(Context.WIFI_SERVICE);
        } catch (Throwable ignored) {}
        if (enable && !activityDestroyed) {
            if (wifiLock == null && wifi != null) {
                try {
                    int mode = Build.VERSION.SDK_INT >= 29 ? WifiManager.WIFI_MODE_FULL_LOW_LATENCY
                                                           : WifiManager.WIFI_MODE_FULL_HIGH_PERF;
                    wifiLock = wifi.createWifiLock(mode, "rincast:stream");
                    wifiLock.acquire();
                } catch (Throwable ignored) { wifiLock = null; }
            }
            // The low-latency lock only counts while Android sees the app in the foreground
            // with the screen on, which headsets don't all report while it's in VR. Holding the
            // high-performance one as well keeps the radio out of power save there too.
            if (wifiHighPerfLock == null && wifi != null && Build.VERSION.SDK_INT >= 29) {
                wifiHighPerfLock = wifi.createWifiLock(WifiManager.WIFI_MODE_FULL_HIGH_PERF, "rincast:stream-hp");
                wifiHighPerfLock.acquire();
            }
            if (multicastLock == null && wifi != null) {
                try {
                    multicastLock = wifi.createMulticastLock("rincast:discovery");
                    multicastLock.acquire();
                } catch (Throwable ignored) { multicastLock = null; }
            }
            if (wakeLock == null) {
                try {
                    PowerManager pm = (PowerManager) getApplicationContext().getSystemService(Context.POWER_SERVICE);
                    if (pm != null) {
                        wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "rincast:stream");
                        wakeLock.acquire();
                    }
                } catch (Throwable ignored) { wakeLock = null; }
            }
        } else {
            if (wifiLock != null) {
                try { if (wifiLock.isHeld()) wifiLock.release(); } catch (Throwable ignored) {}
                wifiLock = null;
            }
            if (wifiHighPerfLock != null) {
                try { if (wifiHighPerfLock.isHeld()) wifiHighPerfLock.release(); } catch (Throwable ignored) {}
                wifiHighPerfLock = null;
            }
            if (multicastLock != null) {
                try { if (multicastLock.isHeld()) multicastLock.release(); } catch (Throwable ignored) {}
                multicastLock = null;
            }
            if (wakeLock != null) {
                try { if (wakeLock.isHeld()) wakeLock.release(); } catch (Throwable ignored) {}
                wakeLock = null;
            }
        }
    }

    // ---- Interface sounds and spoken labels -----------------------------------------

    private final Object uiSoundsLock = new Object();
    private final AudioTrack[] uiSounds = new AudioTrack[3];
    private boolean uiSoundsDestroyed = false;
    private TextToSpeech tts;
    private volatile boolean ttsReady = false;
    private volatile String pendingSpeech;

    // A short soft tone: one note per frequency, each with a fast decay.
    private static AudioTrack makeSound(double[] notes, int noteMs, double volume) {
        final int rate = 48000, noteFrames = rate * noteMs / 1000;
        final short[] pcm = new short[noteFrames * notes.length];
        for (int n = 0; n < notes.length; n++) {
            for (int i = 0; i < noteFrames; i++) {
                final double t = (double) i / rate;
                final double envelope = Math.min(1.0, i / 96.0) * Math.exp(-t * 2000.0 / noteMs / 4.0);
                pcm[n * noteFrames + i] = (short) (Math.sin(2 * Math.PI * notes[n] * t) * envelope * volume * 32767);
            }
        }
        final AudioTrack track = new AudioTrack.Builder()
            .setAudioAttributes(new AudioAttributes.Builder()
                .setUsage(AudioAttributes.USAGE_ASSISTANCE_SONIFICATION)
                .setContentType(AudioAttributes.CONTENT_TYPE_SONIFICATION).build())
            .setAudioFormat(new AudioFormat.Builder().setSampleRate(rate)
                .setEncoding(AudioFormat.ENCODING_PCM_16BIT).setChannelMask(AudioFormat.CHANNEL_OUT_MONO).build())
            .setBufferSizeInBytes(pcm.length * 2)
            .setTransferMode(AudioTrack.MODE_STATIC).build();
        if (track.getState() != AudioTrack.STATE_INITIALIZED) {
            try { track.release(); } catch (Throwable ignored) {}
            return null;
        }
        track.write(pcm, 0, pcm.length);
        return track;
    }

    public void playUiSound(int kind) {
        synchronized (uiSoundsLock) {
            try {
                if (uiSoundsDestroyed || activityDestroyed || kind < 0 || kind >= uiSounds.length) return;
                if (uiSounds[0] == null) uiSounds[0] = makeSound(new double[] {1400}, 25, 0.12);
                if (uiSounds[1] == null) uiSounds[1] = makeSound(new double[] {660, 990}, 90, 0.2);
                if (uiSounds[2] == null) uiSounds[2] = makeSound(new double[] {440, 330}, 130, 0.22);
                final AudioTrack t = uiSounds[kind];
                if (t == null) return;
                t.stop();
                t.reloadStaticData();
                t.play();
            } catch (Throwable e) {
                // Sounds are a nicety: never let them disturb the app.
            }
        }
    }

    /** Whether the app can read the shared storage the screenshots feature needs. */
    public boolean screenshotStorageOk() {
        if (android.os.Build.VERSION.SDK_INT >= 30 && android.os.Environment.isExternalStorageManager()) return true;
        final String p = android.os.Build.VERSION.SDK_INT >= 33
                ? "android.permission.READ_MEDIA_IMAGES" : Manifest.permission.READ_EXTERNAL_STORAGE;
        return checkSelfPermission(p) == PackageManager.PERMISSION_GRANTED;
    }

    /** The system's file-access page for this app, where the screenshots permission lives. */
    public void openStorageSettings() {
        try {
            startActivity(new Intent(android.provider.Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                                     android.net.Uri.parse("package:" + getPackageName())));
        } catch (RuntimeException e) {
            try { startActivity(new Intent(android.provider.Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION)); }
            catch (RuntimeException ignored) {}
        }
    }

    /** Asks for those of the permissions (separated by commas) that aren't granted yet. */
    public void requestPermissionList(String list) {
        if (list == null || list.isEmpty() || activityDestroyed) return;
        final java.util.ArrayList<String> missing = new java.util.ArrayList<>();
        for (String raw : list.split(",")) {
            String p = raw.trim();
            if (p.isEmpty()) continue;
            // Android 13+: READ_EXTERNAL_STORAGE grants nothing any more; reading other
            // apps' images (the screenshots we send to the PC) needs READ_MEDIA_IMAGES.
            if (p.equals(Manifest.permission.READ_EXTERNAL_STORAGE) && android.os.Build.VERSION.SDK_INT >= 33)
                p = "android.permission.READ_MEDIA_IMAGES";
            try {
                if (checkSelfPermission(p) != PackageManager.PERMISSION_GRANTED) missing.add(p);
            } catch (Throwable ignored) {}
        }
        if (!missing.isEmpty()) {
            runOnUiThread(() -> {
                if (activityDestroyed || isFinishing() || isDestroyed()) return;
                try {
                    requestPermissions(missing.toArray(new String[0]), 2);
                } catch (Throwable ignored) {}
            });
        }
    }

    public void speak(String text) {
        if (text == null || text.isEmpty() || activityDestroyed) return;
        runOnUiThread(() -> {
            if (activityDestroyed || isFinishing() || isDestroyed()) return;
            try {
                if (ttsReady && tts != null) {
                    tts.speak(text, TextToSpeech.QUEUE_FLUSH, null, "rincast-ui");
                    return;
                }
                pendingSpeech = text;
                if (tts == null) {
                    tts = new TextToSpeech(getApplicationContext(), status -> {
                        if (activityDestroyed || isFinishing() || isDestroyed()) {
                            ttsReady = false;
                            pendingSpeech = null;
                            if (tts != null) {
                                try { tts.shutdown(); } catch (Throwable ignored) {}
                                tts = null;
                            }
                            return;
                        }
                        ttsReady = status == TextToSpeech.SUCCESS;
                        final String toSpeak = pendingSpeech;
                        pendingSpeech = null;
                        if (ttsReady && tts != null && toSpeak != null) {
                            try { tts.speak(toSpeak, TextToSpeech.QUEUE_FLUSH, null, "rincast-ui"); } catch (Throwable ignored) {}
                        }
                    });
                }
            } catch (Throwable ignored) {
                ttsReady = false;
            }
        });
    }

    private static boolean isLocalHost(String host) {
        if (host == null) return false;
        final String h = host.toLowerCase(java.util.Locale.ROOT);
        if (h.equals("localhost") || (h.length() > 6 && h.endsWith(".local")) || h.equals("[::1]") ||
            h.startsWith("[fe80:") || h.startsWith("[fd") || h.startsWith("[fc")) {
            return true;
        }
        final String[] p = h.split("\\.", -1);
        if (p.length != 4) return false;
        final int[] octets = new int[4];
        for (int i = 0; i < 4; i++) {
            if (!p[i].matches("\\d{1,3}")) return false;
            final int v = Integer.parseInt(p[i]);
            if (v < 0 || v > 255) return false;
            octets[i] = v;
        }
        final int a = octets[0], b = octets[1];
        return a == 10 || a == 127 || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168);
    }

    private static final int MAX_HTTP_RESPONSE_BYTES = 1024 * 1024;
    private static final int DEFAULT_HTTP_TIMEOUT_MS = 10000;
    private final java.util.Set<HttpURLConnection> mActiveHttp =
            java.util.Collections.synchronizedSet(new java.util.HashSet<>());
    private long mHttpCancelGen = 0L;
    private volatile boolean mHttpCancelled = false;

    public void cancelHttpRequests() {
        final HttpURLConnection[] snapshot;
        synchronized (mActiveHttp) {
            mHttpCancelGen++;
            mHttpCancelled = true;
            snapshot = mActiveHttp.toArray(new HttpURLConnection[0]);
            mActiveHttp.clear();
        }
        for (HttpURLConnection c : snapshot) {
            try {
                c.disconnect();
            } catch (Exception ignored) {}
        }
    }

    /**
     * Re-arms HTTP for a fresh Cloud::Start(). A cancel pulse is latched so a worker thread
     * that reaches httpRequest() after cancelHttpRequests() still bails out instead of
     * opening a new connection and blocking the join for up to the full timeout.
     */
    public void resetHttpCancel() {
        synchronized (mActiveHttp) {
            mHttpCancelGen++;
            mHttpCancelled = false;
        }
    }

    /**
     * Blocking HTTP(S) request, called from a native worker thread.
     * Returns "<status>\n<body>"; status 0 means a network error.
     */
    public String httpRequest(String method, String url, String body, String bearer, int timeoutMs) {
        HttpURLConnection conn = null;
        int status = 0;
        try {
            if (method == null || method.isEmpty() || url == null || url.isEmpty()) {
                throw new java.io.IOException("Invalid HTTP method or URL");
            }
            // Sign-in tokens never travel unencrypted over the internet. Plain http is only
            // for a self-hosted server on the same network.
            final URL parsed = new URL(url);
            final String scheme = parsed.getProtocol();
            if (!"http".equalsIgnoreCase(scheme) && !"https".equalsIgnoreCase(scheme)) {
                throw new java.io.IOException("Unsupported URL scheme: " + scheme);
            }
            if ("http".equalsIgnoreCase(scheme) && !isLocalHost(parsed.getHost())) {
                throw new java.io.IOException("This server needs an https:// address.");
            }
            final int effectiveTimeout = timeoutMs > 0 ? timeoutMs : DEFAULT_HTTP_TIMEOUT_MS;
            final long startCancelGen;
            final boolean cancelledBefore;
            synchronized (mActiveHttp) {
                startCancelGen = mHttpCancelGen;
                cancelledBefore = mHttpCancelled;
            }
            if (cancelledBefore) {
                return "0\nIOException: cancelled";
            }
            conn = (HttpURLConnection) parsed.openConnection();
            final boolean cancelledNow;
            synchronized (mActiveHttp) {
                if (mHttpCancelled || mHttpCancelGen != startCancelGen) {
                    cancelledNow = true;
                } else {
                    mActiveHttp.add(conn);
                    cancelledNow = false;
                }
            }
            if (cancelledNow) {
                return "0\nIOException: cancelled";
            }
            conn.setInstanceFollowRedirects(false);
            conn.setRequestMethod(method);
            conn.setConnectTimeout(effectiveTimeout);
            conn.setReadTimeout(effectiveTimeout);
            conn.setRequestProperty("Accept", "application/json");
            conn.setRequestProperty("User-Agent", "RinCast-Headset/1.0");
            if (bearer != null && !bearer.isEmpty()) {
                conn.setRequestProperty("Authorization", "Bearer " + bearer);
            }
            if (body != null && !body.isEmpty()) {
                conn.setDoOutput(true);
                conn.setRequestProperty("Content-Type", "application/json");
                byte[] bytes = body.getBytes(StandardCharsets.UTF_8);
                conn.setFixedLengthStreamingMode(bytes.length);
                try (OutputStream os = conn.getOutputStream()) {
                    os.write(bytes);
                }
            }
            status = conn.getResponseCode();
            if (status <= 0) {
                throw new java.io.IOException("Invalid HTTP response code: " + status);
            }
            long contentLength = conn.getContentLengthLong();
            if (contentLength > MAX_HTTP_RESPONSE_BYTES) {
                throw new java.io.IOException("Response body exceeds " + MAX_HTTP_RESPONSE_BYTES + " bytes");
            }
            InputStream is = status >= 400 ? conn.getErrorStream() : conn.getInputStream();
            String text = "";
            if (is != null) {
                try (InputStream in = is) {
                    ByteArrayOutputStream out = new ByteArrayOutputStream();
                    byte[] buf = new byte[8192];
                    int total = 0;
                    int n;
                    while ((n = in.read(buf)) > 0) {
                        total += n;
                        if (total > MAX_HTTP_RESPONSE_BYTES) {
                            throw new java.io.IOException("Response body exceeds " + MAX_HTTP_RESPONSE_BYTES + " bytes");
                        }
                        out.write(buf, 0, n);
                    }
                    text = out.toString("UTF-8");
                }
            }
            return status + "\n" + text;
        } catch (Exception e) {
            // Preserve HTTP error statuses (>= 400) so e.g. an oversized 401 error body
            // still triggers token refresh, while preventing a mid-stream IOException on
            // a 200 OK response from masquerading as HTTP 200.
            return (status >= 400 ? status : 0) + "\n" + e.getClass().getSimpleName() + ": " + e.getMessage();
        } finally {
            if (conn != null) {
                mActiveHttp.remove(conn);
                conn.disconnect();
            }
        }
    }

    /** Opens the update release page in the headset browser. Called from native UI code. */
    public void openUrl(String url) {
        if (url == null || !url.startsWith("https://")) return;
        runOnUiThread(() -> {
            try {
                android.content.Intent intent = new android.content.Intent(android.content.Intent.ACTION_VIEW);
                intent.setData(android.net.Uri.parse(url));
                startActivity(intent);
            } catch (Exception e) {
                android.util.Log.w("RinCast", "Cannot open update page", e);
            }
        });
    }
}

