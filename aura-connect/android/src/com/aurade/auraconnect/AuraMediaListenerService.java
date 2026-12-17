package com.aurade.auraconnect;

import android.content.ComponentName;
import android.content.Context;
import android.graphics.Bitmap;
import android.media.AudioManager;
import android.media.MediaMetadata;
import android.media.session.MediaController;
import android.media.session.MediaSessionManager;
import android.media.session.PlaybackState;
import android.os.SystemClock;
import android.service.notification.NotificationListenerService;
import android.util.Base64;
import android.view.KeyEvent;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.util.List;

public class AuraMediaListenerService extends NotificationListenerService {

    public static MediaController getBestController(Context ctx) {
        if (ctx == null) return null;
        try {
            MediaSessionManager msm = (MediaSessionManager) ctx.getSystemService(Context.MEDIA_SESSION_SERVICE);
            if (msm == null) return null;
            ComponentName cn = new ComponentName(ctx, AuraMediaListenerService.class);
            List<MediaController> list = msm.getActiveSessions(cn);
            if (list == null || list.isEmpty()) return null;

            MediaController fallback = null;
            for (MediaController mc : list) {
                if (mc == null) continue;
                PlaybackState ps = mc.getPlaybackState();
                int st = ps != null ? ps.getState() : PlaybackState.STATE_NONE;
                if (st == PlaybackState.STATE_PLAYING || st == PlaybackState.STATE_BUFFERING) {
                    return mc;
                }
                if (fallback == null && (st == PlaybackState.STATE_PAUSED || mc.getMetadata() != null)) {
                    fallback = mc;
                }
            }
            return fallback != null ? fallback : list.get(0);
        } catch (SecurityException ignored) {
            return null;
        } catch (Exception ignored) {
            return null;
        }
    }

    public static JSONObject buildMediaJson(Context ctx, String deviceName, String lastArtKey, String[] outArtKey) {
        JSONObject o = new JSONObject();
        try {
            o.put("type", "phone_media");
            o.put("device_name", deviceName != null ? deviceName : "Phone");

            MediaController mc = getBestController(ctx);
            if (mc != null) {
                PlaybackState ps = mc.getPlaybackState();
                MediaMetadata meta = mc.getMetadata();
                int st = ps != null ? ps.getState() : PlaybackState.STATE_NONE;
                boolean playing = (st == PlaybackState.STATE_PLAYING || st == PlaybackState.STATE_BUFFERING);
                boolean active = playing || (st == PlaybackState.STATE_PAUSED && meta != null);

                String title = "";
                String artist = "";
                long durationMs = 0;
                long positionMs = ps != null ? ps.getPosition() : 0;
                Bitmap art = null;

                if (meta != null) {
                    CharSequence t = meta.getText(MediaMetadata.METADATA_KEY_TITLE);
                    if (t == null) t = meta.getText(MediaMetadata.METADATA_KEY_DISPLAY_TITLE);
                    if (t != null) title = t.toString();

                    CharSequence a = meta.getText(MediaMetadata.METADATA_KEY_ARTIST);
                    if (a == null) a = meta.getText(MediaMetadata.METADATA_KEY_ALBUM_ARTIST);
                    if (a == null) a = meta.getText(MediaMetadata.METADATA_KEY_DISPLAY_SUBTITLE);
                    if (a != null) artist = a.toString();

                    durationMs = meta.getLong(MediaMetadata.METADATA_KEY_DURATION);
                    art = meta.getBitmap(MediaMetadata.METADATA_KEY_ALBUM_ART);
                    if (art == null) art = meta.getBitmap(MediaMetadata.METADATA_KEY_ART);
                    if (art == null) art = meta.getBitmap(MediaMetadata.METADATA_KEY_DISPLAY_ICON);
                }

                if (title.isEmpty() && active) {
                    title = playing ? "Phone Media" : "";
                }
                if (title.isEmpty()) {
                    active = false;
                    playing = false;
                }

                o.put("active", active);
                o.put("playing", playing);
                o.put("title", title);
                o.put("artist", artist);
                o.put("duration_ms", Math.max(0L, durationMs));
                o.put("position_ms", Math.max(0L, positionMs));
                o.put("package", mc.getPackageName() != null ? mc.getPackageName() : "");

                String artKey = active ? (title + "|" + artist + "|" + (art != null ? art.getWidth() + "x" + art.getHeight() : "none")) : "";
                if (outArtKey != null && outArtKey.length > 0) outArtKey[0] = artKey;

                if (active && art != null && !artKey.equals(lastArtKey)) {
                    try {
                        int bw = art.getWidth();
                        int bh = art.getHeight();
                        int side = Math.min(bw, bh);
                        Bitmap cropped = (bw != bh && side > 0)
                                ? Bitmap.createBitmap(art, (bw - side) / 2, (bh - side) / 2, side, side)
                                : art;
                        Bitmap scaled = Bitmap.createScaledBitmap(cropped, 96, 96, true);
                        ByteArrayOutputStream baos = new ByteArrayOutputStream();
                        scaled.compress(Bitmap.CompressFormat.JPEG, 78, baos);
                        if (scaled != cropped && scaled != art) scaled.recycle();
                        if (cropped != art) cropped.recycle();
                        String b64 = Base64.encodeToString(baos.toByteArray(), Base64.NO_WRAP);
                        o.put("art_b64", b64);
                    } catch (Exception ignored) {}
                } else if (!active) {
                    o.put("clear_art", true);
                }
                return o;
            }

            // Fallback when Notification Access is not granted: AudioManager.isMusicActive()
            AudioManager am = (AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE);
            boolean playing = (am != null && am.isMusicActive());
            o.put("active", playing);
            o.put("playing", playing);
            o.put("title", playing ? "Phone Audio" : "");
            o.put("artist", playing ? (deviceName != null ? deviceName : "Android") : "");
            o.put("duration_ms", 0);
            o.put("position_ms", 0);
            if (!playing) o.put("clear_art", true);
            if (outArtKey != null && outArtKey.length > 0) outArtKey[0] = "";
        } catch (Exception ignored) {}
        return o;
    }

