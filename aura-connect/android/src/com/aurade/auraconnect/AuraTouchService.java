package com.aurade.auraconnect;

import android.accessibilityservice.AccessibilityService;
import android.accessibilityservice.GestureDescription;
import android.content.Context;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PixelFormat;
import android.graphics.Rect;
import android.os.Build;
import android.os.Bundle;
import android.os.SystemClock;
import android.util.DisplayMetrics;
import android.view.Gravity;
import android.view.View;
import android.view.WindowManager;
import android.view.accessibility.AccessibilityEvent;
import android.view.accessibility.AccessibilityNodeInfo;

public class AuraTouchService extends AccessibilityService {

    private static volatile AuraTouchService instance;

    private WindowManager wm;
    private CursorView cursorView;
    private WindowManager.LayoutParams cursorParams;
    private boolean cursorAdded = false;
    private boolean cursorVisible = false;
    private float curNx = 0.5f;
    private float curNy = 0.5f;
    private boolean leftPressed = false;
    private float downNx = 0.5f;
    private float downNy = 0.5f;
    private long downTimeMs = 0L;

    private float scrollAccumX = 0f;
    private float scrollAccumY = 0f;
    private long lastScrollDispatchMs = 0L;

    private int cachedW = 1080;
    private int cachedH = 2400;
    private long lastDimCheckMs = 0L;

    public static AuraTouchService getInstance() {
        return instance;
    }

    @Override
    protected void onServiceConnected() {
        super.onServiceConnected();
        instance = this;
        wm = (WindowManager) getSystemService(WINDOW_SERVICE);
        updateDisplaySizeCache();
    }

    @Override
    public void onAccessibilityEvent(AccessibilityEvent event) {
    }

    @Override
    public void onInterrupt() {
    }

    @Override
    public void onDestroy() {
        removeCursorOverlay();
        if (instance == this) instance = null;
        super.onDestroy();
    }

    private void updateDisplaySizeCache() {
        if (wm == null) wm = (WindowManager) getSystemService(WINDOW_SERVICE);
        if (wm != null) {
            if (Build.VERSION.SDK_INT >= 30) {
                Rect b = wm.getMaximumWindowMetrics().getBounds();
                if (b.width() > 0 && b.height() > 0) {
                    cachedW = b.width();
                    cachedH = b.height();
                    lastDimCheckMs = SystemClock.uptimeMillis();
                    return;
                }
            }
            DisplayMetrics dm = new DisplayMetrics();
            wm.getDefaultDisplay().getRealMetrics(dm);
            if (dm.widthPixels > 0 && dm.heightPixels > 0) {
                cachedW = dm.widthPixels;
                cachedH = dm.heightPixels;
                lastDimCheckMs = SystemClock.uptimeMillis();
                return;
            }
        }
        DisplayMetrics dm = getResources().getDisplayMetrics();
        if (dm.widthPixels > 0 && dm.heightPixels > 0) {
            cachedW = dm.widthPixels;
            cachedH = dm.heightPixels;
            lastDimCheckMs = SystemClock.uptimeMillis();
        }
    }

    private int[] getRealDisplaySize() {
        long now = SystemClock.uptimeMillis();
        if (now - lastDimCheckMs > 1500) {
            updateDisplaySizeCache();
        }
        return new int[] { cachedW, cachedH };
    }

    private static final class CursorView extends View {
        private final Paint fillPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint strokePaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Paint haloPaint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Path arrowPath = new Path();
        private final float dp;
        private boolean pressed = false;

