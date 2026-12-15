package com.aurade.auraconnect;

import android.accessibilityservice.AccessibilityService;
import android.accessibilityservice.GestureDescription;
import android.graphics.Path;
import android.graphics.Rect;
import android.os.Build;
import android.util.DisplayMetrics;
import android.view.WindowManager;
import android.view.accessibility.AccessibilityEvent;

public class AuraTouchService extends AccessibilityService {

    private static volatile AuraTouchService instance;

    public static AuraTouchService getInstance() {
        return instance;
    }

    @Override
    protected void onServiceConnected() {
        super.onServiceConnected();
        instance = this;
    }

    @Override
    public void onAccessibilityEvent(AccessibilityEvent event) {
    }

    @Override
    public void onInterrupt() {
    }

    @Override
    public void onDestroy() {
        if (instance == this) instance = null;
        super.onDestroy();
    }

    private int[] getRealDisplaySize() {
        WindowManager wm = (WindowManager) getSystemService(WINDOW_SERVICE);
        if (wm != null) {
            if (Build.VERSION.SDK_INT >= 30) {
                Rect b = wm.getMaximumWindowMetrics().getBounds();
                if (b.width() > 0 && b.height() > 0) {
                    return new int[] { b.width(), b.height() };
                }
            }
            DisplayMetrics dm = new DisplayMetrics();
            wm.getDefaultDisplay().getRealMetrics(dm);
            if (dm.widthPixels > 0 && dm.heightPixels > 0) {
                return new int[] { dm.widthPixels, dm.heightPixels };
            }
        }
        DisplayMetrics dm = getResources().getDisplayMetrics();
        return new int[] { dm.widthPixels, dm.heightPixels };
    }

    public void performTap(float nx, float ny) {
        int[] sz = getRealDisplaySize();
        float x = Math.max(1f, Math.min(sz[0] - 1f, nx * sz[0]));
        float y = Math.max(1f, Math.min(sz[1] - 1f, ny * sz[1]));
        Path p = new Path();
        p.moveTo(x, y);
        GestureDescription.StrokeDescription stroke =
                new GestureDescription.StrokeDescription(p, 0, 35);
        dispatchGesture(new GestureDescription.Builder().addStroke(stroke).build(), null, null);
    }

    public void performSwipe(float nx1, float ny1, float nx2, float ny2, long durationMs) {
        int[] sz = getRealDisplaySize();
        float x1 = Math.max(1f, Math.min(sz[0] - 1f, nx1 * sz[0]));
        float y1 = Math.max(1f, Math.min(sz[1] - 1f, ny1 * sz[1]));
        float x2 = Math.max(1f, Math.min(sz[0] - 1f, nx2 * sz[0]));
        float y2 = Math.max(1f, Math.min(sz[1] - 1f, ny2 * sz[1]));
        long dur = Math.max(40, Math.min(1200, durationMs));
        Path p = new Path();
        p.moveTo(x1, y1);
        p.lineTo(x2, y2);
        GestureDescription.StrokeDescription stroke =
                new GestureDescription.StrokeDescription(p, 0, dur);
        dispatchGesture(new GestureDescription.Builder().addStroke(stroke).build(), null, null);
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
