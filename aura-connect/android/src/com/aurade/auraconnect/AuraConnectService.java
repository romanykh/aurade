package com.aurade.auraconnect;

import android.Manifest;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothClass;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothSocket;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.graphics.ImageFormat;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.graphics.YuvImage;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.media.Image;
import android.media.ImageReader;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.media.projection.MediaProjection;
import android.media.projection.MediaProjectionManager;
import android.net.wifi.WifiManager;
import android.os.BatteryManager;
import android.os.Build;
import android.os.Environment;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.provider.Settings;
import android.util.Base64;
import android.util.DisplayMetrics;
import android.util.Range;
import android.view.Gravity;
import android.view.Surface;
import android.view.View;
import android.view.WindowManager;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.BufferedReader;
import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.InputStreamReader;
import java.io.OutputStream;
import java.net.DatagramPacket;
import java.net.DatagramSocket;
import java.net.HttpURLConnection;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.net.URL;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;
import java.util.UUID;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;

public class AuraConnectService extends Service {

    public static final int UDP_PORT = 54717;
    public static final int TCP_PORT = 54718;
    public static final int HTTP_PORT = 54719;

    // Must match BT_SERVICE_UUID in aura_connect_daemon.py
    public static final UUID BT_SERVICE_UUID = UUID.fromString("6f3b2d1e-7a9c-4c58-9d3e-a07a0c2f5b11");
    public static final String TRANSPORT_WIFI = "wifi";
    public static final String TRANSPORT_BLUETOOTH = "bluetooth";
    public static final String TRANSPORT_USB = "usb";

    private static final String CHANNEL_BG = "aura_connect_bg_min";
    private static final String CHANNEL_ALERTS = "aura_connect_alerts";
    private static final String CHANNEL_TRANSFERS = "aura_connect_transfers";
    private static final int NOTIF_ID_FG = 101;
    private final java.util.concurrent.atomic.AtomicInteger nextTransferNotifId =
            new java.util.concurrent.atomic.AtomicInteger(200);

    private static AuraConnectService instance;

    public interface ServiceListener {
        void onConnectionChanged(boolean connected, String serverName, String serverIp);
        void onCommandsUpdated(List<JSONObject> commands);
        void onCommandResult(String name, int exitCode, String output);
        void onFileReceived(String filename, String savedPath);
        void onCameraStateChanged(boolean streaming, boolean frontLens, boolean torch);
        void onScreenShareStateChanged(boolean sharing);
    }

    private volatile ServiceListener listener;
    private SharedPreferences prefs;
    private ClipboardManager clipboardManager;
    private ClipboardManager.OnPrimaryClipChangedListener clipListener;
    private volatile String lastSyncedClipboard = "";
    private volatile Process clipLogcatProc;
    private volatile long lastBgClipTriggerMs = 0;
    private volatile boolean bgClipOverlayActive = false;
    public String deviceId;
    public String deviceName;
    public volatile String serverIp = "192.168.0.103";
    public volatile String serverName = "AuraDE PC";
    public volatile boolean isConnected = false;
    public volatile String transport = TRANSPORT_WIFI;
    public volatile boolean bluetoothEnabled = true;
    public volatile String bluetoothTargetAddress = "";

    private Socket tcpSocket;
    private BluetoothSocket btSocket;
    private OutputStream tcpOut;
    private volatile long lastBtAttemptMs = 0;
    private volatile boolean btCamBusy = false;

    private static class DownloadTarget {
        OutputStream out;
        android.net.Uri mediaUri;
        File legacyFile;
        String displayName;
        String savedPath;
    }

    private DownloadTarget btRxTarget = null;
    private java.util.zip.Inflater btRxInflater = null;
    private long btRxTotalSize = 0;
    private long btRxBytes = 0;
    private long btRxStartMs = 0;
    private long btRxLastNotifMs = 0;
    private int btRxNotifId = 0;
    private volatile boolean btRxActive = false;
    private DatagramSocket udpSocket;
    private volatile boolean serviceRunning = false;
    private final ExecutorService netPool = Executors.newCachedThreadPool();
    private final Handler mainHandler = new Handler(Looper.getMainLooper());

    private volatile String cachedServerIp = "";
    private volatile InetAddress cachedServerAddr = null;
    private final Object moveLock = new Object();
    private final Object btWriteLock = new Object();
    private float pendingDx = 0f;
    private float pendingDy = 0f;
    private boolean movePending = false;
    private Thread mouseSenderThread;

    private PowerManager.WakeLock wakeLock;
    private WifiManager.WifiLock wifiLock;

    public final List<JSONObject> remoteCommands = new ArrayList<>();
    public final List<String> receivedFilesLog = new ArrayList<>();

    // Background-capable Camera2 engine (works with or without Activity preview Surface!)
    private HandlerThread camThread;
    private Handler camHandler;
    private CameraDevice cameraDevice;
    private CameraCaptureSession captureSession;
    private CaptureRequest.Builder previewBuilder;
    private ImageReader imageReader;
    private Surface previewSurface;
    private MediaCodec h264Encoder;
    private Surface h264InputSurface;
    private Thread h264DrainThread;
    private volatile boolean h264Running = false;
    public volatile boolean isCameraStreaming = false;
    public volatile boolean useFrontCamera = false;
    public volatile boolean torchEnabled = false;
    private volatile long lastFrameSentMs = 0;

    // Phone Screen Sharing (MediaProjection + Hardware H.264)
    private MediaProjection mediaProjection;
    private VirtualDisplay virtualDisplay;
    private MediaCodec screenEncoder;
    private Surface screenInputSurface;
    private Thread screenDrainThread;
    private volatile boolean screenRunning = false;
    public volatile boolean isScreenSharing = false;

    public static AuraConnectService getInstance() {
        return instance;
    }

    public void setListener(ServiceListener l) {
        this.listener = l;
        if (l != null) {
            l.onConnectionChanged(isConnected, serverName, endpointLabel());
            l.onCommandsUpdated(new ArrayList<>(remoteCommands));
            l.onCameraStateChanged(isCameraStreaming, useFrontCamera, torchEnabled);
            l.onScreenShareStateChanged(isScreenSharing);
        }
    }

    @Override
    public void onCreate() {
        super.onCreate();
        instance = this;
        serviceRunning = true;

        prefs = getSharedPreferences("aura_connect_prefs", MODE_PRIVATE);
        deviceId = prefs.getString("device_id", null);
        if (deviceId == null) {
            deviceId = "android-" + UUID.randomUUID().toString().substring(0, 8);
            prefs.edit().putString("device_id", deviceId).apply();
        }
        deviceName = Build.MANUFACTURER + " " + Build.MODEL;
        serverIp = prefs.getString("last_server_ip", "192.168.0.103");
        bluetoothEnabled = prefs.getBoolean("bluetooth_enabled", true);
        bluetoothTargetAddress = prefs.getString("bluetooth_address", "");

        loadDefaultCommands();
        createNotificationChannels();
        promoteToForeground("Listening for AuraDE PC (" + serverIp + ")…");
        acquireLocks();
        initClipboardSync();
        startNetworkThreads();
        startMouseSenderThread();
    }

    private void initClipboardSync() {
        try {
            clipboardManager = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
            if (clipboardManager != null) {
                clipListener = () -> syncLocalClipboardToPc(false);
                clipboardManager.addPrimaryClipChangedListener(clipListener);
            }
        } catch (Exception ignored) {}
        startBgClipboardLogcatThread();
    }

    private void startBgClipboardLogcatThread() {
        Thread t = new Thread(() -> {
            while (serviceRunning) {
                if (checkSelfPermission(Manifest.permission.READ_LOGS) != PackageManager.PERMISSION_GRANTED) {
                    try { Thread.sleep(10000); } catch (InterruptedException ignored) { break; }
                    continue;
                }
                Process proc = null;
                try {
                    proc = Runtime.getRuntime().exec(new String[]{
                            "logcat", "-v", "brief", "-T", "1", "ClipboardService:W", "*:S"
                    });
                    clipLogcatProc = proc;
                    try (BufferedReader br = new BufferedReader(
                            new InputStreamReader(proc.getInputStream(), StandardCharsets.UTF_8))) {
                        String pkg = getPackageName();
                        String line;
                        while (serviceRunning && (line = br.readLine()) != null) {
                            if (line.contains("Denying clipboard access") && line.contains(pkg)) {
                                long now = System.currentTimeMillis();
                                if (isConnected && (now - lastBgClipTriggerMs) > 450) {
                                    lastBgClipTriggerMs = now;
                                    mainHandler.post(this::readClipboardViaOverlay);
                                }
                            }
                        }
                    }
                } catch (Exception ignored) {
                } finally {
                    if (proc != null) {
                        try { proc.destroy(); } catch (Exception ignored) {}
                    }
                    clipLogcatProc = null;
                }
                if (serviceRunning) {
                    try { Thread.sleep(3000); } catch (InterruptedException ignored) { break; }
                }
            }
        }, "AuraClipLogcat");
        t.setDaemon(true);
        t.start();
    }

    private void removeClipOverlay(WindowManager wm, View v) {
        try {
            if (wm != null && v != null && v.isAttachedToWindow()) {
                wm.removeView(v);
            }
        } catch (Exception ignored) {}
        bgClipOverlayActive = false;
    }