        CursorView(Context ctx) {
            super(ctx);
            dp = ctx.getResources().getDisplayMetrics().density;

            // Classic crisp macOS-style arrow cursor (tip at 0,0 offset by padding)
            float ox = 4f * dp;
            float oy = 4f * dp;
            arrowPath.moveTo(ox, oy);
            arrowPath.lineTo(ox, oy + 20f * dp);
            arrowPath.lineTo(ox + 5.2f * dp, oy + 15.2f * dp);
            arrowPath.lineTo(ox + 8.6f * dp, oy + 22.0f * dp);
            arrowPath.lineTo(ox + 11.4f * dp, oy + 20.6f * dp);
            arrowPath.lineTo(ox + 8.0f * dp, oy + 14.0f * dp);
            arrowPath.lineTo(ox + 14.6f * dp, oy + 14.0f * dp);
            arrowPath.close();

            fillPaint.setStyle(Paint.Style.FILL);
            fillPaint.setColor(Color.WHITE);
            fillPaint.setShadowLayer(3.5f * dp, 0f, 1.5f * dp, 0x99000000);

            strokePaint.setStyle(Paint.Style.STROKE);
            strokePaint.setColor(0xE60B0D12);
            strokePaint.setStrokeWidth(1.4f * dp);
            strokePaint.setStrokeJoin(Paint.Join.ROUND);

            haloPaint.setStyle(Paint.Style.FILL);
            haloPaint.setColor(0x550A84FF);
            setLayerType(LAYER_TYPE_SOFTWARE, null);
        }

        void setPressedState(boolean p) {
            if (pressed != p) {
                pressed = p;
                invalidate();
            }
        }

        int getHotspotPx() {
            return Math.round(4f * dp);
        }

        int getOverlayWidthPx() {
            return Math.round(28f * dp);
        }

        int getOverlayHeightPx() {
            return Math.round(32f * dp);
        }

        @Override
        protected void onDraw(Canvas canvas) {
            super.onDraw(canvas);
            if (pressed) {
                float ox = 4f * dp;
                float oy = 4f * dp;
                canvas.drawCircle(ox, oy, 9f * dp, haloPaint);
            }
            canvas.drawPath(arrowPath, fillPaint);
            canvas.drawPath(arrowPath, strokePaint);
        }
    }

    private void ensureCursorOverlay() {
        if (wm == null) wm = (WindowManager) getSystemService(WINDOW_SERVICE);
        if (wm == null) return;
        if (cursorAdded && cursorView != null) return;

        try {
            cursorView = new CursorView(this);
            int flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                    | WindowManager.LayoutParams.FLAG_NOT_TOUCHABLE
                    | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                    | WindowManager.LayoutParams.FLAG_LAYOUT_NO_LIMITS;
            if (Build.VERSION.SDK_INT >= 29) {
                flags |= WindowManager.LayoutParams.FLAG_NOT_TOUCH_MODAL;
            }
            cursorParams = new WindowManager.LayoutParams(
                    cursorView.getOverlayWidthPx(),
                    cursorView.getOverlayHeightPx(),
                    WindowManager.LayoutParams.TYPE_ACCESSIBILITY_OVERLAY,
                    flags,
                    PixelFormat.TRANSLUCENT);
            cursorParams.gravity = Gravity.TOP | Gravity.START;
            if (Build.VERSION.SDK_INT >= 28) {
                cursorParams.layoutInDisplayCutoutMode =
                        WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
            }
            cursorView.setVisibility(View.GONE);
            wm.addView(cursorView, cursorParams);
            cursorAdded = true;
        } catch (Throwable ignored) {
            cursorAdded = false;
            cursorView = null;
        }
    }

    private void removeCursorOverlay() {
        if (wm != null && cursorAdded && cursorView != null) {
            try {
                wm.removeView(cursorView);
            } catch (Throwable ignored) {}
        }
        cursorAdded = false;
        cursorVisible = false;
        cursorView = null;
    }

    private void positionCursorOverlay(float nx, float ny) {
        if (!cursorAdded || cursorView == null || cursorParams == null || wm == null) return;
        int[] sz = getRealDisplaySize();
        int hot = cursorView.getHotspotPx();
        cursorParams.x = Math.round(nx * sz[0]) - hot;
        cursorParams.y = Math.round(ny * sz[1]) - hot;
        try {
            wm.updateViewLayout(cursorView, cursorParams);
        } catch (Throwable ignored) {}
    }