    public static void dispatchControl(Context ctx, String action) {
        if (ctx == null || action == null) return;
        MediaController mc = getBestController(ctx);
        if (mc != null) {
            try {
                MediaController.TransportControls tc = mc.getTransportControls();
                PlaybackState ps = mc.getPlaybackState();
                boolean isPlaying = (ps != null && (ps.getState() == PlaybackState.STATE_PLAYING
                        || ps.getState() == PlaybackState.STATE_BUFFERING));
                if ("play_pause".equals(action)) {
                    if (isPlaying) tc.pause();
                    else tc.play();
                    return;
                } else if ("play".equals(action)) {
                    tc.play();
                    return;
                } else if ("pause".equals(action)) {
                    tc.pause();
                    return;
                } else if ("next".equals(action)) {
                    tc.skipToNext();
                    return;
                } else if ("previous".equals(action) || "prev".equals(action)) {
                    tc.skipToPrevious();
                    return;
                }
            } catch (Exception ignored) {}
        }

        // Fallback via AudioManager media key events
        try {
            AudioManager am = (AudioManager) ctx.getSystemService(Context.AUDIO_SERVICE);
            if (am == null) return;
            int code = KeyEvent.KEYCODE_MEDIA_PLAY_PAUSE;
            if ("next".equals(action)) code = KeyEvent.KEYCODE_MEDIA_NEXT;
            else if ("previous".equals(action) || "prev".equals(action)) code = KeyEvent.KEYCODE_MEDIA_PREVIOUS;
            else if ("play".equals(action)) code = KeyEvent.KEYCODE_MEDIA_PLAY;
            else if ("pause".equals(action)) code = KeyEvent.KEYCODE_MEDIA_PAUSE;
            long now = SystemClock.uptimeMillis();
            am.dispatchMediaKeyEvent(new KeyEvent(now, now, KeyEvent.ACTION_DOWN, code, 0));
            am.dispatchMediaKeyEvent(new KeyEvent(now, now, KeyEvent.ACTION_UP, code, 0));
        } catch (Exception ignored) {}
    }
}