    private void readClipboardViaOverlay() {
        if (bgClipOverlayActive || !isConnected || !serviceRunning) return;
        if (!Settings.canDrawOverlays(this)) return;
        WindowManager wm = (WindowManager) getSystemService(Context.WINDOW_SERVICE);
        if (wm == null) return;
        bgClipOverlayActive = true;
        final boolean[] done = {false};
        final View[] viewRef = new View[1];
        View overlay = new View(this) {
            @Override
            public void onWindowFocusChanged(boolean hasWindowFocus) {
                super.onWindowFocusChanged(hasWindowFocus);
                if (hasWindowFocus && !done[0]) {
                    done[0] = true;
                    syncLocalClipboardToPc(false);
                    mainHandler.post(() -> removeClipOverlay(wm, viewRef[0]));
                }
            }
        };
        viewRef[0] = overlay;
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                1, 1,
                WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY,
                WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL
                        | WindowManager.LayoutParams.FLAG_WATCH_OUTSIDE_TOUCH,
                PixelFormat.TRANSLUCENT);
        lp.gravity = Gravity.TOP | Gravity.START;
        lp.x = 0;
        lp.y = 0;
        lp.alpha = 0f;
        try {
            wm.addView(overlay, lp);
            mainHandler.postDelayed(() -> {
                if (!done[0]) {
                    done[0] = true;
                    syncLocalClipboardToPc(false);
                }
                removeClipOverlay(wm, overlay);
            }, 300);
        } catch (Exception e) {
            bgClipOverlayActive = false;
        }
    }

    public boolean syncLocalClipboardToPc(boolean force) {
        if (!isConnected || clipboardManager == null) return false;
        try {
            if (!clipboardManager.hasPrimaryClip()) return false;
            ClipData clip = clipboardManager.getPrimaryClip();
            if (clip == null || clip.getItemCount() == 0) return false;
            CharSequence cs = clip.getItemAt(0).coerceToText(this);
            if (cs == null) return false;
            String txt = cs.toString();
            if (txt.isEmpty()) return false;
            if (!force && txt.equals(lastSyncedClipboard)) return false;
            lastSyncedClipboard = txt;
            JSONObject pkt = new JSONObject();
            pkt.put("type", "clipboard");
            pkt.put("text", txt);
            sendTcpJson(pkt.toString());
            return true;
        } catch (Exception ignored) {
            return false;
        }
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        promoteToForeground(isConnected
                ? ("Connected to " + serverName + " (" + endpointLabel() + ")")
                : ("Searching for AuraDE PC (" + serverIp + ")…"));
        return START_STICKY;
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    @Override
    public void onTaskRemoved(Intent rootIntent) {
        super.onTaskRemoved(rootIntent);
    }

    private void acquireLocks() {
        try {
            PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
            if (pm != null) {
                wakeLock = pm.newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "AuraConnect::BgWakeLock");
                wakeLock.setReferenceCounted(false);
                wakeLock.acquire();
            }
        } catch (Exception ignored) {}

        try {
            WifiManager wm = (WifiManager) getApplicationContext().getSystemService(Context.WIFI_SERVICE);
            if (wm != null) {
                int mode = WifiManager.WIFI_MODE_FULL_HIGH_PERF;
                wifiLock = wm.createWifiLock(mode, "AuraConnect::BgWifiLock");
                wifiLock.setReferenceCounted(false);
                wifiLock.acquire();
            }
        } catch (Exception ignored) {}
    }

    private void createNotificationChannels() {
        NotificationManager nm = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
        if (nm == null) return;

        try { nm.deleteNotificationChannel("aura_connect_bg"); } catch (Exception ignored) {}

        NotificationChannel bgChan = new NotificationChannel(
                CHANNEL_BG, "Aura Connect Background", NotificationManager.IMPORTANCE_MIN);
        bgChan.setDescription("Silent background link to AuraDE PC (safe to hide in Android settings)");
        bgChan.setShowBadge(false);
        bgChan.setLockscreenVisibility(Notification.VISIBILITY_SECRET);
        bgChan.setSound(null, null);
        bgChan.enableLights(false);
        bgChan.enableVibration(false);
        nm.createNotificationChannel(bgChan);

        NotificationChannel alertChan = new NotificationChannel(
                CHANNEL_ALERTS, "AirDrop & Continuity Alerts", NotificationManager.IMPORTANCE_HIGH);
        alertChan.setDescription("Notifications for incoming AirDrop files and pings");
        nm.createNotificationChannel(alertChan);

        NotificationChannel xferChan = new NotificationChannel(
                CHANNEL_TRANSFERS, "File Transfers", NotificationManager.IMPORTANCE_LOW);
        xferChan.setDescription("Live progress for AirDrop file transfers");
        xferChan.setShowBadge(false);
        xferChan.setSound(null, null);
        xferChan.enableLights(false);
        xferChan.enableVibration(false);
        nm.createNotificationChannel(xferChan);
    }

    public void promoteToForeground(String statusText) {
        try {
            Intent openIntent = new Intent(this, MainActivity.class);
            openIntent.setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP);
            int piFlags = PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE;
            PendingIntent pi = PendingIntent.getActivity(this, 0, openIntent, piFlags);

            String title = isScreenSharing ? "Aura Connect • Screen Sharing"
                    : (isCameraStreaming ? "Aura Connect • Camera Streaming" : "Aura Connect Active");
            Notification notif = new Notification.Builder(this, CHANNEL_BG)
                    .setContentTitle(title)
                    .setContentText(statusText)
                    .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
                    .setContentIntent(pi)
                    .setCategory(Notification.CATEGORY_SERVICE)
                    .setVisibility(Notification.VISIBILITY_SECRET)
                    .setShowWhen(false)
                    .setOngoing(true)
                    .build();

            if (Build.VERSION.SDK_INT >= 34) {
                int fgType = ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC;
                if (isCameraStreaming && checkSelfPermission(Manifest.permission.CAMERA) == PackageManager.PERMISSION_GRANTED) {
                    fgType |= ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA;
                }
                if (isScreenSharing) {
                    fgType |= ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PROJECTION;
                }
                startForeground(NOTIF_ID_FG, notif, fgType);
            } else {
                startForeground(NOTIF_ID_FG, notif);
            }
        } catch (Exception ignored) {}
    }

    private void postAlertNotification(String title, String body) {
        try {
            NotificationManager nm = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
            if (nm == null) return;
            Intent openIntent = new Intent(this, MainActivity.class);
            PendingIntent pi = PendingIntent.getActivity(
                    this, 1, openIntent, PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);

            Notification n = new Notification.Builder(this, CHANNEL_ALERTS)
                    .setContentTitle(title)
                    .setContentText(body)
                    .setSmallIcon(android.R.drawable.stat_sys_download_done)
                    .setContentIntent(pi)
                    .setAutoCancel(true)
                    .build();
            nm.notify((int) (System.currentTimeMillis() & 0x7FFFFFFF), n);
        } catch (Exception ignored) {}
    }

    public int allocTransferNotifId() {
        return nextTransferNotifId.getAndIncrement();
    }

    public static String formatTransferSize(long bytes) {
        if (bytes >= 1024L * 1024L * 1024L) {
            return String.format(java.util.Locale.US, "%.2f GB", bytes / (1024.0 * 1024.0 * 1024.0));
        } else if (bytes >= 1024L * 1024L) {
            return String.format(java.util.Locale.US, "%.1f MB", bytes / (1024.0 * 1024.0));
        } else if (bytes >= 1024L) {
            return (bytes / 1024L) + " KB";
        }
        return bytes + " B";
    }

    public void showTransferProgress(int notifId, boolean isUpload, String filename,
                                     long doneBytes, long totalBytes, String viaLabel) {
        showTransferProgress(notifId, isUpload, filename, doneBytes, totalBytes, viaLabel, 0L);
    }

    public void showTransferProgress(int notifId, boolean isUpload, String filename,
                                     long doneBytes, long totalBytes, String viaLabel, long startMs) {
        try {
            NotificationManager nm = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
            if (nm == null) return;
            Intent openIntent = new Intent(this, MainActivity.class);
            openIntent.setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP);
            PendingIntent pi = PendingIntent.getActivity(
                    this, notifId, openIntent, PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);

            boolean indet = totalBytes <= 0;
            int pct = indet ? 0 : (int) Math.min(100, (doneBytes * 100L) / totalBytes);
            String speedStr = "";
            if (startMs > 0 && doneBytes > 0) {
                long elapsedMs = Math.max(100L, System.currentTimeMillis() - startMs);
                long bps = (doneBytes * 1000L) / elapsedMs;
                speedStr = " • " + formatTransferSize(bps) + "/s";
            }
            String title = (isUpload ? "Sending to " : "Receiving from ") + serverName
                    + (viaLabel != null && !viaLabel.isEmpty() ? " (" + viaLabel + ")" : "");
            String body = indet
                    ? (filename + " • " + formatTransferSize(doneBytes) + speedStr)
                    : (filename + " • " + pct + "%" + speedStr + " (" + formatTransferSize(doneBytes) + " / " + formatTransferSize(totalBytes) + ")");

            Notification n = new Notification.Builder(this, CHANNEL_TRANSFERS)
                    .setContentTitle(title)
                    .setContentText(body)
                    .setSmallIcon(isUpload ? android.R.drawable.stat_sys_upload : android.R.drawable.stat_sys_download)
                    .setContentIntent(pi)
                    .setOngoing(true)
                    .setOnlyAlertOnce(true)
                    .setProgress(100, pct, indet)
                    .build();
            nm.notify(notifId, n);
        } catch (Exception ignored) {}
    }

    public void finishTransferNotification(int notifId, boolean isUpload, boolean success,
                                           String filename, long totalBytes, String detail) {
        try {
            NotificationManager nm = (NotificationManager) getSystemService(Context.NOTIFICATION_SERVICE);
            if (nm == null) return;
            nm.cancel(notifId);

            Intent openIntent = new Intent(this, MainActivity.class);
            openIntent.setFlags(Intent.FLAG_ACTIVITY_SINGLE_TOP | Intent.FLAG_ACTIVITY_CLEAR_TOP);
            PendingIntent pi = PendingIntent.getActivity(
                    this, notifId, openIntent, PendingIntent.FLAG_UPDATE_CURRENT | PendingIntent.FLAG_IMMUTABLE);

            String title;
            String body;
            int icon;
            if (success) {
                title = isUpload ? "AirDrop Sent" : "AirDrop Received";
                String sz = totalBytes > 0 ? " (" + formatTransferSize(totalBytes) + ")" : "";
                body = isUpload
                        ? ("Sent '" + filename + "'" + sz + " to " + serverName)
                        : ("Saved '" + filename + "'" + sz + " to Downloads/AuraConnect");
                icon = isUpload ? android.R.drawable.stat_sys_upload_done : android.R.drawable.stat_sys_download_done;
            } else {
                title = isUpload ? "AirDrop Send Failed" : "AirDrop Receive Failed";
                body = filename + (detail != null && !detail.isEmpty() ? " • " + detail : "");
                icon = android.R.drawable.stat_notify_error;
            }

            Notification n = new Notification.Builder(this, CHANNEL_ALERTS)
                    .setContentTitle(title)
                    .setContentText(body)
                    .setSmallIcon(icon)
                    .setContentIntent(pi)
                    .setAutoCancel(true)
                    .build();
            nm.notify((int) (System.currentTimeMillis() & 0x7FFFFFFF), n);
        } catch (Exception ignored) {}
    }

    private DownloadTarget openDownloadTarget(String rawFilename) throws Exception {
        String name = (rawFilename == null || rawFilename.trim().isEmpty()) ? "received_file" : rawFilename.trim();
        int slash = Math.max(name.lastIndexOf('/'), name.lastIndexOf('\\'));
        if (slash >= 0 && slash + 1 < name.length()) name = name.substring(slash + 1);
        if (name.isEmpty()) name = "received_file";

        DownloadTarget t = new DownloadTarget();
        t.displayName = name;

        if (Build.VERSION.SDK_INT >= 29) {
            android.content.ContentValues values = new android.content.ContentValues();
            values.put(android.provider.MediaStore.Downloads.DISPLAY_NAME, name);
            values.put(android.provider.MediaStore.Downloads.RELATIVE_PATH, Environment.DIRECTORY_DOWNLOADS + "/AuraConnect");
            values.put(android.provider.MediaStore.Downloads.IS_PENDING, 1);
            android.net.Uri uri = getContentResolver().insert(
                    android.provider.MediaStore.Downloads.EXTERNAL_CONTENT_URI, values);
            if (uri == null) throw new Exception("MediaStore insert failed");
            OutputStream os = getContentResolver().openOutputStream(uri, "w");
            if (os == null) {
                try { getContentResolver().delete(uri, null, null); } catch (Exception ignored) {}
                throw new Exception("Cannot open download stream");
            }
            t.mediaUri = uri;
            t.out = new java.io.BufferedOutputStream(os, 65536);
            t.savedPath = "Downloads/AuraConnect/" + name;
            return t;
        } else {
            File dlDir = new File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_DOWNLOADS), "AuraConnect");
            if (!dlDir.exists()) dlDir.mkdirs();
            File outFile = new File(dlDir, name);
            if (outFile.exists()) {
                outFile = new File(dlDir, System.currentTimeMillis() + "_" + name);
            }
            t.legacyFile = outFile;
            t.displayName = outFile.getName();
            t.out = new java.io.BufferedOutputStream(new FileOutputStream(outFile), 65536);
            t.savedPath = outFile.getAbsolutePath();
            return t;
        }
    }

    private void finishDownloadTarget(DownloadTarget t, boolean ok) {
        if (t == null) return;
        try {
            if (t.out != null) {
                if (ok) t.out.flush();
                t.out.close();
                t.out = null;
            }
        } catch (Exception ignored) {}
        if (Build.VERSION.SDK_INT >= 29 && t.mediaUri != null) {
            try {
                if (ok) {
                    android.content.ContentValues cv = new android.content.ContentValues();
                    cv.put(android.provider.MediaStore.Downloads.IS_PENDING, 0);
                    getContentResolver().update(t.mediaUri, cv, null, null);
                } else {
                    getContentResolver().delete(t.mediaUri, null, null);
                }
            } catch (Exception ignored) {}
        } else if (!ok && t.legacyFile != null) {
            try { t.legacyFile.delete(); } catch (Exception ignored) {}
        }
    }

    public void hapticTick() {
        try {
            Vibrator vib = (Vibrator) getSystemService(Context.VIBRATOR_SERVICE);
            if (vib != null && vib.hasVibrator()) {
                vib.vibrate(VibrationEffect.createOneShot(18, VibrationEffect.DEFAULT_AMPLITUDE));
            }
        } catch (Exception ignored) {}
    }

    private void loadDefaultCommands() {
        try {
            String[][] defaults = {
                {"lock_screen", "Lock Screen", "Lock AuraDE session"},
                {"play_pause", "Play / Pause Media", "Toggle media playback"},
                {"vol_up", "Volume Up (+10%)", "Increase system audio"},
                {"vol_down", "Volume Down (-10%)", "Decrease system audio"},
                {"mute_audio", "Mute / Unmute", "Toggle audio mute"},
                {"brightness_up", "Brightness Up", "Increase display backlight"},
                {"brightness_down", "Brightness Down", "Decrease display backlight"},
                {"screenshot", "Take Screenshot", "Capture desktop to ~/Pictures"},
                {"open_terminal", "Open Terminal", "Launch terminal on desktop"},
                {"ping_pc", "Find My PC", "Show alert & sound on PC"}
            };
            remoteCommands.clear();
            for (String[] d : defaults) {
                JSONObject o = new JSONObject();
                o.put("id", d[0]);
                o.put("name", d[1]);
                o.put("subtitle", d[2]);
                remoteCommands.add(o);
            }
        } catch (Exception ignored) {}
    }

    // -----------------------------------------------------------------------
    // Network Engine (Runs 24/7 in Background Service)
    // -----------------------------------------------------------------------

    public int getBatteryLevel() {
        try {
            BatteryManager bm = (BatteryManager) getSystemService(BATTERY_SERVICE);
            if (bm != null) return bm.getIntProperty(BatteryManager.BATTERY_PROPERTY_CAPACITY);
        } catch (Exception ignored) {}
        return 100;
    }

    private void startNetworkThreads() {
        // UDP Listener
        netPool.execute(() -> {
            try {
                udpSocket = new DatagramSocket(null);
                udpSocket.setReuseAddress(true);
                udpSocket.setBroadcast(true);
                udpSocket.bind(new InetSocketAddress(UDP_PORT));

                sendUdpDiscover();

                byte[] buf = new byte[8192];
                while (serviceRunning) {
                    DatagramPacket pkt = new DatagramPacket(buf, buf.length);
                    udpSocket.receive(pkt);
                    String raw = new String(pkt.getData(), 0, pkt.getLength(), StandardCharsets.UTF_8);
                    JSONObject msg = new JSONObject(raw);
                    String type = msg.optString("type", "");
                    if ("identity".equals(type) && "desktop".equals(msg.optString("device_type"))) {
                        String discoveredIp = pkt.getAddress().getHostAddress();
                        String discoveredName = msg.optString("device_name", "AuraDE PC");
                        onPcDiscovered(discoveredIp, discoveredName);
                    }
                }
            } catch (Exception ignored) {}
        });

        // Persistent Reconnect & Heartbeat Loop
        netPool.execute(() -> {
            int tick = 0;
            while (serviceRunning) {
                try {
                    tick++;
                    boolean busy = isCameraStreaming || isScreenSharing || btFileTransferring || btRxActive;
                    if (!isConnected) {
                        // Priority 1: USB (ADB reverse) for ultra-low latency
                        connectUsbSync(false);
                        // Priority 2: Wi-Fi (UDP discovery + direct TCP)
                        if (!isConnected) {
                            sendUdpDiscover();
                            if (!serverIp.isEmpty()) {
                                connectTcpSync(false);
                            }
                        }
                        // Priority 3: Bluetooth fallback (retry at most every ~8 s)
                        if (!isConnected && bluetoothEnabled
                                && System.currentTimeMillis() - lastBtAttemptMs > 8000) {
                            connectBluetoothSync();
                        }
                    } else {
                        // Auto-upgrade from Bluetooth/Wi-Fi to USB when cable is plugged in
                        if (!TRANSPORT_USB.equals(transport) && !busy) {
                            connectUsbSync(true);
                        }
                        // Auto-upgrade from Bluetooth to Wi-Fi whenever PC is reachable on LAN
                        if (TRANSPORT_BLUETOOTH.equals(transport) && !busy && (tick % 2 == 0)) {
                            sendUdpDiscover();
                            if (!serverIp.isEmpty()) {
                                connectTcpSync(true);
                            }
                        }
                        if (!btFileTransferring && !btRxActive) {
                            JSONObject ping = new JSONObject();
                            ping.put("type", "ping");
                            ping.put("device_id", deviceId);
                            ping.put("device_name", deviceName);
                            ping.put("battery", getBatteryLevel());
                            sendTcpJson(ping.toString());
                            sendPhoneMediaState(false);
                        }
                    }
                    Thread.sleep(2500);
                } catch (Exception ignored) {}
            }
        });
    }

    private String lastMediaSig = "";
    private String lastMediaArtKey = "";

    private void sendPhoneMediaState(boolean force) {
        if (!isConnected || btFileTransferring || btRxActive) return;
        try {
            String[] outArt = new String[1];
            JSONObject media = AuraMediaListenerService.buildMediaJson(this, deviceName, lastMediaArtKey, outArt);
            String sig = media.optBoolean("active") + "|" + media.optBoolean("playing") + "|"
                    + media.optString("title") + "|" + media.optString("artist") + "|"
                    + (media.has("art_b64") ? "art" : "");
            if (force || !sig.equals(lastMediaSig) || media.optBoolean("playing")) {
                lastMediaSig = sig;
                if (outArt[0] != null) lastMediaArtKey = outArt[0];
                sendTcpJson(media.toString());
            }
        } catch (Exception ignored) {}
    }

    public void setTargetServerIp(String ip) {
        if (ip == null || ip.trim().isEmpty()) return;
        serverIp = ip.trim();
        cachedServerIp = "";
        cachedServerAddr = null;
        prefs.edit().putString("last_server_ip", serverIp).apply();
        disconnectTcp();
        netPool.execute(() -> connectTcpSync(false));
        sendUdpDiscover();
    }

    private void onPcDiscovered(String ip, String name) {
        if (name != null && !name.isEmpty()) serverName = name;
        if (ip != null && !ip.isEmpty() && !ip.equals(serverIp)) {
            serverIp = ip;
            cachedServerIp = "";
            cachedServerAddr = null;
            prefs.edit().putString("last_server_ip", ip).apply();
        }
        boolean busy = isCameraStreaming || isScreenSharing || btFileTransferring || btRxActive;
        if (!isConnected || (TRANSPORT_BLUETOOTH.equals(transport) && !busy)) {
            netPool.execute(() -> connectTcpSync(true));
        }
    }

    public void sendUdpDiscover() {
        netPool.execute(() -> {
            try {
                if (udpSocket == null) return;
                JSONObject d = new JSONObject();
                d.put("type", "discover");
                d.put("device_id", deviceId);
                d.put("device_name", deviceName);
                d.put("device_type", "phone");
                d.put("battery", getBatteryLevel());
                byte[] data = d.toString().getBytes(StandardCharsets.UTF_8);
                udpSocket.send(new DatagramPacket(data, data.length,
                        InetAddress.getByName("255.255.255.255"), UDP_PORT));
                if (!serverIp.isEmpty()) {
                    udpSocket.send(new DatagramPacket(data, data.length,
                            InetAddress.getByName(serverIp), UDP_PORT));
                }
            } catch (Exception ignored) {}
        });
    }

    private InetAddress getServerAddress() {
        String ip = serverIp;
        if (ip == null || ip.isEmpty()) return null;
        if (ip.equals(cachedServerIp) && cachedServerAddr != null) {
            return cachedServerAddr;
        }
        try {
            InetAddress addr = InetAddress.getByName(ip);
            cachedServerIp = ip;
            cachedServerAddr = addr;
            return addr;
        } catch (Exception e) {
            return null;
        }
    }

    private void sendBinaryMotion(byte type, float dx, float dy, byte[] pkt) {
        int qx = Math.max(-32768, Math.min(32767, Math.round(dx * 16f)));
        int qy = Math.max(-32768, Math.min(32767, Math.round(dy * 16f)));
        pkt[0] = type;
        pkt[1] = (byte) ((qx >> 8) & 0xFF);
        pkt[2] = (byte) (qx & 0xFF);
        pkt[3] = (byte) ((qy >> 8) & 0xFF);
        pkt[4] = (byte) (qy & 0xFF);

        if (isConnected && (TRANSPORT_BLUETOOTH.equals(transport) || TRANSPORT_USB.equals(transport))) {
            try {
                OutputStream out = tcpOut;
                if (out != null) {
                    synchronized (btWriteLock) {
                        if (tcpOut != null && isConnected) {
                            tcpOut.write(pkt, 0, 5);
                        }
                    }
                }
            } catch (Exception e) {
                isConnected = false;
                notifyConnectionState();
            }
        } else if (udpSocket != null) {
            try {
                InetAddress addr = getServerAddress();
                if (addr != null) {
                    udpSocket.send(new DatagramPacket(pkt, 5, addr, UDP_PORT));
                }
            } catch (Exception ignored) {}
        }
    }

    private void startMouseSenderThread() {
        if (mouseSenderThread != null) return;
        mouseSenderThread = new Thread(() -> {
            try {
                android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_URGENT_DISPLAY);
            } catch (Exception ignored) {}
            final byte[] pkt = new byte[5];
            while (serviceRunning) {
                float dx, dy;
                synchronized (moveLock) {
                    while (!movePending && serviceRunning) {
                        try {
                            moveLock.wait();
                        } catch (InterruptedException e) {
                            break;
                        }
                    }
                    if (!serviceRunning) break;
                    dx = pendingDx;
                    dy = pendingDy;
                    pendingDx = 0f;
                    pendingDy = 0f;
                    movePending = false;
                }
                if (dx == 0f && dy == 0f) continue;
                sendBinaryMotion((byte) 0x01, dx, dy, pkt);
            }
        }, "AuraMouseSender");
        mouseSenderThread.setPriority(Thread.MAX_PRIORITY);
        mouseSenderThread.start();
    }

    public void sendMouseMove(float dx, float dy) {
        synchronized (moveLock) {
            pendingDx += dx;
            pendingDy += dy;
            movePending = true;
            moveLock.notify();
        }
    }

    public void sendMouseScroll(float dx, float dy) {
        netPool.execute(() -> sendBinaryMotion((byte) 0x02, dx, dy, new byte[5]));
    }

    public void sendUdpPacket(String jsonStr) {
        if (isConnected && (TRANSPORT_BLUETOOTH.equals(transport) || TRANSPORT_USB.equals(transport))) {
            sendTcpJson(jsonStr);
            return;
        }
        if (serverIp.isEmpty() || udpSocket == null) return;
        netPool.execute(() -> {
            try {
                InetAddress addr = getServerAddress();
                if (addr == null) return;
                byte[] data = jsonStr.getBytes(StandardCharsets.UTF_8);
                udpSocket.send(new DatagramPacket(data, data.length, addr, UDP_PORT));
            } catch (Exception ignored) {}
        });
    }

    public void sendTcpJson(String jsonLine) {
        netPool.execute(() -> {
            try {
                if (tcpOut != null && isConnected) {
                    byte[] data = (jsonLine + "\n").getBytes(StandardCharsets.UTF_8);
                    synchronized (btWriteLock) {
                        if (tcpOut != null && isConnected) {
                            tcpOut.write(data);
                            tcpOut.flush();
                        }
                    }
                } else {
                    sendUdpPacket(jsonLine);
                }
            } catch (Exception e) {
                isConnected = false;
                notifyConnectionState();
            }
        });
    }

    private synchronized void disconnectTcp() {
        isConnected = false;
        try {
            if (tcpSocket != null) tcpSocket.close();
        } catch (Exception ignored) {}
        try {
            if (btSocket != null) btSocket.close();
        } catch (Exception ignored) {}
        tcpSocket = null;
        btSocket = null;
        tcpOut = null;
    }

    private synchronized boolean connectUsbSync(boolean upgradeIfConnected) {
        if (isConnected && !upgradeIfConnected) return false;
        if (isConnected && TRANSPORT_USB.equals(transport)) return true;
        Socket sock = null;
        try {
            sock = new Socket();
            sock.connect(new InetSocketAddress("127.0.0.1", TCP_PORT), 220);
            sock.setTcpNoDelay(true);
            sock.setKeepAlive(true);
            try { sock.setSendBufferSize(64 * 1024); } catch (Exception ignored) {}

            Socket oldTcp = tcpSocket;
            BluetoothSocket oldBt = btSocket;
            tcpSocket = sock;
            btSocket = null;
            tcpOut = sock.getOutputStream();
            transport = TRANSPORT_USB;
            isConnected = true;

            try { if (oldTcp != null) oldTcp.close(); } catch (Exception ignored) {}
            try { if (oldBt != null) oldBt.close(); } catch (Exception ignored) {}

            notifyConnectionState();

            JSONObject hello = new JSONObject();
            hello.put("type", "hello");
            hello.put("device_id", deviceId);
            hello.put("device_name", deviceName);
            hello.put("battery", getBatteryLevel());
            sendTcpJson(hello.toString());

            final Socket s = sock;
            new Thread(() -> readLoop(s), "AuraUsbReader").start();
            return true;
        } catch (Exception e) {
            try { if (sock != null) sock.close(); } catch (Exception ignored) {}
            return false;
        }
    }

    private synchronized boolean connectTcpSync(boolean upgradeFromBt) {
        if (serverIp.isEmpty()) return false;
        if (isConnected && !upgradeFromBt) return false;
        if (isConnected && (TRANSPORT_USB.equals(transport) || TRANSPORT_WIFI.equals(transport))) return true;
        Socket sock = null;
        try {
            sock = new Socket();
            sock.connect(new InetSocketAddress(serverIp, TCP_PORT), 800);
            sock.setTcpNoDelay(true);
            sock.setKeepAlive(true);
            try { sock.setSendBufferSize(64 * 1024); } catch (Exception ignored) {}

            Socket oldTcp = tcpSocket;
            BluetoothSocket oldBt = btSocket;
            tcpSocket = sock;
            btSocket = null;
            tcpOut = sock.getOutputStream();
            transport = TRANSPORT_WIFI;
            isConnected = true;

            try { if (oldTcp != null) oldTcp.close(); } catch (Exception ignored) {}
            try { if (oldBt != null) oldBt.close(); } catch (Exception ignored) {}

            notifyConnectionState();

            JSONObject hello = new JSONObject();
            hello.put("type", "hello");
            hello.put("device_id", deviceId);
            hello.put("device_name", deviceName);
            hello.put("battery", getBatteryLevel());
            sendTcpJson(hello.toString());

            final Socket s = sock;
            new Thread(() -> readLoop(s), "AuraTcpReader").start();
            return true;
        } catch (Exception e) {
            try { if (sock != null) sock.close(); } catch (Exception ignored) {}
            if (!isConnected) {
                notifyConnectionState();
            }
            return false;
        }
    }

    // -----------------------------------------------------------------------
    // Bluetooth (RFCOMM) transport — same newline-delimited JSON protocol as TCP
    // -----------------------------------------------------------------------

    public boolean hasBluetoothPermission() {
        if (Build.VERSION.SDK_INT >= 31) {
            return checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED;
        }
        return true;
    }

    private BluetoothAdapter getBluetoothAdapter() {
        try {
            BluetoothManager bm = (BluetoothManager) getSystemService(Context.BLUETOOTH_SERVICE);
            return bm != null ? bm.getAdapter() : null;
        } catch (Exception e) {
            return null;
        }
    }

    /** Paired devices, computers first. Empty if Bluetooth is off or permission is missing. */
    public List<BluetoothDevice> getBondedPcs() {
        List<BluetoothDevice> out = new ArrayList<>();
        try {
            BluetoothAdapter ad = getBluetoothAdapter();
            if (ad == null || !ad.isEnabled() || !hasBluetoothPermission()) return out;
            List<BluetoothDevice> computers = new ArrayList<>();
            List<BluetoothDevice> others = new ArrayList<>();
            for (BluetoothDevice d : ad.getBondedDevices()) {
                BluetoothClass bc = d.getBluetoothClass();
                if (bc != null && bc.getMajorDeviceClass() == BluetoothClass.Device.Major.COMPUTER) {
                    computers.add(d);
                } else {
                    others.add(d);
                }
            }
            out.addAll(computers);
            out.addAll(others);
        } catch (SecurityException ignored) {}
        return out;
    }

    public void setBluetoothEnabled(boolean enabled) {
        bluetoothEnabled = enabled;
        prefs.edit().putBoolean("bluetooth_enabled", enabled).apply();
        if (!enabled && TRANSPORT_BLUETOOTH.equals(transport)) disconnectTcp();
    }

    /** Pin a specific paired PC (address "AA:BB:..") and connect to it right away over Bluetooth. */
    public void connectBluetoothTo(String address, String name) {
        bluetoothEnabled = true;
        bluetoothTargetAddress = address == null ? "" : address;
        prefs.edit().putBoolean("bluetooth_enabled", true)
                .putString("bluetooth_address", bluetoothTargetAddress).apply();
        if (name != null && !name.isEmpty()) serverName = name;
        disconnectTcp();
        lastBtAttemptMs = 0;
        netPool.execute(this::connectBluetoothSync);
    }

    private final Object btConnectLock = new Object();

    private void connectBluetoothSync() {
        synchronized (btConnectLock) {
            connectBluetoothLocked();
        }
    }

    private void connectBluetoothLocked() {
        if (isConnected || !bluetoothEnabled || !hasBluetoothPermission()) return;
        lastBtAttemptMs = System.currentTimeMillis();
        BluetoothAdapter ad = getBluetoothAdapter();
        if (ad == null || !ad.isEnabled()) return;

        List<BluetoothDevice> candidates = new ArrayList<>();
        try {
            List<BluetoothDevice> bonded = getBondedPcs();
            if (!bluetoothTargetAddress.isEmpty()) {
                for (BluetoothDevice d : bonded) {
                    if (bluetoothTargetAddress.equalsIgnoreCase(d.getAddress())) candidates.add(d);
                }
            } else {
                candidates.addAll(bonded);
            }
        } catch (SecurityException e) {
            return;
        }

        android.util.Log.i("AuraConnect", "connectBluetoothLocked: candidates=" + candidates.size()
                + " target=" + bluetoothTargetAddress);
        for (BluetoothDevice dev : candidates) {
            for (int mode = 0; mode < 3; mode++) {
                BluetoothSocket sock = null;
                try {
                    try { ad.cancelDiscovery(); } catch (SecurityException ignored) {}
                    if (mode == 0) {
                        sock = dev.createRfcommSocketToServiceRecord(BT_SERVICE_UUID);
                    } else if (mode == 1) {
                        sock = dev.createInsecureRfcommSocketToServiceRecord(BT_SERVICE_UUID);
                    } else {
                        sock = (BluetoothSocket) dev.getClass()
                                .getMethod("createRfcommSocket", int.class)
                                .invoke(dev, 22);
                    }
                    android.util.Log.i("AuraConnect", "BT connecting mode=" + mode
                            + " dev=" + dev.getAddress() + " name=" + dev.getName());
                    sock.connect();
                    android.util.Log.i("AuraConnect", "BT sock.connect() succeeded! mode=" + mode);

                    synchronized (this) {
                        if (isConnected) {
                            sock.close();
                            return;
                        }
                        btSocket = sock;
                        tcpOut = sock.getOutputStream();
                        transport = TRANSPORT_BLUETOOTH;
                    }
                    String devName = dev.getName();
                    if (devName != null && !devName.isEmpty()) serverName = devName;
                    bluetoothTargetAddress = dev.getAddress();
                    prefs.edit().putString("bluetooth_address", bluetoothTargetAddress).apply();
                    isConnected = true;
                    notifyConnectionState();

                    JSONObject hello = new JSONObject();
                    hello.put("type", "hello");
                    hello.put("device_id", deviceId);
                    hello.put("device_name", deviceName);
                    hello.put("battery", getBatteryLevel());
                    sendTcpJson(hello.toString());

                    final BluetoothSocket s = sock;
                    new Thread(() -> readLoop(s), "AuraBtReader").start();
                    return;
                } catch (Exception e) {
                    android.util.Log.e("AuraConnect", "BT failed mode=" + mode
                            + " dev=" + dev.getAddress() + ": " + e.getClass().getSimpleName()
                            + ": " + e.getMessage(), e);
                    try { if (sock != null) sock.close(); } catch (Exception ignored) {}
                }
            }
        }
    }

    public String getHttpHost() {
        return TRANSPORT_USB.equals(transport) ? "127.0.0.1" : serverIp;
    }

    private String endpointLabel() {
        if (TRANSPORT_USB.equals(transport)) return "USB";
        if (TRANSPORT_BLUETOOTH.equals(transport)) return "Bluetooth";
        return serverIp;
    }

    private void notifyConnectionState() {
        promoteToForeground(isConnected
                ? ("Connected to " + serverName + " (" + endpointLabel() + ")")
                : ("Searching for AuraDE PC (" + serverIp + ")…"));
        ServiceListener l = listener;
        if (l != null) {
            final String label = endpointLabel();
            mainHandler.post(() -> l.onConnectionChanged(isConnected, serverName, label));
        }
    }

    private void readLoop(java.io.Closeable sockHandle) {
        InputStream in;
        try {
            if (sockHandle instanceof BluetoothSocket) {
                in = ((BluetoothSocket) sockHandle).getInputStream();
            } else {
                in = ((Socket) sockHandle).getInputStream();
            }
        } catch (Exception e) {
            isConnected = false;
            notifyConnectionState();
            return;
        }
        readStream(in, sockHandle);
    }

    private static boolean readFully(InputStream in, byte[] buf, int off, int len) throws java.io.IOException {
        int got = 0;
        while (got < len) {
            int r = in.read(buf, off + got, len - got);
            if (r < 0) return false;
            got += r;
        }
        return true;
    }

    private void readStream(InputStream in, java.io.Closeable sockHandle) {
        try {
            android.os.Process.setThreadPriority(android.os.Process.THREAD_PRIORITY_MORE_FAVORABLE);
        } catch (Exception ignored) {}
        try (java.io.BufferedInputStream bis = new java.io.BufferedInputStream(in, 16384)) {
            ByteArrayOutputStream lineBuf = new ByteArrayOutputStream(1024);
            byte[] hdr4 = new byte[4];
            byte[] chunkBuf = new byte[65536];
            byte[] inflateBuf = new byte[65536];

            while (serviceRunning) {
                int first = bis.read();
                if (first == -1) break;

                // Raw binary 0x06 file chunk from PC over Bluetooth: [0x06][4-byte len][payload]
                if (first == 0x06) {
                    if (!readFully(bis, hdr4, 0, 4)) break;
                    int clen = ((hdr4[0] & 0xFF) << 24) | ((hdr4[1] & 0xFF) << 16)
                             | ((hdr4[2] & 0xFF) << 8)  | (hdr4[3] & 0xFF);
                    if (clen <= 0 || clen > 4 * 1024 * 1024) break;
                    if (chunkBuf.length < clen) chunkBuf = new byte[clen];
                    if (!readFully(bis, chunkBuf, 0, clen)) break;

                    if (btRxTarget != null && btRxTarget.out != null) {
                        try {
                            if (btRxInflater != null) {
                                btRxInflater.setInput(chunkBuf, 0, clen);
                                while (!btRxInflater.needsInput() && !btRxInflater.finished()) {
                                    int n = btRxInflater.inflate(inflateBuf);
                                    if (n > 0) {
                                        btRxTarget.out.write(inflateBuf, 0, n);
                                        btRxBytes += n;
                                    } else {
                                        break;
                                    }
                                }
                            } else {
                                btRxTarget.out.write(chunkBuf, 0, clen);
                                btRxBytes += clen;
                            }
                            long now = System.currentTimeMillis();
                            if (now - btRxLastNotifMs >= 250 || (btRxTotalSize > 0 && btRxBytes >= btRxTotalSize)) {
                                btRxLastNotifMs = now;
                                showTransferProgress(btRxNotifId, false, btRxTarget.displayName,
                                        btRxBytes, btRxTotalSize, "Bluetooth", btRxStartMs);
                            }
                        } catch (Exception e) {
                            String fname = btRxTarget.displayName;
                            finishDownloadTarget(btRxTarget, false);
                            btRxTarget = null;
                            if (btRxInflater != null) { btRxInflater.end(); btRxInflater = null; }
                            btRxActive = false;
                            finishTransferNotification(btRxNotifId, false, false, fname, btRxTotalSize, e.getMessage());
                        }
                    }
                    continue;
                }

                // Newline-delimited JSON line
                lineBuf.reset();
                if (first != '\n' && first != '\r') lineBuf.write(first);
                while (first != '\n') {
                    int b = bis.read();
                    if (b == -1) {
                        first = -1;
                        break;
                    }
                    if (b == '\n') break;
                    if (b != '\r') lineBuf.write(b);
                }
                if (lineBuf.size() == 0) {
                    if (first == -1) break;
                    continue;
                }

                String line = new String(lineBuf.toByteArray(), StandardCharsets.UTF_8);
                JSONObject msg;
                try {
                    msg = new JSONObject(line);
                } catch (Exception ignored) {
                    if (first == -1) break;
                    continue;
                }
                String type = msg.optString("type", "");

                if ("identity".equals(type)) {
                    serverName = msg.optString("device_name", serverName);
                    notifyConnectionState();
                } else if ("commands_list".equals(type)) {
                    JSONArray arr = msg.optJSONArray("commands");
                    if (arr != null) {
                        synchronized (remoteCommands) {
                            remoteCommands.clear();
                            for (int i = 0; i < arr.length(); i++) {
                                remoteCommands.add(arr.getJSONObject(i));
                            }
                        }
                        ServiceListener l = listener;
                        if (l != null) {
                            final List<JSONObject> copy = new ArrayList<>(remoteCommands);
                            mainHandler.post(() -> l.onCommandsUpdated(copy));
                        }
                    }
                } else if ("command_result".equals(type)) {
                    final String name = msg.optString("name", "Command");
                    final String out = msg.optString("output", "Done");
                    final int code = msg.optInt("exit_code", 0);
                    hapticTick();
                    ServiceListener l = listener;
                    if (l != null) {
                        mainHandler.post(() -> l.onCommandResult(name, code, out));
                    }
                } else if ("file_offer".equals(type)) {
                    String filename = msg.optString("filename", "received_file");
                    String urlStr = msg.optString("url", "");
                    long fsize = msg.optLong("size", -1);
                    downloadIncomingFileBg(filename, urlStr, fsize);
                } else if ("file_start".equals(type)) {
                    String filename = msg.optString("filename", "received_file");
                    long fsize = msg.optLong("size", -1);
                    boolean useZlib = "zlib".equals(msg.optString("compress", ""));
                    try {
                        if (btRxTarget != null) {
                            finishDownloadTarget(btRxTarget, false);
                            btRxTarget = null;
                        }
                        if (btRxInflater != null) {
                            btRxInflater.end();
                            btRxInflater = null;
                        }
                        btRxTarget = openDownloadTarget(filename);
                        btRxTotalSize = fsize;
                        btRxBytes = 0;
                        btRxStartMs = System.currentTimeMillis();
                        btRxLastNotifMs = btRxStartMs;
                        btRxNotifId = allocTransferNotifId();
                        btRxActive = true;
                        if (useZlib) btRxInflater = new java.util.zip.Inflater();
                        showTransferProgress(btRxNotifId, false, btRxTarget.displayName, 0, btRxTotalSize, "Bluetooth", btRxStartMs);
                    } catch (Exception e) {
                        btRxTarget = null;
                        btRxActive = false;
                        finishTransferNotification(allocTransferNotifId(), false, false, filename, fsize, e.getMessage());
                    }
                } else if ("file_chunk".equals(type)) {
                    if (btRxTarget != null && btRxTarget.out != null) {
                        String b64 = msg.optString("b64", "");
                        if (!b64.isEmpty()) {
                            try {
                                byte[] raw = Base64.decode(b64, Base64.DEFAULT);
                                btRxTarget.out.write(raw);
                                btRxBytes += raw.length;
                                long now = System.currentTimeMillis();
                                if (now - btRxLastNotifMs >= 250) {
                                    btRxLastNotifMs = now;
                                    showTransferProgress(btRxNotifId, false, btRxTarget.displayName,
                                            btRxBytes, btRxTotalSize, "Bluetooth");
                                }
                            } catch (Exception ignored) {}
                        }
                    }
                } else if ("file_end".equals(type)) {
                    try {
                        if (btRxInflater != null) {
                            btRxInflater.end();
                            btRxInflater = null;
                        }
                        if (btRxTarget != null) {
                            final String savedName = btRxTarget.displayName;
                            final String savedPath = btRxTarget.savedPath;
                            final long savedBytes = btRxBytes;
                            final int nid = btRxNotifId;
                            finishDownloadTarget(btRxTarget, true);
                            btRxTarget = null;
                            btRxActive = false;
                            hapticTick();
                            finishTransferNotification(nid, false, true, savedName, savedBytes, null);
                            synchronized (receivedFilesLog) {
                                receivedFilesLog.add(0, "⬇ " + savedName + " (" + formatTransferSize(savedBytes) + " · Downloads/AuraConnect)");
                            }
                            ServiceListener l = listener;
                            if (l != null) {
                                mainHandler.post(() -> l.onFileReceived(savedName, savedPath));
                            }
                        }
                    } catch (Exception e) {
                        btRxActive = false;
                    }
                } else if ("clipboard".equals(type)) {
                    final String clipText = msg.optString("text", "");
                    if (!clipText.isEmpty() && !clipText.equals(lastSyncedClipboard)) {
                        lastSyncedClipboard = clipText;
                        mainHandler.post(() -> {
                            try {
                                if (clipboardManager != null) {
                                    clipboardManager.setPrimaryClip(ClipData.newPlainText("AuraDE", clipText));
                                    hapticTick();
                                }
                            } catch (Exception ignored) {}
                        });
                    }
                } else if ("cm_enter".equals(type)) {
                    final float y = (float) msg.optDouble("y", 0.5);
                    final float x = (float) msg.optDouble("x", 0.02);
                    try {
                        PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
                        if (pm != null && !pm.isInteractive()) {
                            @SuppressWarnings("deprecation")
                            PowerManager.WakeLock screenWake = pm.newWakeLock(
                                    PowerManager.SCREEN_BRIGHT_WAKE_LOCK
                                            | PowerManager.ACQUIRE_CAUSES_WAKEUP
                                            | PowerManager.ON_AFTER_RELEASE,
                                    "AuraConnect::CrossMouseWake");
                            screenWake.acquire(3000L);
                        }
                    } catch (Exception ignored) {}
                    mainHandler.post(() -> {
                        AuraTouchService ts = AuraTouchService.getInstance();
                        if (ts != null) ts.showCursor(x, y);
                    });
                } else if ("cm_move".equals(type)) {
                    final float x = (float) msg.optDouble("x", 0.5);
                    final float y = (float) msg.optDouble("y", 0.5);
                    mainHandler.post(() -> {
                        AuraTouchService ts = AuraTouchService.getInstance();
                        if (ts != null) ts.moveCursor(x, y);
                    });
                } else if ("cm_leave".equals(type)) {
                    mainHandler.post(() -> {
                        AuraTouchService ts = AuraTouchService.getInstance();
                        if (ts != null) ts.hideCursor();
                    });
                } else if ("cm_button".equals(type)) {
                    final int btn = msg.optInt("btn", 0);
                    final boolean down = msg.optBoolean("down", false);
                    final float x = (float) msg.optDouble("x", 0.5);
                    final float y = (float) msg.optDouble("y", 0.5);
                    mainHandler.post(() -> {
                        AuraTouchService ts = AuraTouchService.getInstance();
                        if (ts != null) ts.handleButton(btn, down, x, y);
                    });
                } else if ("cm_scroll".equals(type)) {
                    final float dx = (float) msg.optDouble("dx", 0.0);
                    final float dy = (float) msg.optDouble("dy", 0.0);
                    final float x = (float) msg.optDouble("x", 0.5);
                    final float y = (float) msg.optDouble("y", 0.5);
                    mainHandler.post(() -> {
                        AuraTouchService ts = AuraTouchService.getInstance();
                        if (ts != null) ts.handleScroll(dx, dy, x, y);
                    });
                } else if ("cm_text".equals(type)) {
                    final String txt = msg.optString("text", "");
                    mainHandler.post(() -> {
                        AuraTouchService ts = AuraTouchService.getInstance();
                        if (ts != null) ts.handleTextInput(txt);
                    });
                } else if ("cm_key".equals(type)) {
                    final String key = msg.optString("key", "");
                    mainHandler.post(() -> {
                        AuraTouchService ts = AuraTouchService.getInstance();
                        if (ts != null) ts.handleSpecialKey(key);
                    });
                } else if ("phone_touch".equals(type)) {
                    final String kind = msg.optString("kind", "tap");
                    final float x = (float) msg.optDouble("x", 0.5);
                    final float y = (float) msg.optDouble("y", 0.5);
                    final float x2 = (float) msg.optDouble("x2", x);
                    final float y2 = (float) msg.optDouble("y2", y);
                    final long ms = msg.optLong("ms", 120);
                    mainHandler.post(() -> {
                        AuraTouchService ts = AuraTouchService.getInstance();
                        if (ts != null) {
                            if ("swipe".equals(kind)) {
                                ts.performSwipe(x, y, x2, y2, ms);
                            } else {
                                ts.performTap(x, y);
                            }
                        }
                    });
                } else if ("phone_nav".equals(type)) {
                    final String nav = msg.optString("action", "");
                    mainHandler.post(() -> {
                        if ("stop_screen".equals(nav)) {
                            stopScreenShare();
                        } else {
                            AuraTouchService ts = AuraTouchService.getInstance();
                            if (ts != null) ts.performNav(nav);
                        }
                    });
                } else if ("camera_control".equals(type)) {
                    String act = msg.optString("action", "");
                    mainHandler.post(() -> {
                        if ("start".equals(act)) {
                            startCameraStream();
                        } else if ("stop".equals(act)) {
                            stopCameraStream();
                        } else if ("switch_lens".equals(act)) {
                            switchCameraLens();
                        } else if ("toggle_torch".equals(act)) {
                            toggleTorch();
                        }
                    });
                } else if ("phone_media_control".equals(type)) {
                    final String mact = msg.optString("action", "play_pause");
                    mainHandler.post(() -> {
                        AuraMediaListenerService.dispatchControl(AuraConnectService.this, mact);
                        mainHandler.postDelayed(() -> netPool.execute(() -> sendPhoneMediaState(true)), 250);
                    });
                } else if ("ping_alert".equals(type)) {
                    String text = msg.optString("message", "Ping from PC!");
                    hapticTick();
                    postAlertNotification("🔔 " + serverName, text);
                }
            }
        } catch (Exception ignored) {
        } finally {
            if (btRxTarget != null) {
                String fname = btRxTarget.displayName;
                finishDownloadTarget(btRxTarget, false);
                btRxTarget = null;
                if (btRxInflater != null) {
                    try { btRxInflater.end(); } catch (Exception ignored) {}
                    btRxInflater = null;
                }
                btRxActive = false;
                finishTransferNotification(btRxNotifId, false, false, fname, btRxTotalSize, "Connection interrupted");
            }
            synchronized (this) {
                if (sockHandle == tcpSocket || sockHandle == btSocket) {
                    isConnected = false;
                    notifyConnectionState();
                    mainHandler.post(() -> {
                        AuraTouchService ts = AuraTouchService.getInstance();
                        if (ts != null) ts.hideCursor();
                    });
                }
            }
        }
    }

    private void downloadIncomingFileBg(String filename, String urlStr, long hintedSize) {
        netPool.execute(() -> {
            int notifId = allocTransferNotifId();
            String via = TRANSPORT_USB.equals(transport) ? "USB" : "Wi-Fi";
            DownloadTarget target = null;
            HttpURLConnection conn = null;
            long received = 0;
            long totalSize = hintedSize;
            try {
                target = openDownloadTarget(filename);
                showTransferProgress(notifId, false, target.displayName, 0, totalSize, via);

                String finalUrl = urlStr;
                if (TRANSPORT_USB.equals(transport)) {
                    try {
                        URL parsed = new URL(urlStr);
                        finalUrl = "http://127.0.0.1:" + parsed.getPort() + parsed.getFile();
                    } catch (Exception ignored) {}
                }
                URL url = new URL(finalUrl);
                conn = (HttpURLConnection) url.openConnection();
                conn.setConnectTimeout(5000);
                conn.setReadTimeout(0);
                long cl = conn.getContentLengthLong();
                if (cl > 0) totalSize = cl;

                long startMs = System.currentTimeMillis();
                long lastNotifMs = startMs;
                try (InputStream is = conn.getInputStream()) {
                    byte[] buf = new byte[262144];
                    int r;
                    while ((r = is.read(buf)) != -1) {
                        target.out.write(buf, 0, r);
                        received += r;
                        long now = System.currentTimeMillis();
                        if (now - lastNotifMs >= 200 || (totalSize > 0 && received >= totalSize)) {
                            lastNotifMs = now;
                            showTransferProgress(notifId, false, target.displayName, received, totalSize, via, startMs);
                        }
                    }
                }
                conn.disconnect();
                conn = null;

                final String savedName = target.displayName;
                final String savedPath = target.savedPath;
                final long finalBytes = received;
                finishDownloadTarget(target, true);
                target = null;

                hapticTick();
                finishTransferNotification(notifId, false, true, savedName, finalBytes, null);
                synchronized (receivedFilesLog) {
                    receivedFilesLog.add(0, "⬇ " + savedName + " (" + formatTransferSize(finalBytes) + " · Downloads/AuraConnect)");
                }
                ServiceListener l = listener;
                if (l != null) {
                    mainHandler.post(() -> l.onFileReceived(savedName, savedPath));
                }
            } catch (Exception e) {
                if (target != null) finishDownloadTarget(target, false);
                if (conn != null) {
                    try { conn.disconnect(); } catch (Exception ignored) {}
                }
                finishTransferNotification(notifId, false, false, filename, totalSize, e.getMessage());
            }
        });
    }

    public interface TransferProgressCallback {
        void onProgress(int pct);
    }

    private volatile boolean btFileTransferring = false;

    private static boolean isAlreadyCompressed(String filename) {
        if (filename == null) return false;
        int dot = filename.lastIndexOf('.');
        if (dot < 0 || dot == filename.length() - 1) return false;
        String ext = filename.substring(dot + 1).toLowerCase(java.util.Locale.US);
        switch (ext) {
            case "jpg": case "jpeg": case "png": case "webp": case "heic": case "heif":
            case "gif": case "avif": case "jxl":
            case "mp4": case "mkv": case "webm": case "mov": case "avi": case "m4v": case "3gp":
            case "mp3": case "aac": case "ogg": case "opus": case "flac": case "m4a":
            case "zip": case "gz": case "bz2": case "xz": case "zst": case "7z": case "rar":
            case "apk": case "jar": case "docx": case "xlsx": case "pptx": case "odt":
                return true;
            default:
                return false;
        }
    }

    public boolean sendFileOverBluetooth(InputStream is, String filename, long totalSize, TransferProgressCallback cb) {
        if (!isConnected || !TRANSPORT_BLUETOOTH.equals(transport) || tcpOut == null) return false;
        btFileTransferring = true;
        java.util.zip.Deflater deflater = null;
        try {
            boolean useZlib = !isAlreadyCompressed(filename);
            JSONObject start = new JSONObject();
            start.put("type", "file_start");
            start.put("filename", filename);
            start.put("device_name", deviceName);
            start.put("size", totalSize);
            if (useZlib) start.put("compress", "zlib");
            synchronized (btWriteLock) {
                if (tcpOut == null || !isConnected) return false;
                tcpOut.write((start.toString() + "\n").getBytes(StandardCharsets.UTF_8));
                tcpOut.flush();
            }

            final long[] rawRead = new long[]{0};
            InputStream src = is;
            if (useZlib) {
                InputStream counting = new java.io.FilterInputStream(is) {
                    @Override
                    public int read(byte[] b, int off, int len) throws java.io.IOException {
                        int n = super.read(b, off, len);
                        if (n > 0) rawRead[0] += n;
                        return n;
                    }
                };
                deflater = new java.util.zip.Deflater(java.util.zip.Deflater.BEST_SPEED);
                src = new java.util.zip.DeflaterInputStream(counting, deflater, 32768);
            }

            // Raw binary 0x06 framing: [0x06][4-byte big-endian len][raw/zlib bytes]
            // Combined header+payload single write so no 5-byte frame wastes an RFCOMM credit
            byte[] frame = new byte[5 + 32768];
            long sent = 0;
            long lastUiMs = 0;
            int r;
            while ((r = src.read(frame, 5, 32768)) != -1) {
                frame[0] = (byte) 0x06;
                frame[1] = (byte) ((r >>> 24) & 0xFF);
                frame[2] = (byte) ((r >>> 16) & 0xFF);
                frame[3] = (byte) ((r >>> 8) & 0xFF);
                frame[4] = (byte) (r & 0xFF);
                synchronized (btWriteLock) {
                    if (tcpOut == null || !isConnected) return false;
                    tcpOut.write(frame, 0, 5 + r);
                }
                sent += r;
                long progressBytes = useZlib ? rawRead[0] : sent;
                long now = System.currentTimeMillis();
                if (cb != null && totalSize > 0 && (now - lastUiMs >= 120 || progressBytes >= totalSize)) {
                    lastUiMs = now;
                    int pct = (int) Math.min(99, (progressBytes * 100L) / totalSize);
                    cb.onProgress(pct);
                }
            }

            JSONObject end = new JSONObject();
            end.put("type", "file_end");
            synchronized (btWriteLock) {
                if (tcpOut == null || !isConnected) return false;
                tcpOut.write((end.toString() + "\n").getBytes(StandardCharsets.UTF_8));
                tcpOut.flush();
            }
            if (cb != null) cb.onProgress(100);
            return true;
        } catch (Exception e) {
            return false;
        } finally {
            btFileTransferring = false;
            if (deflater != null) {
                try { deflater.end(); } catch (Exception ignored) {}
            }
        }
    }

    // -----------------------------------------------------------------------
    // Background-Capable Continuity Camera Engine (ImageReader + Optional Preview)
    // -----------------------------------------------------------------------

    public void setPreviewSurface(Surface surface) {
        this.previewSurface = surface;
        if (isCameraStreaming && cameraDevice != null) {
            createCameraSession();
        }
    }

    public void startCameraStream() {
        if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
            return;
        }
        if (isCameraStreaming) return;
        isCameraStreaming = true;
        promoteToForeground("Streaming Continuity Camera to " + serverName);
        notifyCameraState();

        if (camThread == null) {
            camThread = new HandlerThread("AuraBgCameraThread");
            camThread.start();
            camHandler = new Handler(camThread.getLooper());
        }
        openCameraInternal();
    }

    public void stopCameraStream() {
        isCameraStreaming = false;
        stopH264Encoder();
        try {
            if (captureSession != null) {
                captureSession.close();
                captureSession = null;
            }
            if (cameraDevice != null) {
                cameraDevice.close();
                cameraDevice = null;
            }
            if (imageReader != null) {
                imageReader.close();
                imageReader = null;
            }
        } catch (Exception ignored) {}
        sendTcpJson("{\"type\":\"camera_stopped\",\"device_id\":\"" + deviceId + "\"}");
        promoteToForeground(isConnected
                ? ("Connected to " + serverName + " (" + endpointLabel() + ")")
                : ("Searching for AuraDE PC (" + serverIp + ")…"));
        notifyCameraState();
    }

    public void switchCameraLens() {
        useFrontCamera = !useFrontCamera;
        if (isCameraStreaming) {
            stopCameraStream();
            mainHandler.postDelayed(this::startCameraStream, 180);
        } else {
            notifyCameraState();
        }
    }

    public void toggleTorch() {
        torchEnabled = !torchEnabled;
        try {
            if (captureSession != null && previewBuilder != null && !useFrontCamera) {
                previewBuilder.set(CaptureRequest.FLASH_MODE,
                        torchEnabled ? CaptureRequest.FLASH_MODE_TORCH : CaptureRequest.FLASH_MODE_OFF);
                captureSession.setRepeatingRequest(previewBuilder.build(), null, camHandler);
            }
        } catch (Exception ignored) {}
        notifyCameraState();
    }

    private void notifyCameraState() {
        ServiceListener l = listener;
        if (l != null) {
            mainHandler.post(() -> l.onCameraStateChanged(isCameraStreaming, useFrontCamera, torchEnabled));
        }
    }

    private void openCameraInternal() {
        try {
            CameraManager mgr = (CameraManager) getSystemService(Context.CAMERA_SERVICE);
            if (mgr == null) return;
            String selectedId = null;
            int targetFacing = useFrontCamera
                    ? CameraCharacteristics.LENS_FACING_FRONT
                    : CameraCharacteristics.LENS_FACING_BACK;

            for (String cid : mgr.getCameraIdList()) {
                CameraCharacteristics cc = mgr.getCameraCharacteristics(cid);
                Integer facing = cc.get(CameraCharacteristics.LENS_FACING);
                if (facing != null && facing == targetFacing) {
                    selectedId = cid;
                    break;
                }
            }
            if (selectedId == null && mgr.getCameraIdList().length > 0) {
                selectedId = mgr.getCameraIdList()[0];
            }
            if (selectedId == null) return;

            if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) return;
            mgr.openCamera(selectedId, new CameraDevice.StateCallback() {
                @Override
                public void onOpened(CameraDevice camera) {
                    cameraDevice = camera;
                    createCameraSession();
                }

                @Override
                public void onDisconnected(CameraDevice camera) {
                    camera.close();
                    cameraDevice = null;
                }

                @Override
                public void onError(CameraDevice camera, int error) {
                    camera.close();
                    cameraDevice = null;
                }
            }, camHandler);
        } catch (Exception ignored) {}
    }

    private void stopH264Encoder() {
        h264Running = false;
        Thread dt = h264DrainThread;
        h264DrainThread = null;
        if (dt != null) {
            try { dt.interrupt(); } catch (Exception ignored) {}
        }
        MediaCodec enc = h264Encoder;
        h264Encoder = null;
        if (enc != null) {
            try { enc.stop(); } catch (Exception ignored) {}
            try { enc.release(); } catch (Exception ignored) {}
        }
        Surface s = h264InputSurface;
        h264InputSurface = null;
        if (s != null) {
            try { s.release(); } catch (Exception ignored) {}
        }
    }

    private boolean startH264Encoder(int w, int h) {
        stopH264Encoder();
        try {
            boolean isBt = TRANSPORT_BLUETOOTH.equals(transport);
            boolean isUsb = TRANSPORT_USB.equals(transport);
            MediaFormat fmt = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, w, h);
            fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
            fmt.setInteger(MediaFormat.KEY_BIT_RATE, isUsb ? 6_000_000 : (isBt ? 850_000 : 3_500_000));
            fmt.setInteger(MediaFormat.KEY_FRAME_RATE, isBt ? 20 : 30);
            fmt.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 2);
            try {
                fmt.setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR);
            } catch (Exception ignored) {}
            try {
                fmt.setInteger(MediaFormat.KEY_PROFILE, MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline);
                fmt.setInteger(MediaFormat.KEY_LEVEL, MediaCodecInfo.CodecProfileLevel.AVCLevel41);
            } catch (Exception ignored) {}
            try {
                if (Build.VERSION.SDK_INT >= 30) {
                    fmt.setInteger(MediaFormat.KEY_LOW_LATENCY, 1);
                }
                fmt.setInteger(MediaFormat.KEY_PRIORITY, 0);
                fmt.setInteger(MediaFormat.KEY_LATENCY, 0);
            } catch (Exception ignored) {}

            MediaCodec enc = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
            enc.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            Surface inSurf = enc.createInputSurface();
            enc.start();

            h264Encoder = enc;
            h264InputSurface = inSurf;
            h264Running = true;

            final int fw = w, fh = h;
            h264DrainThread = new Thread(() -> {
                MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
                byte[] hdr = new byte[9];
                byte[] spsPps = null;
                while (h264Running && isCameraStreaming) {
                    try {
                        int idx = enc.dequeueOutputBuffer(info, 25000);
                        if (idx >= 0) {
                            ByteBuffer buf = enc.getOutputBuffer(idx);
                            if (buf != null && info.size > 0) {
                                buf.position(info.offset);
                                buf.limit(info.offset + info.size);
                                byte[] data = new byte[info.size];
                                buf.get(data);

                                if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) {
                                    spsPps = data;
                                } else {
                                    byte[] payload = data;
                                    if ((info.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0 && spsPps != null) {
                                        payload = new byte[spsPps.length + data.length];
                                        System.arraycopy(spsPps, 0, payload, 0, spsPps.length);
                                        System.arraycopy(data, 0, payload, spsPps.length, data.length);
                                    }
                                    if (isConnected && tcpOut != null) {
                                        int plen = payload.length;
                                        hdr[0] = (byte) 0x04;
                                        hdr[1] = (byte) ((plen >>> 24) & 0xFF);
                                        hdr[2] = (byte) ((plen >>> 16) & 0xFF);
                                        hdr[3] = (byte) ((plen >>> 8) & 0xFF);
                                        hdr[4] = (byte) (plen & 0xFF);
                                        hdr[5] = (byte) ((fw >>> 8) & 0xFF);
                                        hdr[6] = (byte) (fw & 0xFF);
                                        hdr[7] = (byte) ((fh >>> 8) & 0xFF);
                                        hdr[8] = (byte) (fh & 0xFF);
                                        try {
                                            synchronized (btWriteLock) {
                                                if (tcpOut != null && isConnected) {
                                                    tcpOut.write(hdr);
                                                    tcpOut.write(payload);
                                                    tcpOut.flush();
                                                }
                                            }
                                        } catch (Exception e) {
                                            isConnected = false;
                                            notifyConnectionState();
                                        }
                                    }
                                }
                            }
                            enc.releaseOutputBuffer(idx, false);
                        }
                    } catch (IllegalStateException e) {
                        break;
                    } catch (Exception ignored) {}
                }
            }, "AuraH264Drain");
            h264DrainThread.setPriority(Thread.MAX_PRIORITY - 1);
            h264DrainThread.start();
            return true;
        } catch (Exception e) {
            stopH264Encoder();
            return false;
        }
    }

    private void createCameraSession() {
        try {
            if (cameraDevice == null) return;
            if (imageReader != null) {
                imageReader.close();
                imageReader = null;
            }
            boolean isBt = TRANSPORT_BLUETOOTH.equals(transport);
            boolean useH264 = startH264Encoder(1280, 720);

            previewBuilder = cameraDevice.createCaptureRequest(
                    useH264 ? CameraDevice.TEMPLATE_RECORD : CameraDevice.TEMPLATE_PREVIEW);
            List<Surface> targets = new ArrayList<>();

            if (useH264 && h264InputSurface != null && h264InputSurface.isValid()) {
                targets.add(h264InputSurface);
                previewBuilder.addTarget(h264InputSurface);
                try {
                    previewBuilder.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE,
                            isBt ? new Range<>(15, 20) : new Range<>(24, 30));
                } catch (Exception ignored) {}
            } else {
                int capW = isBt ? 320 : 640;
                int capH = isBt ? 240 : 480;
                imageReader = ImageReader.newInstance(capW, capH, ImageFormat.YUV_420_888, 2);
                imageReader.setOnImageAvailableListener(reader -> {
                    Image img = null;
                    try {
                        img = reader.acquireLatestImage();
                        if (img == null || !isCameraStreaming) return;
                        boolean btNow = isConnected && TRANSPORT_BLUETOOTH.equals(transport);
                        if (btNow && btCamBusy) return;
                        long now = System.currentTimeMillis();
                        long minGap = btNow ? 65 : 50;
                        if (now - lastFrameSentMs < minGap) {
                            return;
                        }
                        lastFrameSentMs = now;
                        byte[] nv21 = yuv420ToNv21(img);
                        if (nv21 != null) {
                            YuvImage yuvImage = new YuvImage(nv21, ImageFormat.NV21, img.getWidth(), img.getHeight(), null);
                            ByteArrayOutputStream baos = new ByteArrayOutputStream();
                            yuvImage.compressToJpeg(new Rect(0, 0, img.getWidth(), img.getHeight()), btNow ? 48 : 72, baos);
                            byte[] jpg = baos.toByteArray();
                            sendCameraFrameHttp(jpg, img.getWidth(), img.getHeight());
                        }
                    } catch (Exception ignored) {
                    } finally {
                        if (img != null) {
                            try { img.close(); } catch (Exception ignored) {}
                        }
                    }
                }, camHandler);
                targets.add(imageReader.getSurface());
                previewBuilder.addTarget(imageReader.getSurface());
            }

            if (previewSurface != null && previewSurface.isValid()) {
                targets.add(previewSurface);
                previewBuilder.addTarget(previewSurface);
            }

            previewBuilder.set(CaptureRequest.CONTROL_AF_MODE, CaptureRequest.CONTROL_AF_MODE_CONTINUOUS_VIDEO);
            if (torchEnabled && !useFrontCamera) {
                previewBuilder.set(CaptureRequest.FLASH_MODE, CaptureRequest.FLASH_MODE_TORCH);
            }

            cameraDevice.createCaptureSession(targets, new CameraCaptureSession.StateCallback() {
                @Override
                public void onConfigured(CameraCaptureSession session) {
                    if (cameraDevice == null) return;
                    captureSession = session;
                    try {
                        captureSession.setRepeatingRequest(previewBuilder.build(), null, camHandler);
                    } catch (Exception ignored) {}
                }

                @Override
                public void onConfigureFailed(CameraCaptureSession session) {}
            }, camHandler);
        } catch (Exception ignored) {}
    }

    private static byte[] yuv420ToNv21(Image image) {
        try {
            int width = image.getWidth();
            int height = image.getHeight();
            int ySize = width * height;
            int uvSize = width * height / 2;
            byte[] nv21 = new byte[ySize + uvSize];

            ByteBuffer yBuffer = image.getPlanes()[0].getBuffer();
            ByteBuffer uBuffer = image.getPlanes()[1].getBuffer();
            ByteBuffer vBuffer = image.getPlanes()[2].getBuffer();

            int rowStride = image.getPlanes()[0].getRowStride();
            int pos = 0;
            if (rowStride == width) {
                yBuffer.get(nv21, 0, ySize);
                pos = ySize;
            } else {
                int yBufferPos = 0;
                for (; pos < ySize; pos += width) {
                    yBuffer.position(yBufferPos);
                    yBuffer.get(nv21, pos, width);
                    yBufferPos += rowStride;
                }
            }

            rowStride = image.getPlanes()[2].getRowStride();
            int pixelStride = image.getPlanes()[2].getPixelStride();

            for (int row = 0; row < height / 2; row++) {
                for (int col = 0; col < width / 2; col++) {
                    int vuPos = col * pixelStride + row * rowStride;
                    nv21[pos++] = vBuffer.get(vuPos);
                    nv21[pos++] = uBuffer.get(vuPos);
                }
            }
            return nv21;
        } catch (Exception e) {
            return null;
        }
    }

    private void sendCameraFrameHttp(byte[] jpg, int w, int h) {
        // Over Bluetooth there is no LAN/HTTP path: push the JPEG through the RFCOMM link,
        // dropping frames while the (slow) previous one is still being written.
        if (isConnected && TRANSPORT_BLUETOOTH.equals(transport)) {
            if (btCamBusy) return;
            btCamBusy = true;
            netPool.execute(() -> {
                try {
                    int jlen = jpg.length;
                    byte[] hdr = new byte[9];
                    hdr[0] = (byte) 0x03;
                    hdr[1] = (byte) ((jlen >>> 24) & 0xFF);
                    hdr[2] = (byte) ((jlen >>> 16) & 0xFF);
                    hdr[3] = (byte) ((jlen >>> 8) & 0xFF);
                    hdr[4] = (byte) (jlen & 0xFF);
                    hdr[5] = (byte) ((w >>> 8) & 0xFF);
                    hdr[6] = (byte) (w & 0xFF);
                    hdr[7] = (byte) ((h >>> 8) & 0xFF);
                    hdr[8] = (byte) (h & 0xFF);
                    OutputStream out = tcpOut;
                    if (out != null) {
                        synchronized (btWriteLock) {
                            if (tcpOut != null && isConnected) {
                                tcpOut.write(hdr);
                                tcpOut.write(jpg);
                                tcpOut.flush();
                            }
                        }
                    }
                } catch (Exception e) {
                    isConnected = false;
                    notifyConnectionState();
                } finally {
                    btCamBusy = false;
                }
            });
            return;
        }
        netPool.execute(() -> {
            try {
                URL url = new URL("http://" + serverIp + ":" + HTTP_PORT + "/camera_frame");
                HttpURLConnection conn = (HttpURLConnection) url.openConnection();
                conn.setConnectTimeout(700);
                conn.setReadTimeout(700);
                conn.setRequestMethod("POST");
                conn.setDoOutput(true);
                conn.setRequestProperty("Content-Type", "image/jpeg");
                conn.setRequestProperty("Content-Length", String.valueOf(jpg.length));
                conn.setRequestProperty("X-Device-Id", deviceId);
                conn.setRequestProperty("X-Device-Name", deviceName);
                conn.setRequestProperty("X-Camera-Facing", useFrontCamera ? "front" : "back");
                conn.setRequestProperty("X-Camera-Torch", torchEnabled ? "1" : "0");
                conn.setRequestProperty("X-Camera-Width", String.valueOf(w));
                conn.setRequestProperty("X-Camera-Height", String.valueOf(h));
                try (OutputStream os = conn.getOutputStream()) {
                    os.write(jpg);
                }
                conn.getResponseCode();
                conn.disconnect();
            } catch (Exception ignored) {}
        });
    }

    // -----------------------------------------------------------------------
    // Phone Screen Sharing (MediaProjection -> Hardware H.264 -> 0x05 stream)
    // -----------------------------------------------------------------------

    private void notifyScreenShareState() {
        ServiceListener l = listener;
        if (l != null) {
            mainHandler.post(() -> l.onScreenShareStateChanged(isScreenSharing));
        }
    }

    public void startScreenShare(int resultCode, Intent data) {
        if (data == null) return;
        stopScreenShare();
        if (isCameraStreaming) stopCameraStream();

        isScreenSharing = true;
        promoteToForeground("Sharing Phone Screen to " + serverName);
        notifyScreenShareState();

        try {
            MediaProjectionManager mpm = (MediaProjectionManager) getSystemService(Context.MEDIA_PROJECTION_SERVICE);
            if (mpm == null) {
                stopScreenShare();
                return;
            }
            mediaProjection = mpm.getMediaProjection(resultCode, data);
            if (mediaProjection == null) {
                stopScreenShare();
                return;
            }
            mediaProjection.registerCallback(new MediaProjection.Callback() {
                @Override
                public void onStop() {
                    mainHandler.post(() -> stopScreenShare());
                }
            }, mainHandler);

            DisplayMetrics dm = getResources().getDisplayMetrics();
            int rawW = dm.widthPixels;
            int rawH = dm.heightPixels;
            WindowManager wm = (WindowManager) getSystemService(WINDOW_SERVICE);
            if (wm != null) {
                if (Build.VERSION.SDK_INT >= 30) {
                    Rect b = wm.getMaximumWindowMetrics().getBounds();
                    if (b.width() > 0 && b.height() > 0) {
                        rawW = b.width();
                        rawH = b.height();
                    }
                } else {
                    DisplayMetrics realDm = new DisplayMetrics();
                    wm.getDefaultDisplay().getRealMetrics(realDm);
                    if (realDm.widthPixels > 0 && realDm.heightPixels > 0) {
                        rawW = realDm.widthPixels;
                        rawH = realDm.heightPixels;
                    }
                }
            }
            rawW = Math.max(rawW, 480);
            rawH = Math.max(rawH, 800);
            boolean isBt = TRANSPORT_BLUETOOTH.equals(transport);
            boolean isUsb = TRANSPORT_USB.equals(transport);
            int maxLong = isUsb ? 1280 : (isBt ? 960 : 1280);
            float scale = Math.min(1.0f, (float) maxLong / (float) Math.max(rawW, rawH));
            int encW = Math.max(320, (Math.round(rawW * scale) / 16) * 16);
            int encH = Math.max(320, (Math.round(rawH * scale) / 16) * 16);

            MediaFormat fmt = MediaFormat.createVideoFormat(MediaFormat.MIMETYPE_VIDEO_AVC, encW, encH);
            fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT, MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
            fmt.setInteger(MediaFormat.KEY_BIT_RATE, isUsb ? 4_500_000 : (isBt ? 650_000 : 3_500_000));
            fmt.setInteger(MediaFormat.KEY_FRAME_RATE, isUsb ? 60 : (isBt ? 20 : 30));
            fmt.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, isUsb ? 2 : 5);
            fmt.setInteger(MediaFormat.KEY_REPEAT_PREVIOUS_FRAME_AFTER, 100_000);
            try {
                if (Build.VERSION.SDK_INT >= 29) {
                    fmt.setFloat(MediaFormat.KEY_MAX_FPS_TO_ENCODER, isUsb ? 60f : (isBt ? 20f : 30f));
                    fmt.setInteger(MediaFormat.KEY_MAX_B_FRAMES, 0);
                }
            } catch (Exception ignored) {}
            try {
                fmt.setInteger(MediaFormat.KEY_OPERATING_RATE, isUsb ? 60 : 30);
            } catch (Exception ignored) {}
            try {
                fmt.setInteger(MediaFormat.KEY_PROFILE, MediaCodecInfo.CodecProfileLevel.AVCProfileBaseline);
                fmt.setInteger(MediaFormat.KEY_LEVEL, MediaCodecInfo.CodecProfileLevel.AVCLevel41);
            } catch (Exception ignored) {}
            try {
                fmt.setInteger(MediaFormat.KEY_BITRATE_MODE, MediaCodecInfo.EncoderCapabilities.BITRATE_MODE_CBR);
            } catch (Exception ignored) {}
            try {
                if (Build.VERSION.SDK_INT >= 30) {
                    fmt.setInteger(MediaFormat.KEY_LOW_LATENCY, 1);
                }
                fmt.setInteger(MediaFormat.KEY_PRIORITY, 0);
                fmt.setInteger(MediaFormat.KEY_LATENCY, 0);
            } catch (Exception ignored) {}

            MediaCodec enc = MediaCodec.createEncoderByType(MediaFormat.MIMETYPE_VIDEO_AVC);
            enc.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
            Surface inSurf = enc.createInputSurface();
            enc.start();

            screenEncoder = enc;
            screenInputSurface = inSurf;
            screenRunning = true;

            virtualDisplay = mediaProjection.createVirtualDisplay(
                    "AuraScreenShare",
                    encW, encH, dm.densityDpi,
                    DisplayManager.VIRTUAL_DISPLAY_FLAG_AUTO_MIRROR,
                    inSurf, null, mainHandler);

            final int fw = encW, fh = encH;
            screenDrainThread = new Thread(() -> {
                MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
                byte[] hdr = new byte[9];
                byte[] spsPps = null;
                while (screenRunning && isScreenSharing) {
                    try {
                        int idx = enc.dequeueOutputBuffer(info, 25000);
                        if (idx >= 0) {
                            ByteBuffer buf = enc.getOutputBuffer(idx);
                            if (buf != null && info.size > 0) {
                                buf.position(info.offset);
                                buf.limit(info.offset + info.size);
                                byte[] pktData = new byte[info.size];
                                buf.get(pktData);

                                if ((info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) != 0) {
                                    spsPps = pktData;
                                } else {
                                    byte[] payload = pktData;
                                    if ((info.flags & MediaCodec.BUFFER_FLAG_KEY_FRAME) != 0 && spsPps != null) {
                                        payload = new byte[spsPps.length + pktData.length];
                                        System.arraycopy(spsPps, 0, payload, 0, spsPps.length);
                                        System.arraycopy(pktData, 0, payload, spsPps.length, pktData.length);
                                    }
                                    if (isConnected && tcpOut != null) {
                                        int plen = payload.length;
                                        hdr[0] = (byte) 0x05;
                                        hdr[1] = (byte) ((plen >>> 24) & 0xFF);
                                        hdr[2] = (byte) ((plen >>> 16) & 0xFF);
                                        hdr[3] = (byte) ((plen >>> 8) & 0xFF);
                                        hdr[4] = (byte) (plen & 0xFF);
                                        hdr[5] = (byte) ((fw >>> 8) & 0xFF);
                                        hdr[6] = (byte) (fw & 0xFF);
                                        hdr[7] = (byte) ((fh >>> 8) & 0xFF);
                                        hdr[8] = (byte) (fh & 0xFF);
                                        try {
                                            synchronized (btWriteLock) {
                                                if (tcpOut != null && isConnected) {
                                                    tcpOut.write(hdr);
                                                    tcpOut.write(payload);
                                                    tcpOut.flush();
                                                }
                                            }
                                        } catch (Exception e) {
                                            isConnected = false;
                                            notifyConnectionState();
                                        }
                                    }
                                }
                            }
                            enc.releaseOutputBuffer(idx, false);
                        }
                    } catch (IllegalStateException e) {
                        break;
                    } catch (Exception ignored) {}
                }
            }, "AuraScreenH264Drain");
            screenDrainThread.setPriority(Thread.MAX_PRIORITY - 1);
            screenDrainThread.start();
        } catch (Exception e) {
            stopScreenShare();
        }
    }

    public void stopScreenShare() {
        boolean wasSharing = isScreenSharing;
        isScreenSharing = false;
        screenRunning = false;

        Thread dt = screenDrainThread;
        screenDrainThread = null;
        if (dt != null) {
            try { dt.interrupt(); } catch (Exception ignored) {}
        }
        if (virtualDisplay != null) {
            try { virtualDisplay.release(); } catch (Exception ignored) {}
            virtualDisplay = null;
        }
        MediaCodec enc = screenEncoder;
        screenEncoder = null;
        if (enc != null) {
            try { enc.stop(); } catch (Exception ignored) {}
            try { enc.release(); } catch (Exception ignored) {}
        }
        Surface s = screenInputSurface;
        screenInputSurface = null;
        if (s != null) {
            try { s.release(); } catch (Exception ignored) {}
        }
        if (mediaProjection != null) {
            try { mediaProjection.stop(); } catch (Exception ignored) {}
            mediaProjection = null;
        }
        if (wasSharing) {
            sendTcpJson("{\"type\":\"screen_stopped\",\"device_id\":\"" + deviceId + "\"}");
            promoteToForeground(isConnected
                    ? ("Connected to " + serverName + " (" + endpointLabel() + ")")
                    : ("Searching for AuraDE PC (" + serverIp + ")…"));
        }
        notifyScreenShareState();
    }

    @Override
    public void onDestroy() {
        serviceRunning = false;
        synchronized (moveLock) {
            moveLock.notifyAll();
        }
        stopScreenShare();
        stopCameraStream();
        disconnectTcp();
        try {
            if (clipLogcatProc != null) clipLogcatProc.destroy();
            if (clipboardManager != null && clipListener != null) {
                clipboardManager.removePrimaryClipChangedListener(clipListener);
            }
            if (udpSocket != null) udpSocket.close();
            if (wakeLock != null && wakeLock.isHeld()) wakeLock.release();
            if (wifiLock != null && wifiLock.isHeld()) wifiLock.release();
        } catch (Exception ignored) {}
        super.onDestroy();
    }
}