    public void showCursor(float nx, float ny) {
        updateDisplaySizeCache();
        curNx = Math.max(0f, Math.min(1f, nx));
        curNy = Math.max(0f, Math.min(1f, ny));
        ensureCursorOverlay();
        if (cursorView != null) {
            cursorView.setPressedState(false);
            cursorView.setVisibility(View.VISIBLE);
            cursorVisible = true;
            positionCursorOverlay(curNx, curNy);
        }
    }

    public void moveCursor(float nx, float ny) {
        curNx = Math.max(0f, Math.min(1f, nx));
        curNy = Math.max(0f, Math.min(1f, ny));
        if (!cursorAdded || !cursorVisible) {
            showCursor(curNx, curNy);
            return;
        }
        positionCursorOverlay(curNx, curNy);
    }

    public void hideCursor() {
        leftPressed = false;
        scrollAccumX = 0f;
        scrollAccumY = 0f;
        if (cursorView != null) {
            cursorView.setPressedState(false);
            cursorView.setVisibility(View.GONE);
        }
        cursorVisible = false;
    }

    private void dispatchGestureClean(float x1, float y1, float x2, float y2, long durMs) {
        Path p = new Path();
        p.moveTo(x1, y1);
        if (x1 != x2 || y1 != y2) {
            p.lineTo(x2, y2);
        }
        GestureDescription.StrokeDescription stroke =
                new GestureDescription.StrokeDescription(p, 0, durMs);
        dispatchGesture(new GestureDescription.Builder().addStroke(stroke).build(), null, null);
    }

    public void handleButton(int btn, boolean down, float nx, float ny) {
        moveCursor(nx, ny);
        if (btn == 1) {
            // Right click -> Android Back
            if (down) performGlobalAction(GLOBAL_ACTION_BACK);
            return;
        }
        if (btn == 2) {
            // Middle click -> Android Home
            if (down) performGlobalAction(GLOBAL_ACTION_HOME);
            return;
        }
        // Left click / Drag / Long-press
        if (down) {
            leftPressed = true;
            downNx = curNx;
            downNy = curNy;
            downTimeMs = SystemClock.uptimeMillis();
            if (cursorView != null) cursorView.setPressedState(true);
        } else {
            if (cursorView != null) cursorView.setPressedState(false);
            if (!leftPressed) return;
            leftPressed = false;
            int[] sz = getRealDisplaySize();
            float x1 = Math.max(1f, Math.min(sz[0] - 1f, downNx * sz[0]));
            float y1 = Math.max(1f, Math.min(sz[1] - 1f, downNy * sz[1]));
            float x2 = Math.max(1f, Math.min(sz[0] - 1f, curNx * sz[0]));
            float y2 = Math.max(1f, Math.min(sz[1] - 1f, curNy * sz[1]));
            float dist = (float) Math.hypot(x2 - x1, y2 - y1);
            long heldMs = Math.max(35L, SystemClock.uptimeMillis() - downTimeMs);

            if (dist < 18f) {
                if (heldMs >= 480L) {
                    // Long press
                    dispatchGestureClean(x1, y1, x1, y1, Math.min(800L, heldMs));
                } else {
                    dispatchGestureClean(x2, y2, x2, y2, 35L);
                }
            } else {
                long dur = Math.max(70L, Math.min(900L, heldMs));
                dispatchGestureClean(x1, y1, x2, y2, dur);
            }
        }
    }

