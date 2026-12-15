package com.aurade.auraconnect;

import android.Manifest;
import android.app.Activity;
import android.content.ClipData;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.database.Cursor;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.SurfaceTexture;
import android.graphics.Typeface;
import android.graphics.drawable.GradientDrawable;
import android.media.projection.MediaProjectionManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.PowerManager;
import android.os.VibrationEffect;
import android.os.Vibrator;
import android.provider.OpenableColumns;
import android.provider.Settings;
import android.util.TypedValue;
import android.view.DragAndDropPermissions;
import android.view.DragEvent;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.Surface;
import android.view.TextureView;
import android.view.View;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowManager;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.net.URLEncoder;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.ExecutorService;
import java.util.concurrent.Executors;
import java.util.concurrent.atomic.AtomicInteger;

public class MainActivity extends Activity implements AuraConnectService.ServiceListener {

    private static final int REQ_PICK_FILE = 1001;
    private static final int REQ_CAMERA_PERM = 1002;
    private static final int REQ_NOTIF_PERM = 1003;
    private static final int REQ_BT_PERM = 1004;
    private static final int REQ_SCREEN_CAPTURE = 1005;

    // Cupertino / macOS Dark Mode Palette
    private static final int COL_BG = Color.parseColor("#0B0C10");
    private static final int COL_HEADER = Color.parseColor("#14151C");
    private static final int COL_CARD = Color.parseColor("#1C1D26");
    private static final int COL_CARD_ELEV = Color.parseColor("#262834");
    private static final int COL_BORDER = Color.parseColor("#343746");
    private static final int COL_TEXT_SUB = Color.parseColor("#8E93A6");
    private static final int COL_BLUE = Color.parseColor("#0A84FF");
    private static final int COL_GREEN = Color.parseColor("#30D158");
    private static final int COL_ORANGE = Color.parseColor("#FF9F0A");
    private static final int COL_RED = Color.parseColor("#FF453A");
    private static final int COL_INDIGO = Color.parseColor("#5E5CE6");

    private final Handler uiHandler = new Handler(Looper.getMainLooper());
    private final ExecutorService uploadPool = Executors.newSingleThreadExecutor();

    private TextView tvStatusPill;
    private TextView tvServerSub;
    private EditText etServerIp;
    private FrameLayout contentContainer;
    private final View[] tabPages = new View[5];
    private final TextView[] tabButtons = new TextView[5];
    private int currentTab = 0;

    // Tab 0: AirDrop & Continuity
    private LinearLayout airDropDropZone;
    private TextView tvDropZoneTitle;
    private TextView tvDropZoneSub;
    private TextView tvTransferStatus;
    private ProgressBar progressTransfer;
    private LinearLayout incomingFilesBox;

    // Tab 1: Magic Trackpad & Remote Keyboard
    private boolean dragLocked = false;
    private TextView btnDragLock;
    private EditText etRemoteKeyboard;

    // Tab 2: Continuity Camera
    private TextureView cameraTextureView;
    private TextView tvCameraState;
    private TextView tvCameraBadge;
    private TextView btnCameraToggle;
    private TextView btnTorchToggle;

    // Tab 3: Phone Screen Sharing
    private TextView tvScreenState;
    private TextView tvScreenBadge;
    private TextView btnScreenToggle;

    // Tab 4: Remote Commands
    private LinearLayout commandsListContainer;
    private TextView tvCommandOutput;
    private EditText etCustomCmd;
    private final List<JSONObject> remoteCommands = new ArrayList<>();

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        Window win = getWindow();
        win.addFlags(WindowManager.LayoutParams.FLAG_DRAWS_SYSTEM_BAR_BACKGROUNDS);
        win.setStatusBarColor(COL_HEADER);
        win.setNavigationBarColor(COL_BG);

        // Start persistent Foreground Service so Aura Connect runs 24/7 in background
        Intent svcIntent = new Intent(this, AuraConnectService.class);
        startForegroundService(svcIntent);

