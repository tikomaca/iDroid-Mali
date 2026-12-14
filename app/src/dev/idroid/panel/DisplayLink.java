// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.os.Build;
import android.view.Display;
import android.view.Surface;
import android.view.SurfaceControl;
import android.view.SurfaceView;

/**
 * The panel's pictures with no copy (app/jni/display.c, kernel/display_link.h): the buffers the
 * GPU drew them into, set on a layer over the panel's view. Where the device or the system
 * has none of it (no library, Android before 10), nothing here does anything and the panel
 * shows the frames the panel link brings.
 */
final class DisplayLink {
    // The native display presents one panel. A previous Activity can destroy its surface
    // after the replacement has attached (for example after installing an update).
    private static volatile PanelView owner;

    /** Whether this device has it. */
    static final boolean LOADED = load();

    private static boolean load() {
        try {
            System.loadLibrary("idroidpanel");
            return true;
        } catch (Throwable t) {
            return false;
        }
    }

    /** The surface the layer lies on, or null when there is none. */
    static synchronized void surface(PanelView view, Surface surface) {
        surface(view, view, surface);
    }

    /**
     * The surface the layer lies on, drawn by target: the panel's own view, or another
     * SurfaceView that shows the panel elsewhere (an external display). The panel view stays
     * the owner either way; the layer's parent is the target's, so it lands on that display.
     */
    static synchronized void surface(PanelView view, SurfaceView target, Surface surface) {
        if (!LOADED || (surface == null && owner != view)) return;
        owner = surface == null ? null : view;
        // The canvas buffer can still be cropped to the cover screen after unfolding.
        // Parent the GPU layer to the target view alongside the canvas, not inside that crop.
        SurfaceControl parent = surface != null && target != null && Build.VERSION.SDK_INT >= 34
                ? target.getSurfaceControl() : null;
        setSurface(surface, parent != null && parent.isValid() ? parent : null);
    }

    /** The panel's rectangle on that surface, and whether the panel is on. */
    static synchronized void panel(PanelView view, int left, int top, int width, int height, boolean on) {
        if (view == owner) setPanel(left, top, width, height, on);
    }

    /** How much the layer shows, from 0 (hidden: what is under it shows) to 1. */
    static synchronized void alpha(PanelView view, float alpha) {
        if (view == owner) setAlpha(alpha);
    }

    /** How many frames the layer has been given, all told (0 where there is no layer). */
    static long frames() {
        return LOADED ? frameCount() : 0;
    }

    /**
     * The size of the picture the host's frames carry, as the last one said it: width in the
     * high half of the long, height in the low, 0 where none has come. Under hardware rendering
     * no frame reaches the panel's bitmap, so this is where its layout learns the panel's shape.
     */
    static long frameSize() {
        return LOADED ? frameSizeNative() : 0;
    }

    /** Whether the layer currently has a committed frame shown on SurfaceFlinger. */
    static synchronized boolean onScreen(PanelView view) {
        return LOADED && view == owner && onScreenNative();
    }

    /**
     * Called from the link's thread when the pictures' size is new (its first, or another);
     * the panel lays out again by it. The main thread's, where there is one to post to.
     */
    private static void onFrameSize() {
        PanelView view = owner;
        if (view != null) view.post(view::layoutByFrameSize);
    }

    /** Called when the layer's first frame transaction completes on SurfaceFlinger. */
    private static void onLayerShown() {
        PanelView view = owner;
        if (view != null) view.post(view::onLayerShown);
    }

    /** How many pictures a second the layer gets at most: what it asks the screen to refresh at. */
    static synchronized void frameRate(PanelView view, float hz) {
        if (view == owner) setFrameRate(hz);
    }

    /** Renewed as the finger moves. Only wait for a commit when the two clocks match. */
    static synchronized void drag(PanelView view, int guestHz) {
        if (view != owner || Build.VERSION.SDK_INT < 31) return;
        Display d = view.getDisplay();
        float hz = d == null ? 0 : d.getRefreshRate();
        setPacing(ScrollPacing.dragWaitNanos(guestHz, hz), ScrollPacing.STOPPED_MS * 1_000_000L, true);
    }

    /** No end-of-scroll event on the link. Cover the fast part after a flick. */
    static synchronized void fling(PanelView view, boolean start) {
        if (view != owner || Build.VERSION.SDK_INT < 31) return;
        Display d = start ? view.getDisplay() : null;
        // Use the screen's rate at lift, not the guest's (which can be higher).
        long period = d == null ? 0 : Math.round(1e9 / Math.max(60, d.getRefreshRate()));
        setPacing(period, 1_250_000_000L, false);
    }

    /**
     * PunkVI 2.4: whether the frames the host presents are upscaled into the panel's own
     * resolution by the FSR1 pass before they reach the layer (a panel smaller than the
     * screen's pixels shows the reference's edges, not the compositor's plain stretch).
     * Off by default; the panel says at each layout.
     */
    static synchronized void upscale(PanelView view, boolean on) {
        if (view == owner) setUpscale(on);
    }

    private static native void setUpscale(boolean on);

    private static native void setPacing(long periodNanos, long durationNanos, boolean drag);

    private static native void setSurface(Surface surface, SurfaceControl parent);

    private static native void setFrameRate(float hz);

    private static native void setAlpha(float alpha);

    private static native long frameCount();

    private static native long frameSizeNative();

    private static native boolean onScreenNative();

    private static native void setPanel(int left, int top, int width, int height, boolean on);

    private DisplayLink() {}
}