    public void handleScroll(float dx, float dy, float nx, float ny) {
        moveCursor(nx, ny);
        scrollAccumX += dx;
        scrollAccumY += dy;
        long now = SystemClock.uptimeMillis();
        if (now - lastScrollDispatchMs < 140L) return;
        lastScrollDispatchMs = now;

        float sx = scrollAccumX;
        float sy = scrollAccumY;
        scrollAccumX = 0f;
        scrollAccumY = 0f;

        if (Math.abs(sx) < 0.01f && Math.abs(sy) < 0.01f) return;

        int[] sz = getRealDisplaySize();
        float cx = Math.max(40f, Math.min(sz[0] - 40f, curNx * sz[0]));
        float cy = Math.max(80f, Math.min(sz[1] - 80f, curNy * sz[1]));

        float moveX = 0f;
        float moveY = 0f;
        if (Math.abs(sy) >= Math.abs(sx)) {
            float mag = Math.max(sz[1] * 0.14f, Math.min(sz[1] * 0.26f, Math.abs(sy) * 14f));
            // Wheel down (sy > 0) scrolls page down => swipe finger UP
            moveY = sy > 0f ? -mag : mag;
        } else {
            float mag = Math.max(sz[0] * 0.16f, Math.min(sz[0] * 0.32f, Math.abs(sx) * 14f));
            moveX = sx > 0f ? -mag : mag;
        }
        float x2 = Math.max(10f, Math.min(sz[0] - 10f, cx + moveX));
        float y2 = Math.max(10f, Math.min(sz[1] - 10f, cy + moveY));
        // Swipe smoothly and briefly hold at the end so Android's VelocityTracker
        // registers near-zero release velocity (strong scroll, minimal fling inertia).
        try {
            Path p1 = new Path();
            p1.moveTo(cx, cy);
            p1.lineTo(x2, y2);
            GestureDescription.StrokeDescription s1 =
                    new GestureDescription.StrokeDescription(p1, 0L, 190L, true);
            Path p2 = new Path();
            p2.moveTo(x2, y2);
            p2.lineTo(x2, y2);
            GestureDescription.StrokeDescription s2 = s1.continueStroke(p2, 190L, 70L, false);
            GestureDescription.Builder b1 = new GestureDescription.Builder().addStroke(s1);
            dispatchGesture(b1.build(), new GestureResultCallback() {
                @Override
                public void onCompleted(GestureDescription gd) {
                    try {
                        dispatchGesture(new GestureDescription.Builder().addStroke(s2).build(), null, null);
                    } catch (Exception ignored) {}
                }
            }, null);
        } catch (Exception e) {
            dispatchGestureClean(cx, cy, x2, y2, 240L);
        }
    }

    public void handleTextInput(String text) {
        if (text == null || text.isEmpty()) return;
        AccessibilityNodeInfo node = findFocus(AccessibilityNodeInfo.FOCUS_INPUT);
        if (node == null) return;
        try {
            CharSequence cur = node.getText();
            String base = (cur != null && !node.isShowingHintText()) ? cur.toString() : "";
            int selStart = node.getTextSelectionStart();
            int selEnd = node.getTextSelectionEnd();
            String updated;
            int newCursor;
            if (selStart >= 0 && selEnd >= selStart && selEnd <= base.length()) {
                updated = base.substring(0, selStart) + text + base.substring(selEnd);
                newCursor = selStart + text.length();
            } else {
                updated = base + text;
                newCursor = updated.length();
            }
            Bundle args = new Bundle();
            args.putCharSequence(AccessibilityNodeInfo.ACTION_ARGUMENT_SET_TEXT_CHARSEQUENCE, updated);
            node.performAction(AccessibilityNodeInfo.ACTION_SET_TEXT, args);

            Bundle sel = new Bundle();
            sel.putInt(AccessibilityNodeInfo.ACTION_ARGUMENT_SELECTION_START_INT, newCursor);
            sel.putInt(AccessibilityNodeInfo.ACTION_ARGUMENT_SELECTION_END_INT, newCursor);
            node.performAction(AccessibilityNodeInfo.ACTION_SET_SELECTION, sel);
        } catch (Throwable ignored) {
        } finally {
            try { node.recycle(); } catch (Throwable ignored) {}
        }
    }