        List<String> startupPerms = new ArrayList<>();
        if (Build.VERSION.SDK_INT >= 33
                && checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) != PackageManager.PERMISSION_GRANTED) {
            startupPerms.add(Manifest.permission.POST_NOTIFICATIONS);
        }
        if (Build.VERSION.SDK_INT >= 31
                && checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) != PackageManager.PERMISSION_GRANTED) {
            startupPerms.add(Manifest.permission.BLUETOOTH_CONNECT);
        }
        if (!startupPerms.isEmpty()) {
            requestPermissions(startupPerms.toArray(new String[0]), REQ_NOTIF_PERM);
        }

        buildRootUi();
        attachToService();
    }

    @Override
    protected void onResume() {
        super.onResume();
        attachToService();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (hasFocus) {
            AuraConnectService svc = AuraConnectService.getInstance();
            if (svc != null) {
                svc.syncLocalClipboardToPc(false);
            }
        }
    }

    private void attachToService() {
        AuraConnectService svc = AuraConnectService.getInstance();
        if (svc != null) {
            svc.setListener(this);
            if (etServerIp != null && etServerIp.getText().toString().trim().isEmpty()) {
                etServerIp.setText(svc.serverIp);
            }
            if (cameraTextureView != null && cameraTextureView.isAvailable()) {
                SurfaceTexture st = cameraTextureView.getSurfaceTexture();
                if (st != null) {
                    st.setDefaultBufferSize(640, 480);
                    svc.setPreviewSurface(new Surface(st));
                }
            }
        } else {
            uiHandler.postDelayed(this::attachToService, 150);
        }
    }

    @Override
    protected void onPause() {
        super.onPause();
        AuraConnectService svc = AuraConnectService.getInstance();
        if (svc != null) {
            svc.setPreviewSurface(null);
        }
    }

    @Override
    protected void onDestroy() {
        AuraConnectService svc = AuraConnectService.getInstance();
        if (svc != null) {
            svc.setListener(null);
            svc.setPreviewSurface(null);
        }
        super.onDestroy();
    }

    // -----------------------------------------------------------------------
    // ServiceListener Callbacks
    // -----------------------------------------------------------------------

    @Override
    public void onConnectionChanged(boolean connected, String serverName, String serverIp) {
        if (tvStatusPill == null) return;
        if (connected) {
            tvStatusPill.setText("●  Connected");
            tvStatusPill.setTextColor(COL_GREEN);
            tvStatusPill.setBackground(roundRect(Color.parseColor("#142E1F"), Color.parseColor("#245C3B"), dp(1), 99));
            tvServerSub.setText(serverName + " • " + serverIp);
        } else {
            tvStatusPill.setText("●  Searching");
            tvStatusPill.setTextColor(COL_ORANGE);
            tvStatusPill.setBackground(roundRect(Color.parseColor("#2D2314"), Color.parseColor("#5C4318"), dp(1), 99));
            tvServerSub.setText("Looking for Mac / PC • " + serverIp);
        }
    }

    @Override
    public void onCommandsUpdated(List<JSONObject> commands) {
        remoteCommands.clear();
        remoteCommands.addAll(commands);
        rebuildCommandsListUi();
    }

    @Override
    public void onCommandResult(String name, int exitCode, String output) {
        if (tvCommandOutput != null) {
            tvCommandOutput.setText("✓ " + name + " (exit " + exitCode + "): " + output);
        }
    }

    @Override
    public void onFileReceived(String filename, String savedPath) {
        if (tvTransferStatus != null) {
            tvTransferStatus.setText("✓ Saved to Downloads/" + filename);
        }
        if (incomingFilesBox != null) {
            LinearLayout pill = new LinearLayout(this);
            pill.setOrientation(LinearLayout.HORIZONTAL);
            pill.setGravity(Gravity.CENTER_VERTICAL);
            pill.setPadding(dp(12), dp(10), dp(12), dp(10));
            pill.setBackground(roundRect(COL_CARD_ELEV, COL_BORDER, dp(1), 12));
            LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            lp.topMargin = dp(6);
            pill.setLayoutParams(lp);

            TextView row = new TextView(this);
            row.setText("⬇  " + filename + "  •  Saved in Downloads");
            row.setTextColor(COL_GREEN);
            row.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
            row.setTypeface(Typeface.DEFAULT_BOLD);
            pill.addView(row);

            incomingFilesBox.addView(pill, 0);
        }
        Toast.makeText(this, "AirDrop Saved: Downloads/" + filename, Toast.LENGTH_LONG).show();
    }

    @Override
    public void onCameraStateChanged(boolean streaming, boolean frontLens, boolean torch) {
        if (tvCameraState == null) return;
        if (streaming) {
            tvCameraState.setText("Continuity Camera Live");
            if (tvCameraBadge != null) {
                tvCameraBadge.setText("● LIVE • " + (frontLens ? "Front" : "Back"));
                tvCameraBadge.setTextColor(COL_GREEN);
                tvCameraBadge.setBackground(roundRect(Color.parseColor("#142E1F"), Color.parseColor("#245C3B"), dp(1), 99));
            }
            btnCameraToggle.setText("Stop Camera");
            btnCameraToggle.setBackground(roundRect(COL_RED, 0, 0, 14));
        } else {
            tvCameraState.setText("Continuity Camera");
            if (tvCameraBadge != null) {
                tvCameraBadge.setText("Standby");
                tvCameraBadge.setTextColor(COL_TEXT_SUB);
                tvCameraBadge.setBackground(roundRect(COL_CARD_ELEV, COL_BORDER, dp(1), 99));
            }
            btnCameraToggle.setText("Start Camera");
            btnCameraToggle.setBackground(roundRect(COL_GREEN, 0, 0, 14));
        }
        if (btnTorchToggle != null) {
            btnTorchToggle.setText(torch ? "Flashlight On" : "Flashlight Off");
            btnTorchToggle.setBackground(roundRect(torch ? COL_ORANGE : COL_CARD_ELEV, COL_BORDER, dp(1), 14));
        }
    }

    @Override
    public void onScreenShareStateChanged(boolean sharing) {
        if (tvScreenState == null) return;
        if (sharing) {
            tvScreenState.setText("Screen Sharing Live");
            if (tvScreenBadge != null) {
                tvScreenBadge.setText("● LIVE");
                tvScreenBadge.setTextColor(COL_GREEN);
                tvScreenBadge.setBackground(roundRect(Color.parseColor("#142E1F"), Color.parseColor("#245C3B"), dp(1), 99));
            }
            if (btnScreenToggle != null) {
                btnScreenToggle.setText("Stop Screen Sharing");
                btnScreenToggle.setBackground(roundRect(COL_RED, 0, 0, 14));
            }
        } else {
            tvScreenState.setText("Phone Screen Mirror");
            if (tvScreenBadge != null) {
                tvScreenBadge.setText("Standby");
                tvScreenBadge.setTextColor(COL_TEXT_SUB);
                tvScreenBadge.setBackground(roundRect(COL_CARD_ELEV, COL_BORDER, dp(1), 99));
            }
            if (btnScreenToggle != null) {
                btnScreenToggle.setText("Start Screen Sharing");
                btnScreenToggle.setBackground(gradientRect(COL_BLUE, COL_INDIGO, 14));
            }
        }
    }

    // -----------------------------------------------------------------------
    // UI Helpers
    // -----------------------------------------------------------------------

    private int dp(float v) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, v, getResources().getDisplayMetrics()));
    }

    private GradientDrawable roundRect(int fillColor, int strokeColor, int strokePx, float radiusDp) {
        GradientDrawable gd = new GradientDrawable();
        gd.setColor(fillColor);
        gd.setCornerRadius(dp(radiusDp));
        if (strokePx > 0) gd.setStroke(strokePx, strokeColor);
        return gd;
    }

    private GradientDrawable circleDrawable(int fillColor) {
        GradientDrawable gd = new GradientDrawable();
        gd.setShape(GradientDrawable.OVAL);
        gd.setColor(fillColor);
        return gd;
    }

    private GradientDrawable gradientRect(int c1, int c2, float radiusDp) {
        GradientDrawable gd = new GradientDrawable(
                GradientDrawable.Orientation.TL_BR, new int[]{c1, c2});
        gd.setCornerRadius(dp(radiusDp));
        return gd;
    }

    private LinearLayout makeMacCard() {
        LinearLayout card = new LinearLayout(this);
        card.setOrientation(LinearLayout.VERTICAL);
        card.setBackground(roundRect(COL_CARD, COL_BORDER, dp(1), 20));
        int p = dp(18);
        card.setPadding(p, p, p, p);
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        lp.bottomMargin = dp(14);
        card.setLayoutParams(lp);
        return card;
    }

    private TextView makeButton(String text, int bgColor, float radiusDp, View.OnClickListener listener) {
        TextView btn = new TextView(this);
        btn.setText(text);
        btn.setTextColor(Color.WHITE);
        btn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 14);
        btn.setTypeface(Typeface.DEFAULT_BOLD);
        btn.setGravity(Gravity.CENTER);
        btn.setPadding(dp(16), dp(12), dp(16), dp(12));
        btn.setBackground(roundRect(bgColor, COL_BORDER, dp(1), radiusDp));
        btn.setOnClickListener(v -> {
            hapticTick();
            if (listener != null) listener.onClick(v);
        });
        return btn;
    }

    private void hapticTick() {
        try {
            Vibrator vib = (Vibrator) getSystemService(Context.VIBRATOR_SERVICE);
            if (vib != null && vib.hasVibrator()) {
                vib.vibrate(VibrationEffect.createOneShot(14, VibrationEffect.DEFAULT_AMPLITUDE));
            }
        } catch (Exception ignored) {}
    }

    // -----------------------------------------------------------------------
    // Build Root macOS Window UI & Segmented Control
    // -----------------------------------------------------------------------

    private void buildRootUi() {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(COL_BG);

        // macOS Window Titlebar with Traffic Light Dots
        LinearLayout header = new LinearLayout(this);
        header.setOrientation(LinearLayout.HORIZONTAL);
        header.setGravity(Gravity.CENTER_VERTICAL);
        header.setPadding(dp(16), dp(14), dp(16), dp(12));
        header.setBackgroundColor(COL_HEADER);

        // Traffic lights (Red, Yellow, Green)
        LinearLayout trafficBox = new LinearLayout(this);
        trafficBox.setOrientation(LinearLayout.HORIZONTAL);
        trafficBox.setGravity(Gravity.CENTER_VERTICAL);
        int[] dotColors = {
            Color.parseColor("#FF5F57"),
            Color.parseColor("#FEBC2E"),
            Color.parseColor("#28C840")
        };
        for (int i = 0; i < 3; i++) {
            View dot = new View(this);
            dot.setBackground(circleDrawable(dotColors[i]));
            LinearLayout.LayoutParams dlp = new LinearLayout.LayoutParams(dp(11), dp(11));
            dlp.rightMargin = dp(7);
            trafficBox.addView(dot, dlp);
        }
        LinearLayout.LayoutParams tlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        tlp.rightMargin = dp(10);
        header.addView(trafficBox, tlp);

        // Center Title & Subtitle
        LinearLayout titleCol = new LinearLayout(this);
        titleCol.setOrientation(LinearLayout.VERTICAL);
        TextView tvTitle = new TextView(this);
        tvTitle.setText("Aura Connect");
        tvTitle.setTextColor(Color.WHITE);
        tvTitle.setTextSize(TypedValue.COMPLEX_UNIT_SP, 17);
        tvTitle.setTypeface(Typeface.DEFAULT_BOLD);

        tvServerSub = new TextView(this);
        tvServerSub.setText("macOS Continuity Suite");
        tvServerSub.setTextColor(COL_TEXT_SUB);
        tvServerSub.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);

        titleCol.addView(tvTitle);
        titleCol.addView(tvServerSub);
        header.addView(titleCol, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        // Status Pill
        tvStatusPill = new TextView(this);
        tvStatusPill.setText("●  Searching");
        tvStatusPill.setTextColor(COL_ORANGE);
        tvStatusPill.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        tvStatusPill.setTypeface(Typeface.DEFAULT_BOLD);
        tvStatusPill.setPadding(dp(12), dp(6), dp(12), dp(6));
        tvStatusPill.setBackground(roundRect(Color.parseColor("#2D2314"), Color.parseColor("#5C4318"), dp(1), 99));
        tvStatusPill.setOnClickListener(v -> switchTab(0));
        header.addView(tvStatusPill);

        root.addView(header);

        // Top Segmented Control Bar (macOS Sonoma System Settings style)
        LinearLayout segOuter = new LinearLayout(this);
        segOuter.setOrientation(LinearLayout.VERTICAL);
        segOuter.setBackgroundColor(COL_HEADER);
        segOuter.setPadding(dp(14), dp(2), dp(14), dp(12));

        LinearLayout segTrack = new LinearLayout(this);
        segTrack.setOrientation(LinearLayout.HORIZONTAL);
        segTrack.setBackground(roundRect(Color.parseColor("#0B0C10"), COL_BORDER, dp(1), 13));
        int sp = dp(3);
        segTrack.setPadding(sp, sp, sp, sp);

        String[] labels = {"AirDrop", "Trackpad", "Camera", "Screen", "Cmds"};
        for (int i = 0; i < 5; i++) {
            final int idx = i;
            TextView tb = new TextView(this);
            tb.setText(labels[i]);
            tb.setGravity(Gravity.CENTER);
            tb.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
            tb.setTypeface(Typeface.DEFAULT_BOLD);
            tb.setPadding(dp(4), dp(8), dp(4), dp(8));
            tb.setOnClickListener(v -> {
                hapticTick();
                switchTab(idx);
            });
            tabButtons[i] = tb;
            segTrack.addView(tb, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        }
        segOuter.addView(segTrack);
        root.addView(segOuter);

        // Hairline divider
        View div = new View(this);
        div.setBackgroundColor(COL_BORDER);
        root.addView(div, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(1)));

        // Content stack
        contentContainer = new FrameLayout(this);
        root.addView(contentContainer, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f));

        tabPages[0] = buildAirDropTab();
        tabPages[1] = buildTrackpadTab();
        tabPages[2] = buildCameraTab();
        tabPages[3] = buildScreenTab();
        tabPages[4] = buildCommandsTab();

        for (int i = 0; i < 5; i++) {
            contentContainer.addView(tabPages[i]);
        }

        setContentView(root);
        switchTab(0);
        attachDragListener(root);
    }

    private void attachDragListener(View target) {
        if (target == null) return;
        target.setOnDragListener((v, event) -> {
            switch (event.getAction()) {
                case DragEvent.ACTION_DRAG_STARTED:
                    if (currentTab != 0) switchTab(0);
                    setDropZoneHighlight(1);
                    return true;
                case DragEvent.ACTION_DRAG_ENTERED:
                    hapticTick();
                    setDropZoneHighlight(2);
                    return true;
                case DragEvent.ACTION_DRAG_LOCATION:
                    return true;
                case DragEvent.ACTION_DRAG_EXITED:
                    setDropZoneHighlight(1);
                    return true;
                case DragEvent.ACTION_DROP:
                    setDropZoneHighlight(0);
                    handleAirDropDragEvent(event);
                    return true;
                case DragEvent.ACTION_DRAG_ENDED:
                    setDropZoneHighlight(0);
                    return true;
                default:
                    return false;
            }
        });
    }

    private void setDropZoneHighlight(int level) {
        if (airDropDropZone == null) return;
        if (level == 2) {
            airDropDropZone.setBackground(roundRect(Color.parseColor("#18365A"), COL_GREEN, dp(2), 18));
            if (tvDropZoneTitle != null) tvDropZoneTitle.setText("Release to AirDrop to PC!");
            if (tvDropZoneSub != null) tvDropZoneSub.setText("Files will appear in AuraDE Clipboard → Shared");
        } else if (level == 1) {
            airDropDropZone.setBackground(roundRect(Color.parseColor("#132540"), COL_BLUE, dp(2), 18));
            if (tvDropZoneTitle != null) tvDropZoneTitle.setText("Drop files here to AirDrop");
            if (tvDropZoneSub != null) tvDropZoneSub.setText("Release anywhere in this zone");
        } else {
            airDropDropZone.setBackground(roundRect(COL_BG, COL_BORDER, dp(1.5f), 18));
            if (tvDropZoneTitle != null) tvDropZoneTitle.setText("Drag & Drop Files Here");
            if (tvDropZoneSub != null) tvDropZoneSub.setText("Long-press & drag from Files or Gallery · or tap to pick");
        }
    }

    private void handleAirDropDragEvent(DragEvent event) {
        ClipData clip = event.getClipData();
        if (clip == null || clip.getItemCount() == 0) return;

        DragAndDropPermissions perms = null;
        try {
            perms = requestDragAndDropPermissions(event);
        } catch (Exception ignored) {}

        List<Uri> uris = new ArrayList<>();
        String draggedText = null;
        for (int i = 0; i < clip.getItemCount(); i++) {
            ClipData.Item item = clip.getItemAt(i);
            if (item == null) continue;
            if (item.getUri() != null) {
                uris.add(item.getUri());
            } else if (item.getText() != null && draggedText == null) {
                draggedText = item.getText().toString();
            }
        }

        if (!uris.isEmpty()) {
            hapticTick();
            final DragAndDropPermissions finalPerms = perms;
            final AtomicInteger remaining = new AtomicInteger(uris.size());
            Runnable onDone = () -> {
                if (remaining.decrementAndGet() <= 0 && finalPerms != null) {
                    uiHandler.post(() -> {
                        try { finalPerms.release(); } catch (Exception ignored) {}
                    });
                }
            };
            for (int i = 0; i < uris.size(); i++) {
                uploadFileToPc(uris.get(i), i + 1, uris.size(), onDone);
            }
            return;
        }

        if (perms != null) {
            try { perms.release(); } catch (Exception ignored) {}
        }

        if (draggedText != null && !draggedText.isEmpty()) {
            AuraConnectService svc = AuraConnectService.getInstance();
            if (svc != null && svc.isConnected) {
                try {
                    JSONObject pkt = new JSONObject();
                    pkt.put("type", "clipboard");
                    pkt.put("text", draggedText);
                    svc.sendTcpJson(pkt.toString());
                    hapticTick();
                    if (tvTransferStatus != null) {
                        tvTransferStatus.setText("✓ Sent text to PC Clipboard");
                    }
                } catch (Exception ignored) {}
            }
        }
    }

    private void switchTab(int idx) {
        currentTab = idx;
        for (int i = 0; i < 5; i++) {
            tabPages[i].setVisibility(i == idx ? View.VISIBLE : View.GONE);
            if (i == idx) {
                tabButtons[i].setTextColor(Color.WHITE);
                tabButtons[i].setBackground(roundRect(COL_BLUE, 0, 0, 10));
            } else {
                tabButtons[i].setTextColor(COL_TEXT_SUB);
                tabButtons[i].setBackground(null);
            }
        }
        AuraConnectService svc = AuraConnectService.getInstance();
        if (idx == 4 && svc != null) {
            svc.sendTcpJson("{\"type\":\"get_commands\",\"device_id\":\"" + svc.deviceId + "\"}");
        }
    }

    // -----------------------------------------------------------------------
    // Tab 0: AirDrop & Connection Setup (macOS Continuity Design)
    // -----------------------------------------------------------------------

    private View buildAirDropTab() {
        ScrollView sv = new ScrollView(this);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int p = dp(16);
        box.setPadding(p, p, p, p);

        // 1. AirDrop Hero Card with Concentric Radar Rings
        LinearLayout dropCard = makeMacCard();
        dropCard.setGravity(Gravity.CENTER_HORIZONTAL);

        AirDropRadarView radar = new AirDropRadarView(this);
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(dp(96), dp(96));
        rlp.bottomMargin = dp(8);
        dropCard.addView(radar, rlp);

        TextView at = new TextView(this);
        at.setText("AirDrop");
        at.setTextColor(Color.WHITE);
        at.setTextSize(TypedValue.COMPLEX_UNIT_SP, 20);
        at.setTypeface(Typeface.DEFAULT_BOLD);
        at.setGravity(Gravity.CENTER);
        dropCard.addView(at);

        TextView as = new TextView(this);
        as.setText("Drag files from Android Files / Gallery straight into the zone below, or tap to pick.");
        as.setTextColor(COL_TEXT_SUB);
        as.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        as.setGravity(Gravity.CENTER);
        as.setPadding(dp(8), dp(4), dp(8), dp(14));
        dropCard.addView(as);

        // Dedicated Drag & Drop AirDrop Zone (also clickable to pick multiple files)
        airDropDropZone = new LinearLayout(this);
        airDropDropZone.setOrientation(LinearLayout.VERTICAL);
        airDropDropZone.setGravity(Gravity.CENTER);
        airDropDropZone.setMinimumHeight(dp(116));
        airDropDropZone.setPadding(dp(16), dp(20), dp(16), dp(20));
        airDropDropZone.setBackground(roundRect(COL_BG, COL_BORDER, dp(1.5f), 18));
        LinearLayout.LayoutParams dzLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        dzLp.bottomMargin = dp(12);
        airDropDropZone.setLayoutParams(dzLp);

        TextView tvDzIcon = new TextView(this);
        tvDzIcon.setText("⬇  ⬆");
        tvDzIcon.setTextColor(COL_BLUE);
        tvDzIcon.setTextSize(TypedValue.COMPLEX_UNIT_SP, 22);
        tvDzIcon.setTypeface(Typeface.DEFAULT_BOLD);
        tvDzIcon.setGravity(Gravity.CENTER);
        airDropDropZone.addView(tvDzIcon);

        tvDropZoneTitle = new TextView(this);
        tvDropZoneTitle.setText("Drag & Drop Files Here");
        tvDropZoneTitle.setTextColor(Color.WHITE);
        tvDropZoneTitle.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
        tvDropZoneTitle.setTypeface(Typeface.DEFAULT_BOLD);
        tvDropZoneTitle.setGravity(Gravity.CENTER);
        tvDropZoneTitle.setPadding(0, dp(6), 0, dp(3));
        airDropDropZone.addView(tvDropZoneTitle);

        tvDropZoneSub = new TextView(this);
        tvDropZoneSub.setText("Long-press & drag from Files or Gallery · or tap to pick");
        tvDropZoneSub.setTextColor(COL_TEXT_SUB);
        tvDropZoneSub.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        tvDropZoneSub.setGravity(Gravity.CENTER);
        airDropDropZone.addView(tvDropZoneSub);

        View.OnClickListener pickFilesListener = v -> {
            hapticTick();
            Intent intent = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            intent.addCategory(Intent.CATEGORY_OPENABLE);
            intent.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
            intent.setType("*/*");
            startActivityForResult(intent, REQ_PICK_FILE);
        };
        airDropDropZone.setOnClickListener(pickFilesListener);
        attachDragListener(airDropDropZone);
        dropCard.addView(airDropDropZone);

        TextView btnSendFile = makeButton("⬆   Select File or Photo to AirDrop", COL_BLUE, 14, pickFilesListener);
        btnSendFile.setBackground(gradientRect(COL_BLUE, COL_INDIGO, 14));
        btnSendFile.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        dropCard.addView(btnSendFile);

        progressTransfer = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        progressTransfer.setMax(100);
        progressTransfer.setProgress(0);
        progressTransfer.setVisibility(View.GONE);
        LinearLayout.LayoutParams plp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        plp.topMargin = dp(12);
        dropCard.addView(progressTransfer, plp);

        tvTransferStatus = new TextView(this);
        tvTransferStatus.setText("Discoverable by your PC • Auto-saves to Downloads");
        tvTransferStatus.setTextColor(COL_TEXT_SUB);
        tvTransferStatus.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        tvTransferStatus.setGravity(Gravity.CENTER);
        tvTransferStatus.setPadding(0, dp(10), 0, 0);
        dropCard.addView(tvTransferStatus);
        box.addView(dropCard);

        // 2. Desktop Link Card
        LinearLayout connCard = makeMacCard();
        TextView ct = new TextView(this);
        ct.setText("Desktop Connection");
        ct.setTextColor(Color.WHITE);
        ct.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        ct.setTypeface(Typeface.DEFAULT_BOLD);
        connCard.addView(ct);

        TextView cs = new TextView(this);
        cs.setText("Automatically links on your local network and stays active in the background.");
        cs.setTextColor(COL_TEXT_SUB);
        cs.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        cs.setPadding(0, dp(4), 0, dp(12));
        connCard.addView(cs);

        LinearLayout ipRow = new LinearLayout(this);
        ipRow.setOrientation(LinearLayout.HORIZONTAL);
        SharedPreferences prefs = getSharedPreferences("aura_connect_prefs", MODE_PRIVATE);
        etServerIp = new EditText(this);
        etServerIp.setHint("Host IP (e.g. 192.168.0.103)");
        etServerIp.setHintTextColor(COL_TEXT_SUB);
        etServerIp.setTextColor(Color.WHITE);
        etServerIp.setSingleLine(true);
        etServerIp.setText(prefs.getString("last_server_ip", "192.168.0.103"));
        etServerIp.setPadding(dp(14), dp(10), dp(14), dp(10));
        etServerIp.setBackground(roundRect(COL_BG, COL_BORDER, dp(1), 12));
        LinearLayout.LayoutParams elp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        elp.rightMargin = dp(8);
        ipRow.addView(etServerIp, elp);

        TextView btnConnect = makeButton("Link PC", COL_BLUE, 12, v -> {
            String ip = etServerIp.getText().toString().trim();
            AuraConnectService svc = AuraConnectService.getInstance();
            if (svc != null) {
                svc.setTargetServerIp(ip);
                Toast.makeText(this, "Connecting to " + ip + "…", Toast.LENGTH_SHORT).show();
            }
        });
        ipRow.addView(btnConnect);
        connCard.addView(ipRow);

        TextView btnBluetooth = makeButton("🔵  Link via Bluetooth", COL_CARD_ELEV, 12, v -> showBluetoothPicker());
        LinearLayout.LayoutParams btLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        btLp.topMargin = dp(10);
        connCard.addView(btnBluetooth, btLp);

        TextView btHint = new TextView(this);
        btHint.setText("No Wi-Fi? Pair this phone with your PC in Bluetooth settings first, then pick the PC here. "
                + "Mouse, keyboard, commands, camera and AirDrop file transfer all work over Bluetooth.");
        btHint.setTextColor(COL_TEXT_SUB);
        btHint.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        btHint.setPadding(0, dp(6), 0, 0);
        connCard.addView(btHint);

        PowerManager pm = (PowerManager) getSystemService(Context.POWER_SERVICE);
        if (pm != null && !pm.isIgnoringBatteryOptimizations(getPackageName())) {
            TextView btnBgOpt = makeButton("⚡ Keep Connected in Background", COL_CARD_ELEV, 12, v -> {
                try {
                    Intent i = new Intent(Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS);
                    i.setData(Uri.parse("package:" + getPackageName()));
                    startActivity(i);
                } catch (Exception ignored) {}
            });
            LinearLayout.LayoutParams bgLp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            bgLp.topMargin = dp(10);
            connCard.addView(btnBgOpt, bgLp);
        }

        box.addView(connCard);

        // 3. Incoming Files Card
        LinearLayout incCard = makeMacCard();
        TextView it = new TextView(this);
        it.setText("Received via AirDrop");
        it.setTextColor(Color.WHITE);
        it.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        it.setTypeface(Typeface.DEFAULT_BOLD);
        incCard.addView(it);

        incomingFilesBox = new LinearLayout(this);
        incomingFilesBox.setOrientation(LinearLayout.VERTICAL);
        incomingFilesBox.setPadding(0, dp(8), 0, 0);

        TextView emptyInc = new TextView(this);
        emptyInc.setText("Files dropped into Aura Connect on your computer appear here and in your Downloads folder.");
        emptyInc.setTextColor(COL_TEXT_SUB);
        emptyInc.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        incomingFilesBox.addView(emptyInc);

        incCard.addView(incomingFilesBox);
        box.addView(incCard);

        sv.addView(box);
        return sv;
    }

    private class AirDropRadarView extends View {
        private final Paint ringPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint centerPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint dotPaint = new Paint(Paint.ANTI_ALIAS_FLAG);

        public AirDropRadarView(Context ctx) {
            super(ctx);
            ringPaint.setStyle(Paint.Style.STROKE);
            ringPaint.setStrokeWidth(dp(1.8f));
            ringPaint.setColor(COL_BLUE);

            centerPaint.setStyle(Paint.Style.FILL);
            centerPaint.setColor(COL_BLUE);

            dotPaint.setStyle(Paint.Style.FILL);
            dotPaint.setColor(Color.WHITE);
        }

        @Override
        protected void onDraw(Canvas canvas) {
            super.onDraw(canvas);
            float cx = getWidth() / 2f;
            float cy = getHeight() / 2f;
            float maxR = Math.min(cx, cy) - dp(4);

            ringPaint.setAlpha(55);
            canvas.drawCircle(cx, cy, maxR, ringPaint);
            ringPaint.setAlpha(110);
            canvas.drawCircle(cx, cy, maxR * 0.72f, ringPaint);
            ringPaint.setAlpha(180);
            canvas.drawCircle(cx, cy, maxR * 0.46f, ringPaint);

            canvas.drawCircle(cx, cy, dp(14), centerPaint);
            canvas.drawCircle(cx, cy, dp(5), dotPaint);
        }
    }

    // -----------------------------------------------------------------------
    // Tab 1: macOS Magic Trackpad & Remote Keyboard
    // -----------------------------------------------------------------------

    private View buildTrackpadTab() {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int p = dp(16);
        box.setPadding(p, p, p, p);

        // Full-size Aluminum-Dark Magic Trackpad Surface
        TrackpadSurfaceView pad = new TrackpadSurfaceView(this);
        LinearLayout.LayoutParams padLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f);
        padLp.bottomMargin = dp(12);
        box.addView(pad, padLp);

        // Left Click / Drag Lock / Secondary Click Row
        box.setMotionEventSplittingEnabled(true);
        LinearLayout btnRow = new LinearLayout(this);
        btnRow.setOrientation(LinearLayout.HORIZONTAL);
        btnRow.setMotionEventSplittingEnabled(true);
        LinearLayout.LayoutParams rlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        rlp.bottomMargin = dp(12);
        btnRow.setLayoutParams(rlp);

        TextView btnLeft = makeHoldMouseButton("Left Click", "left");
        btnDragLock = makeButton("Drag Lock", COL_CARD, 14, v -> {
            dragLocked = !dragLocked;
            sendMouseClick("left", dragLocked ? "down" : "up");
            btnDragLock.setBackground(roundRect(
                    dragLocked ? COL_BLUE : COL_CARD,
                    COL_BORDER, dp(1), 14));
        });
        TextView btnRight = makeHoldMouseButton("Right Click", "right");

        LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        blp.rightMargin = dp(8);
        btnRow.addView(btnLeft, blp);
        btnRow.addView(btnDragLock, blp);
        btnRow.addView(btnRight, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        box.addView(btnRow);

        // macOS Function / Shortcut Keys Row
        HorizontalScrollView hsv = new HorizontalScrollView(this);
        hsv.setHorizontalScrollBarEnabled(false);
        LinearLayout keysRow = new LinearLayout(this);
        keysRow.setOrientation(LinearLayout.HORIZONTAL);
        String[][] specialKeys = {
            {"esc", "escape"}, {"tab", "tab"}, {"⌘ cmd", "super"},
            {"⌫", "backspace"}, {"⏎ return", "enter"}, {"space", "space"},
            {"◀", "left"}, {"▲", "up"}, {"▼", "down"}, {"▶", "right"}
        };
        for (String[] kv : specialKeys) {
            TextView kb = makeButton(kv[0], COL_CARD, 10, v -> sendKeyInput(kv[1], null));
            kb.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
            kb.setPadding(dp(14), dp(9), dp(14), dp(9));
            LinearLayout.LayoutParams klp = new LinearLayout.LayoutParams(
                    ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
            klp.rightMargin = dp(6);
            keysRow.addView(kb, klp);
        }
        hsv.addView(keysRow);
        LinearLayout.LayoutParams hlp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        hlp.bottomMargin = dp(10);
        box.addView(hsv, hlp);

        // Remote Keyboard Input Bar
        LinearLayout kbdRow = new LinearLayout(this);
        kbdRow.setOrientation(LinearLayout.HORIZONTAL);
        etRemoteKeyboard = new EditText(this);
        etRemoteKeyboard.setHint("Type on PC keyboard…");
        etRemoteKeyboard.setHintTextColor(COL_TEXT_SUB);
        etRemoteKeyboard.setTextColor(Color.WHITE);
        etRemoteKeyboard.setSingleLine(true);
        etRemoteKeyboard.setPadding(dp(14), dp(11), dp(14), dp(11));
        etRemoteKeyboard.setBackground(roundRect(COL_CARD, COL_BORDER, dp(1), 14));
        LinearLayout.LayoutParams teklp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        teklp.rightMargin = dp(8);
        kbdRow.addView(etRemoteKeyboard, teklp);

        TextView btnSendText = makeButton("Send", COL_BLUE, 14, v -> {
            String txt = etRemoteKeyboard.getText().toString();
            if (!txt.isEmpty()) {
                sendKeyInput(null, txt);
                etRemoteKeyboard.setText("");
            }
        });
        kbdRow.addView(btnSendText);
        box.addView(kbdRow);

        return box;
    }

    private void sendMouseMove(float dx, float dy) {
        AuraConnectService svc = AuraConnectService.getInstance();
        if (svc != null) {
            svc.sendMouseMove(dx, dy);
        }
    }

    private void sendTrackpadGesture(String gesture) {
        AuraConnectService svc = AuraConnectService.getInstance();
        if (svc != null) {
            svc.sendTcpJson("{\"type\":\"trackpad_gesture\",\"gesture\":\"" + gesture + "\"}");
        }
    }

    private TextView makeHoldMouseButton(String text, String buttonName) {
        TextView btn = makeButton(text, COL_CARD, 14, null);
        final boolean[] isHeld = {false};
        btn.setOnTouchListener((v, ev) -> {
            int act = ev.getActionMasked();
            if (act == MotionEvent.ACTION_DOWN) {
                if (!isHeld[0]) {
                    isHeld[0] = true;
                    hapticTick();
                    btn.setBackground(roundRect(COL_BLUE, COL_BORDER, dp(1), 14));
                    sendMouseClick(buttonName, "down");
                }
                return true;
            } else if (act == MotionEvent.ACTION_UP || act == MotionEvent.ACTION_CANCEL) {
                if (isHeld[0]) {
                    isHeld[0] = false;
                    btn.setBackground(roundRect(COL_CARD, COL_BORDER, dp(1), 14));
                    sendMouseClick(buttonName, "up");
                }
                return true;
            }
            return true;
        });
        return btn;
    }

    private void sendMouseClick(String button, String action) {
        AuraConnectService svc = AuraConnectService.getInstance();
        if (svc != null) {
            svc.sendTcpJson("{\"type\":\"mouse_click\",\"button\":\"" + button + "\",\"action\":\"" + action + "\"}");
        }
    }

    private void sendMouseScroll(float dx, float dy) {
        AuraConnectService svc = AuraConnectService.getInstance();
        if (svc != null) {
            svc.sendMouseScroll(dx, dy);
        }
    }

    private void sendKeyInput(String key, String text) {
        AuraConnectService svc = AuraConnectService.getInstance();
        if (svc == null) return;
        try {
            JSONObject o = new JSONObject();
            o.put("type", "key_input");
            if (key != null) o.put("key", key);
            if (text != null) o.put("text", text);
            svc.sendTcpJson(o.toString());
        } catch (Exception ignored) {}
    }

    private class TrackpadSurfaceView extends View {
        private final Paint titlePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint subPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint glowPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint ringPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private float lastX, lastY;
        private float downX, downY;
        private float threeFingerStartX, threeFingerStartY;
        private boolean threeFingerTriggered = false;
        private long downTime;
        private long lastSingleTapMs = 0;
        private float lastSingleTapX = -1, lastSingleTapY = -1;
        private boolean tapDragActive = false;
        private int activePointerId = MotionEvent.INVALID_POINTER_ID;
        private float smoothDx = 0f, smoothDy = 0f;
        private int maxPointers = 0;
        private float touchX = -1, touchY = -1;

        public TrackpadSurfaceView(Context ctx) {
            super(ctx);
            setBackground(roundRect(COL_CARD, COL_BORDER, dp(1.5f), 24));

            titlePaint.setColor(Color.parseColor("#5C6278"));
            titlePaint.setTextSize(dp(15));
            titlePaint.setTypeface(Typeface.DEFAULT_BOLD);
            titlePaint.setTextAlign(Paint.Align.CENTER);

            subPaint.setColor(Color.parseColor("#464B5E"));
            subPaint.setTextSize(dp(11.5f));
            subPaint.setTextAlign(Paint.Align.CENTER);

            glowPaint.setStyle(Paint.Style.FILL);
            glowPaint.setColor(Color.parseColor("#280A84FF"));

            ringPaint.setStyle(Paint.Style.STROKE);
            ringPaint.setStrokeWidth(dp(1.5f));
            ringPaint.setColor(Color.parseColor("#880A84FF"));
        }

        @Override
        protected void onDraw(Canvas canvas) {
            super.onDraw(canvas);
            float cx = getWidth() / 2f;
            float cy = getHeight() / 2f;
            canvas.drawText("Magic Trackpad", cx, cy - dp(14), titlePaint);
            canvas.drawText("1 Finger: Move & Click   •   2 Fingers: Scroll & Right Click", cx, cy + dp(8), subPaint);
            canvas.drawText("3 Fingers: Up (Mission Control) • Down (Exposé) • L/R (Spaces)", cx, cy + dp(26), subPaint);
            if (touchX >= 0 && touchY >= 0) {
                canvas.drawCircle(touchX, touchY, dp(30), glowPaint);
                canvas.drawCircle(touchX, touchY, dp(16), ringPaint);
            }
        }

        @Override
        public boolean onTouchEvent(MotionEvent ev) {
            int action = ev.getActionMasked();
            int count = ev.getPointerCount();

            switch (action) {
                case MotionEvent.ACTION_DOWN:
                    activePointerId = ev.getPointerId(0);
                    lastX = ev.getX(0);
                    lastY = ev.getY(0);
                    downX = lastX;
                    downY = lastY;
                    touchX = lastX;
                    touchY = lastY;
                    smoothDx = 0f;
                    smoothDy = 0f;
                    downTime = System.currentTimeMillis();
                    maxPointers = 1;
                    threeFingerTriggered = false;
                    tapDragActive = false;
                    if (!dragLocked && (downTime - lastSingleTapMs) < 260 &&
                        Math.hypot(lastX - lastSingleTapX, lastY - lastSingleTapY) < dp(42)) {
                        tapDragActive = true;
                        lastSingleTapMs = 0;
                        hapticTick();
                        sendMouseClick("left", "down");
                    }
                    invalidate();
                    return true;

                case MotionEvent.ACTION_POINTER_DOWN:
                    maxPointers = Math.max(maxPointers, count);
                    smoothDx = 0f;
                    smoothDy = 0f;
                    if (count == 2) {
                        lastX = (ev.getX(0) + ev.getX(1)) * 0.5f;
                        lastY = (ev.getY(0) + ev.getY(1)) * 0.5f;
                    } else if (count >= 3) {
                        threeFingerStartX = (ev.getX(0) + ev.getX(1) + ev.getX(2)) / 3f;
                        threeFingerStartY = (ev.getY(0) + ev.getY(1) + ev.getY(2)) / 3f;
                        threeFingerTriggered = false;
                    }
                    return true;

                case MotionEvent.ACTION_POINTER_UP: {
                    int upIdx = ev.getActionIndex();
                    int upId = ev.getPointerId(upIdx);
                    if (upId == activePointerId) {
                        int newIdx = (upIdx == 0) ? 1 : 0;
                        if (newIdx < ev.getPointerCount()) {
                            activePointerId = ev.getPointerId(newIdx);
                            lastX = ev.getX(newIdx);
                            lastY = ev.getY(newIdx);
                        }
                    }
                    smoothDx = 0f;
                    smoothDy = 0f;
                    return true;
                }

                case MotionEvent.ACTION_MOVE:
                    if (count == 1 && maxPointers == 1) {
                        int pIdx = ev.findPointerIndex(activePointerId);
                        if (pIdx < 0) pIdx = 0;
                        float x = ev.getX(pIdx);
                        float y = ev.getY(pIdx);
                        float dx = x - lastX;
                        float dy = y - lastY;
                        float mag = (float) Math.hypot(dx, dy);

                        // Ignore capacitive touchscreen noise while finger is held still
                        float deadzone = dp(0.9f);
                        if (mag < deadzone) {
                            smoothDx *= 0.5f;
                            smoothDy *= 0.5f;
                            return true;
                        }

                        // Clamp single-frame spikes from digitizer glitches
                        if (mag > dp(110)) {
                            lastX = x;
                            lastY = y;
                            smoothDx = 0f;
                            smoothDy = 0f;
                            return true;
                        }

                        lastX = x;
                        lastY = y;
                        touchX = x;
                        touchY = y;

                        // Light adaptive smoothing for slow precision movement, 1:1 for fast swipes
                        float alpha = (mag < dp(4f)) ? 0.55f : 0.85f;
                        smoothDx = smoothDx * (1f - alpha) + dx * alpha;
                        smoothDy = smoothDy * (1f - alpha) + dy * alpha;
                        sendMouseMove(smoothDx * 1.35f, smoothDy * 1.35f);
                        invalidate();
                    } else if (count == 2 && maxPointers == 2) {
                        float cx = (ev.getX(0) + ev.getX(1)) * 0.5f;
                        float cy = (ev.getY(0) + ev.getY(1)) * 0.5f;
                        float dx = cx - lastX;
                        float dy = cy - lastY;
                        lastX = cx;
                        lastY = cy;
                        if (Math.abs(dx) > 0.4f || Math.abs(dy) > 0.4f) {
                            sendMouseScroll(dx * 0.25f, dy * 0.25f);
                        }
                    } else if (count >= 3 && !threeFingerTriggered) {
                        float cx = (ev.getX(0) + ev.getX(1) + ev.getX(2)) / 3f;
                        float cy = (ev.getY(0) + ev.getY(1) + ev.getY(2)) / 3f;
                        float totalDx = cx - threeFingerStartX;
                        float totalDy = cy - threeFingerStartY;
                        if (Math.hypot(totalDx, totalDy) > dp(42)) {
                            threeFingerTriggered = true;
                            hapticTick();
                            String gesture;
                            if (Math.abs(totalDy) >= Math.abs(totalDx)) {
                                gesture = totalDy < 0 ? "swipe_up_3" : "swipe_down_3";
                            } else {
                                gesture = totalDx < 0 ? "swipe_left_3" : "swipe_right_3";
                            }
                            sendTrackpadGesture(gesture);
                        }
                    }
                    return true;

                case MotionEvent.ACTION_UP:
                case MotionEvent.ACTION_CANCEL:
                    touchX = -1;
                    touchY = -1;
                    invalidate();
                    if (tapDragActive) {
                        tapDragActive = false;
                        sendMouseClick("left", "up");
                    } else {
                        long now = System.currentTimeMillis();
                        long dt = now - downTime;
                        float dist = (float) Math.hypot(ev.getX() - downX, ev.getY() - downY);
                        if (dt < 240 && dist < dp(14) && maxPointers <= 2) {
                            hapticTick();
                            if (maxPointers == 1) {
                                sendMouseClick("left", "click");
                                lastSingleTapMs = now;
                                lastSingleTapX = downX;
                                lastSingleTapY = downY;
                            } else if (maxPointers == 2) {
                                sendMouseClick("right", "click");
                                lastSingleTapMs = 0;
                            }
                        }
                    }
                    maxPointers = 0;
                    threeFingerTriggered = false;
                    return true;
            }
            return super.onTouchEvent(ev);
        }
    }

    // -----------------------------------------------------------------------
    // Tab 2: Continuity Camera
    // -----------------------------------------------------------------------

    private View buildCameraTab() {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int p = dp(16);
        box.setPadding(p, p, p, p);

        LinearLayout hdrCard = makeMacCard();
        LinearLayout topRow = new LinearLayout(this);
        topRow.setOrientation(LinearLayout.HORIZONTAL);
        topRow.setGravity(Gravity.CENTER_VERTICAL);

        tvCameraState = new TextView(this);
        tvCameraState.setText("Continuity Camera");
        tvCameraState.setTextColor(Color.WHITE);
        tvCameraState.setTextSize(TypedValue.COMPLEX_UNIT_SP, 17);
        tvCameraState.setTypeface(Typeface.DEFAULT_BOLD);
        topRow.addView(tvCameraState, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        tvCameraBadge = new TextView(this);
        tvCameraBadge.setText("Standby");
        tvCameraBadge.setTextColor(COL_TEXT_SUB);
        tvCameraBadge.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        tvCameraBadge.setTypeface(Typeface.DEFAULT_BOLD);
        tvCameraBadge.setPadding(dp(10), dp(4), dp(10), dp(4));
        tvCameraBadge.setBackground(roundRect(COL_CARD_ELEV, COL_BORDER, dp(1), 99));
        topRow.addView(tvCameraBadge);
        hdrCard.addView(topRow);

        TextView sub = new TextView(this);
        sub.setText("Use your phone as a wireless macOS Continuity Webcam. Continues streaming even when Aura Connect is in the background.");
        sub.setTextColor(COL_TEXT_SUB);
        sub.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12.5f);
        sub.setPadding(0, dp(6), 0, 0);
        hdrCard.addView(sub);
        box.addView(hdrCard);

        FrameLayout previewHolder = new FrameLayout(this);
        previewHolder.setBackground(roundRect(Color.parseColor("#06070A"), COL_BORDER, dp(1.5f), 22));
        LinearLayout.LayoutParams plp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f);
        plp.bottomMargin = dp(14);
        previewHolder.setLayoutParams(plp);

        cameraTextureView = new TextureView(this);
        cameraTextureView.setSurfaceTextureListener(new TextureView.SurfaceTextureListener() {
            @Override
            public void onSurfaceTextureAvailable(SurfaceTexture surface, int width, int height) {
                surface.setDefaultBufferSize(640, 480);
                AuraConnectService svc = AuraConnectService.getInstance();
                if (svc != null) {
                    svc.setPreviewSurface(new Surface(surface));
                }
            }
            @Override public void onSurfaceTextureSizeChanged(SurfaceTexture s, int w, int h) {}
            @Override
            public boolean onSurfaceTextureDestroyed(SurfaceTexture s) {
                AuraConnectService svc = AuraConnectService.getInstance();
                if (svc != null) {
                    svc.setPreviewSurface(null);
                }
                return true;
            }
            @Override public void onSurfaceTextureUpdated(SurfaceTexture s) {}
        });
        FrameLayout.LayoutParams tlp = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT);
        tlp.setMargins(dp(4), dp(4), dp(4), dp(4));
        previewHolder.addView(cameraTextureView, tlp);
        box.addView(previewHolder);

        LinearLayout ctrlRow = new LinearLayout(this);
        ctrlRow.setOrientation(LinearLayout.HORIZONTAL);

        btnCameraToggle = makeButton("Start Camera", COL_GREEN, 14, v -> {
            if (checkSelfPermission(Manifest.permission.CAMERA) != PackageManager.PERMISSION_GRANTED) {
                requestPermissions(new String[]{Manifest.permission.CAMERA}, REQ_CAMERA_PERM);
                return;
            }
            AuraConnectService svc = AuraConnectService.getInstance();
            if (svc != null) {
                if (svc.isCameraStreaming) {
                    svc.stopCameraStream();
                } else {
                    if (cameraTextureView.isAvailable()) {
                        SurfaceTexture st = cameraTextureView.getSurfaceTexture();
                        if (st != null) {
                            st.setDefaultBufferSize(640, 480);
                            svc.setPreviewSurface(new Surface(st));
                        }
                    }
                    svc.startCameraStream();
                }
            }
        });

        TextView btnSwitchLens = makeButton("Flip Lens", COL_CARD_ELEV, 14, v -> {
            AuraConnectService svc = AuraConnectService.getInstance();
            if (svc != null) svc.switchCameraLens();
        });

        btnTorchToggle = makeButton("Flashlight Off", COL_CARD_ELEV, 14, v -> {
            AuraConnectService svc = AuraConnectService.getInstance();
            if (svc != null) svc.toggleTorch();
        });

        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        clp.rightMargin = dp(8);
        ctrlRow.addView(btnCameraToggle, clp);
        ctrlRow.addView(btnSwitchLens, clp);
        ctrlRow.addView(btnTorchToggle, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));
        box.addView(ctrlRow);

        return box;
    }

    private void showBluetoothPicker() {
        if (Build.VERSION.SDK_INT >= 31
                && checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[]{Manifest.permission.BLUETOOTH_CONNECT}, REQ_BT_PERM);
            return;
        }
        final AuraConnectService svc = AuraConnectService.getInstance();
        if (svc == null) {
            Toast.makeText(this, "Service is starting, try again in a moment", Toast.LENGTH_SHORT).show();
            return;
        }
        final List<android.bluetooth.BluetoothDevice> pcs = svc.getBondedPcs();
        if (pcs.isEmpty()) {
            Toast.makeText(this, "No paired devices. Turn on Bluetooth and pair with your PC first.", Toast.LENGTH_LONG).show();
            try {
                startActivity(new Intent(Settings.ACTION_BLUETOOTH_SETTINGS));
            } catch (Exception ignored) {}
            return;
        }
        final String[] labels = new String[pcs.size()];
        for (int i = 0; i < labels.length; i++) {
            String n;
            try { n = pcs.get(i).getName(); } catch (SecurityException e) { n = null; }
            labels[i] = (n == null || n.isEmpty() ? "Unknown device" : n) + "\n" + pcs.get(i).getAddress();
        }
        new android.app.AlertDialog.Builder(this)
                .setTitle("Link PC via Bluetooth")
                .setItems(labels, (d, which) -> {
                    android.bluetooth.BluetoothDevice dev = pcs.get(which);
                    String n;
                    try { n = dev.getName(); } catch (SecurityException e) { n = ""; }
                    svc.connectBluetoothTo(dev.getAddress(), n);
                    Toast.makeText(this, "Connecting over Bluetooth…", Toast.LENGTH_SHORT).show();
                })
                .setNegativeButton("Cancel", null)
                .show();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions, int[] grantResults) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults);
        if (requestCode == REQ_BT_PERM) {
            if (grantResults.length > 0 && grantResults[0] == PackageManager.PERMISSION_GRANTED) {
                showBluetoothPicker();
            } else {
                Toast.makeText(this, "Bluetooth permission is required to link with your PC", Toast.LENGTH_LONG).show();
            }
            return;
        }
        if (requestCode == REQ_CAMERA_PERM && grantResults.length > 0
                && grantResults[0] == PackageManager.PERMISSION_GRANTED) {
            AuraConnectService svc = AuraConnectService.getInstance();
            if (svc != null) {
                if (cameraTextureView != null && cameraTextureView.isAvailable()) {
                    SurfaceTexture st = cameraTextureView.getSurfaceTexture();
                    if (st != null) {
                        st.setDefaultBufferSize(640, 480);
                        svc.setPreviewSurface(new Surface(st));
                    }
                }
                svc.startCameraStream();
            }
        }
    }

    private View buildScreenTab() {
        ScrollView sv = new ScrollView(this);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int p = dp(16);
        box.setPadding(p, p, p, p);

        LinearLayout card = makeMacCard();
        LinearLayout topRow = new LinearLayout(this);
        topRow.setOrientation(LinearLayout.HORIZONTAL);
        topRow.setGravity(Gravity.CENTER_VERTICAL);

        tvScreenState = new TextView(this);
        tvScreenState.setText("Phone Screen Mirror");
        tvScreenState.setTextColor(Color.WHITE);
        tvScreenState.setTextSize(TypedValue.COMPLEX_UNIT_SP, 18);
        tvScreenState.setTypeface(Typeface.DEFAULT_BOLD);
        topRow.addView(tvScreenState, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

        tvScreenBadge = new TextView(this);
        tvScreenBadge.setText("Standby");
        tvScreenBadge.setTextColor(COL_TEXT_SUB);
        tvScreenBadge.setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f);
        tvScreenBadge.setTypeface(Typeface.DEFAULT_BOLD);
        tvScreenBadge.setPadding(dp(10), dp(5), dp(10), dp(5));
        tvScreenBadge.setBackground(roundRect(COL_CARD_ELEV, COL_BORDER, dp(1), 99));
        topRow.addView(tvScreenBadge);
        card.addView(topRow);

        TextView desc = new TextView(this);
        desc.setText("Stream your live Android screen directly to Aura Connect on your PC via hardware H.264 (works over both Wi-Fi and Bluetooth, even in background).");
        desc.setTextColor(COL_TEXT_SUB);
        desc.setTextSize(TypedValue.COMPLEX_UNIT_SP, 13);
        desc.setPadding(0, dp(10), 0, dp(18));
        card.addView(desc);

        btnScreenToggle = makeButton("Start Screen Sharing", COL_BLUE, 14, v -> {
            AuraConnectService svc = AuraConnectService.getInstance();
            if (svc != null && svc.isScreenSharing) {
                svc.stopScreenShare();
            } else {
                MediaProjectionManager mpm = (MediaProjectionManager) getSystemService(Context.MEDIA_PROJECTION_SERVICE);
                if (mpm != null) {
                    startActivityForResult(mpm.createScreenCaptureIntent(), REQ_SCREEN_CAPTURE);
                }
            }
        });
        btnScreenToggle.setBackground(gradientRect(COL_BLUE, COL_INDIGO, 14));
        btnScreenToggle.setLayoutParams(new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));
        card.addView(btnScreenToggle);

        box.addView(card);
        sv.addView(box);
        return sv;
    }

    // -----------------------------------------------------------------------
    // Tab 3: macOS Quick Actions & Remote Commands
    // -----------------------------------------------------------------------

    private View buildCommandsTab() {
        ScrollView sv = new ScrollView(this);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int p = dp(16);
        box.setPadding(p, p, p, p);

        LinearLayout customCard = makeMacCard();
        TextView ct = new TextView(this);
        ct.setText("Run Terminal Command on PC");
        ct.setTextColor(Color.WHITE);
        ct.setTextSize(TypedValue.COMPLEX_UNIT_SP, 16);
        ct.setTypeface(Typeface.DEFAULT_BOLD);
        customCard.addView(ct);

        LinearLayout cmdRow = new LinearLayout(this);
        cmdRow.setOrientation(LinearLayout.HORIZONTAL);
        cmdRow.setPadding(0, dp(10), 0, 0);

        etCustomCmd = new EditText(this);
        etCustomCmd.setHint("Shell command (e.g. firefox &)");
        etCustomCmd.setHintTextColor(COL_TEXT_SUB);
        etCustomCmd.setTextColor(Color.WHITE);
        etCustomCmd.setSingleLine(true);
        etCustomCmd.setPadding(dp(14), dp(10), dp(14), dp(10));
        etCustomCmd.setBackground(roundRect(COL_BG, COL_BORDER, dp(1), 12));
        LinearLayout.LayoutParams clp = new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
        clp.rightMargin = dp(8);
        cmdRow.addView(etCustomCmd, clp);

        TextView btnRunCustom = makeButton("Run", COL_BLUE, 12, v -> {
            String cmd = etCustomCmd.getText().toString().trim();
            if (!cmd.isEmpty()) {
                triggerRemoteCommand("", cmd);
                etCustomCmd.setText("");
            }
        });
        cmdRow.addView(btnRunCustom);
        customCard.addView(cmdRow);

        tvCommandOutput = new TextView(this);
        tvCommandOutput.setText("Tap any macOS Quick Action below to trigger it immediately on your computer.");
        tvCommandOutput.setTextColor(COL_GREEN);
        tvCommandOutput.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);
        tvCommandOutput.setPadding(0, dp(10), 0, 0);
        customCard.addView(tvCommandOutput);
        box.addView(customCard);

        commandsListContainer = new LinearLayout(this);
        commandsListContainer.setOrientation(LinearLayout.VERTICAL);
        box.addView(commandsListContainer);
        rebuildCommandsListUi();

        sv.addView(box);
        return sv;
    }

    private String iconForCommand(String id) {
        if (id == null) return "⚡";
        switch (id) {
            case "lock_screen": return "🔒";
            case "play_pause": return "⏯";
            case "vol_up": return "🔊";
            case "vol_down": return "🔉";
            case "mute_audio": return "🔇";
            case "brightness_up": return "☀";
            case "brightness_down": return "🔅";
            case "screenshot": return "📸";
            case "open_terminal": return "⌨";
            case "ping_pc": return "🔔";
            default: return "⚡";
        }
    }

    private void rebuildCommandsListUi() {
        if (commandsListContainer == null) return;
        commandsListContainer.removeAllViews();
        for (JSONObject c : remoteCommands) {
            final String id = c.optString("id", "");
            final String name = c.optString("name", "Command");
            final String sub = c.optString("subtitle", c.optString("cmd", ""));

            LinearLayout card = makeMacCard();
            card.setOrientation(LinearLayout.HORIZONTAL);
            card.setGravity(Gravity.CENTER_VERTICAL);
            card.setPadding(dp(14), dp(14), dp(14), dp(14));

            TextView badge = new TextView(this);
            badge.setText(iconForCommand(id));
            badge.setTextSize(TypedValue.COMPLEX_UNIT_SP, 17);
            badge.setGravity(Gravity.CENTER);
            badge.setBackground(roundRect(COL_CARD_ELEV, COL_BORDER, dp(1), 12));
            LinearLayout.LayoutParams blp = new LinearLayout.LayoutParams(dp(42), dp(42));
            blp.rightMargin = dp(12);
            card.addView(badge, blp);

            LinearLayout col = new LinearLayout(this);
            col.setOrientation(LinearLayout.VERTICAL);
            TextView tn = new TextView(this);
            tn.setText(name);
            tn.setTextColor(Color.WHITE);
            tn.setTextSize(TypedValue.COMPLEX_UNIT_SP, 15);
            tn.setTypeface(Typeface.DEFAULT_BOLD);

            TextView ts = new TextView(this);
            ts.setText(sub);
            ts.setTextColor(COL_TEXT_SUB);
            ts.setTextSize(TypedValue.COMPLEX_UNIT_SP, 12);

            col.addView(tn);
            col.addView(ts);
            card.addView(col, new LinearLayout.LayoutParams(0, ViewGroup.LayoutParams.WRAP_CONTENT, 1f));

            TextView runBtn = makeButton("Run", COL_BLUE, 12, v -> triggerRemoteCommand(id, ""));
            runBtn.setPadding(dp(16), dp(9), dp(16), dp(9));
            card.addView(runBtn);
            commandsListContainer.addView(card);
        }
    }

    private void triggerRemoteCommand(String cmdId, String customCmd) {
        AuraConnectService svc = AuraConnectService.getInstance();
        if (svc == null) return;
        try {
            JSONObject o = new JSONObject();
            o.put("type", "run_command");
            o.put("device_id", svc.deviceId);
            o.put("device_name", svc.deviceName);
            o.put("id", cmdId);
            o.put("custom_cmd", customCmd);
            svc.sendTcpJson(o.toString());
            tvCommandOutput.setText("Running on " + svc.serverName + "…");
        } catch (Exception ignored) {}
    }

    // -----------------------------------------------------------------------
    // File Upload to PC
    // -----------------------------------------------------------------------

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        super.onActivityResult(requestCode, resultCode, data);
        if (requestCode == REQ_SCREEN_CAPTURE) {
            if (resultCode == RESULT_OK && data != null) {
                AuraConnectService svc = AuraConnectService.getInstance();
                if (svc != null) {
                    svc.startScreenShare(resultCode, data);
                }
            }
            return;
        }
        if (requestCode == REQ_PICK_FILE && resultCode == RESULT_OK && data != null) {
            ClipData clip = data.getClipData();
            if (clip != null && clip.getItemCount() > 0) {
                int total = clip.getItemCount();
                for (int i = 0; i < total; i++) {
                    Uri u = clip.getItemAt(i).getUri();
                    if (u != null) uploadFileToPc(u, i + 1, total, null);
                }
            } else {
                Uri uri = data.getData();
                if (uri != null) {
                    uploadFileToPc(uri, 1, 1, null);
                }
            }
        }
    }

    private String getFileNameFromUri(Uri uri) {
        String res = "shared_file";
        try (Cursor cursor = getContentResolver().query(uri, null, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) {
                int idx = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (idx >= 0) res = cursor.getString(idx);
            }
        } catch (Exception ignored) {}
        return res;
    }

    private void uploadFileToPc(Uri uri, int batchIdx, int batchTotal, Runnable onComplete) {
        AuraConnectService svc = AuraConnectService.getInstance();
        final String targetIp = (svc != null && !svc.serverIp.isEmpty()) ? svc.serverIp : etServerIp.getText().toString().trim();
        final String devName = (svc != null) ? svc.deviceName : Build.MODEL;
        final String filename = getFileNameFromUri(uri);
        final String prefix = (batchTotal > 1) ? ("(" + batchIdx + "/" + batchTotal + ") ") : "";

        uploadPool.execute(() -> {
            uiHandler.post(() -> {
                progressTransfer.setVisibility(View.VISIBLE);
                progressTransfer.setProgress(0);
                tvTransferStatus.setText("AirDropping " + prefix + filename + " to PC…");
            });
            int notifId = (svc != null) ? svc.allocTransferNotifId() : 0;
            long trackedSize = -1;
            try {
                if (svc != null && svc.isConnected && AuraConnectService.TRANSPORT_BLUETOOTH.equals(svc.transport)) {
                    long totalSize = 0;
                    try (android.database.Cursor c = getContentResolver().query(uri, null, null, null, null)) {
                        if (c != null && c.moveToFirst()) {
                            int idx = c.getColumnIndex(OpenableColumns.SIZE);
                            if (idx >= 0) totalSize = c.getLong(idx);
                        }
                    } catch (Exception ignored) {}
                    final long fSize = totalSize;
                    trackedSize = fSize;
                    final long btStartMs = System.currentTimeMillis();
                    svc.showTransferProgress(notifId, true, prefix + filename, 0, fSize, "Bluetooth", btStartMs);
                    final long[] lastNotifMs = {btStartMs};
                    boolean ok;
                    try (InputStream is = getContentResolver().openInputStream(uri)) {
                        if (is == null) throw new Exception("Cannot read selected file");
                        ok = svc.sendFileOverBluetooth(is, filename, fSize, pct -> {
                            uiHandler.post(() -> progressTransfer.setProgress(pct));
                            long now = System.currentTimeMillis();
                            if (now - lastNotifMs[0] >= 250 || pct >= 100) {
                                lastNotifMs[0] = now;
                                long est = fSize > 0 ? (fSize * pct) / 100L : 0;
                                svc.showTransferProgress(notifId, true, prefix + filename, est, fSize, "Bluetooth", btStartMs);
                            }
                        });
                    }
                    if (ok) {
                        svc.finishTransferNotification(notifId, true, true, filename, fSize, null);
                        uiHandler.post(() -> {
                            hapticTick();
                            progressTransfer.setProgress(100);
                            tvTransferStatus.setText("✓ AirDropped '" + filename + "' via Bluetooth");
                            Toast.makeText(MainActivity.this, "Sent " + filename + " to PC!", Toast.LENGTH_SHORT).show();
                        });
                    } else {
                        throw new Exception("Bluetooth transfer failed");
                    }
                    return;
                }

                long totalSize = -1;
                try (android.database.Cursor c = getContentResolver().query(uri, null, null, null, null)) {
                    if (c != null && c.moveToFirst()) {
                        int idx = c.getColumnIndex(OpenableColumns.SIZE);
                        if (idx >= 0 && !c.isNull(idx)) totalSize = c.getLong(idx);
                    }
                } catch (Exception ignored) {}
                if (totalSize <= 0) {
                    try (android.content.res.AssetFileDescriptor afd = getContentResolver().openAssetFileDescriptor(uri, "r")) {
                        if (afd != null && afd.getLength() > 0) totalSize = afd.getLength();
                    } catch (Exception ignored) {}
                }
                trackedSize = totalSize;
                String via = (svc != null && AuraConnectService.TRANSPORT_USB.equals(svc.transport)) ? "USB" : "Wi-Fi";
                if (svc != null) {
                    svc.showTransferProgress(notifId, true, prefix + filename, 0, totalSize, via);
                }

                String encName = URLEncoder.encode(filename, "UTF-8");
                String encDev = URLEncoder.encode(devName, "UTF-8");
                String httpHost = (svc != null) ? svc.getHttpHost() : targetIp;
                URL url = new URL("http://" + httpHost + ":" + AuraConnectService.HTTP_PORT + "/upload?filename=" + encName + "&device=" + encDev);
                HttpURLConnection conn = (HttpURLConnection) url.openConnection();
                conn.setRequestMethod("POST");
                conn.setDoOutput(true);
                conn.setConnectTimeout(5000);
                conn.setReadTimeout(0);
                if (totalSize > 0) {
                    conn.setFixedLengthStreamingMode(totalSize);
                } else {
                    conn.setChunkedStreamingMode(262144);
                }
                conn.setRequestProperty("X-Filename", encName);
                conn.setRequestProperty("X-Device-Name", devName);
                conn.setRequestProperty("Content-Type", "application/octet-stream");

                long sentBytes = 0;
                long startMs = System.currentTimeMillis();
                long lastUiMs = 0;
                long lastNotifMs = startMs;
                try (InputStream is = getContentResolver().openInputStream(uri);
                     OutputStream os = conn.getOutputStream()) {
                    if (is == null) throw new Exception("Cannot read selected file");
                    byte[] buf = new byte[262144];
                    int r;
                    while ((r = is.read(buf)) != -1) {
                        os.write(buf, 0, r);
                        sentBytes += r;
                        long now = System.currentTimeMillis();
                        if (totalSize > 0 && (now - lastUiMs >= 100 || sentBytes >= totalSize)) {
                            lastUiMs = now;
                            final int pct = (int) Math.min(99, (sentBytes * 100L) / totalSize);
                            uiHandler.post(() -> progressTransfer.setProgress(pct));
                        }
                        if (svc != null && (now - lastNotifMs >= 250 || (totalSize > 0 && sentBytes >= totalSize))) {
                            lastNotifMs = now;
                            svc.showTransferProgress(notifId, true, prefix + filename, sentBytes, totalSize, via, startMs);
                        }
                    }
                    os.flush();
                }

                int code = conn.getResponseCode();
                conn.disconnect();
                final long finalBytes = sentBytes;
                if (code == 200) {
                    if (svc != null) {
                        svc.finishTransferNotification(notifId, true, true, filename, finalBytes, null);
                    }
                    String sizeStr = AuraConnectService.formatTransferSize(finalBytes);
                    uiHandler.post(() -> {
                        hapticTick();
                        progressTransfer.setProgress(100);
                        tvTransferStatus.setText("✓ AirDropped '" + filename + "' (" + sizeStr + ")");
                        Toast.makeText(MainActivity.this, "Sent " + filename + " to PC!", Toast.LENGTH_SHORT).show();
                    });
                } else {
                    throw new Exception("HTTP " + code);
                }
            } catch (Exception e) {
                if (svc != null) {
                    svc.finishTransferNotification(notifId, true, false, filename, trackedSize, e.getMessage());
                }
                uiHandler.post(() -> tvTransferStatus.setText("Transfer failed: " + e.getMessage()));
            } finally {
                if (onComplete != null) onComplete.run();
            }
        });
    }
}