    public void handleSpecialKey(String key) {
        if (key == null) return;
        if ("back".equals(key)) {
            performGlobalAction(GLOBAL_ACTION_BACK);
            return;
        }
        if ("home".equals(key)) {
            performGlobalAction(GLOBAL_ACTION_HOME);
            return;
        }
        if ("recents".equals(key)) {
            performGlobalAction(GLOBAL_ACTION_RECENTS);
            return;
        }
        if ("notifications".equals(key)) {
            performGlobalAction(GLOBAL_ACTION_NOTIFICATIONS);
            return;
        }
        AccessibilityNodeInfo node = findFocus(AccessibilityNodeInfo.FOCUS_INPUT);
        if (node == null) return;
        try {
            if ("backspace".equals(key)) {
                CharSequence cur = node.getText();
                String base = (cur != null && !node.isShowingHintText()) ? cur.toString() : "";
                if (base.isEmpty()) return;
                int selStart = node.getTextSelectionStart();
                int selEnd = node.getTextSelectionEnd();
                String updated;
                int newCursor;
                if (selStart >= 0 && selEnd > selStart && selEnd <= base.length()) {
                    updated = base.substring(0, selStart) + base.substring(selEnd);
                    newCursor = selStart;
                } else if (selStart > 0 && selStart <= base.length()) {
                    updated = base.substring(0, selStart - 1) + base.substring(selStart);
                    newCursor = selStart - 1;
                } else {
                    updated = base.substring(0, base.length() - 1);
                    newCursor = updated.length();
                }
                Bundle args = new Bundle();
                args.putCharSequence(AccessibilityNodeInfo.ACTION_ARGUMENT_SET_TEXT_CHARSEQUENCE, updated);
                node.performAction(AccessibilityNodeInfo.ACTION_SET_TEXT, args);

                Bundle sel = new Bundle();
                sel.putInt(AccessibilityNodeInfo.ACTION_ARGUMENT_SELECTION_START_INT, newCursor);
                sel.putInt(AccessibilityNodeInfo.ACTION_ARGUMENT_SELECTION_END_INT, newCursor);
                node.performAction(AccessibilityNodeInfo.ACTION_SET_SELECTION, sel);
            } else if ("enter".equals(key)) {
                if (Build.VERSION.SDK_INT >= 30) {
                    node.performAction(AccessibilityNodeInfo.AccessibilityAction.ACTION_IME_ENTER.getId());
                } else {
                    handleTextInput("\n");
                }
            }
        } catch (Throwable ignored) {
        } finally {
            try { node.recycle(); } catch (Throwable ignored) {}
        }
    }

    public void performTap(float nx, float ny) {
        int[] sz = getRealDisplaySize();
        float x = Math.max(1f, Math.min(sz[0] - 1f, nx * sz[0]));
        float y = Math.max(1f, Math.min(sz[1] - 1f, ny * sz[1]));
        dispatchGestureClean(x, y, x, y, 35L);
    }

    public void performSwipe(float nx1, float ny1, float nx2, float ny2, long durationMs) {
        int[] sz = getRealDisplaySize();
        float x1 = Math.max(1f, Math.min(sz[0] - 1f, nx1 * sz[0]));
        float y1 = Math.max(1f, Math.min(sz[1] - 1f, ny1 * sz[1]));
        float x2 = Math.max(1f, Math.min(sz[0] - 1f, nx2 * sz[0]));
        float y2 = Math.max(1f, Math.min(sz[1] - 1f, ny2 * sz[1]));
        long dur = Math.max(40L, Math.min(1200L, durationMs));
        dispatchGestureClean(x1, y1, x2, y2, dur);
    }

    public void performNav(String action) {
        if ("back".equals(action)) {
            performGlobalAction(GLOBAL_ACTION_BACK);
        } else if ("home".equals(action)) {
            performGlobalAction(GLOBAL_ACTION_HOME);
        } else if ("recents".equals(action)) {
            performGlobalAction(GLOBAL_ACTION_RECENTS);
        }
    }
}
