/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.app.Presentation;
import android.content.Context;
import android.graphics.Color;
import android.graphics.SurfaceTexture;
import android.hardware.display.DisplayManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;
import android.view.Display;
import android.view.Surface;
import android.view.TextureView;
import android.view.View;
import android.view.ViewGroup;
import android.widget.FrameLayout;

import java.util.ArrayDeque;
import java.util.ArrayList;

/** Hosts an OBS Projector / Multiview render target on an Android external Presentation display. */
public final class ObsPresentationHost implements TextureView.SurfaceTextureListener {
    private static final String TAG = "OBS-presentation";
    private static final Handler ui = new Handler(Looper.getMainLooper());

    private static final class Retired {
        final int generation;
        final Surface surface;
        final SurfaceTexture texture;

        Retired(int generation, Surface surface, SurfaceTexture texture) {
            this.generation = generation;
            this.surface = surface;
            this.texture = texture;
        }

        void release() {
            surface.release();
            texture.release();
        }
    }

    private final Context activityContext;
    private final int displayId;
    private final long id;
    private final ArrayDeque<Retired> retired = new ArrayDeque<>();
    private Presentation presentation;
    private TextureView view;
    private Surface surface;
    private int generation;
    private boolean closed;

    private static native void nativeSurfaceChanged(long id, Surface surface, int width, int height, int generation);
    private static native void nativeDisplayDismissed(long id);

    /** Return connected external Presentation displays as "displayId|name|width|height". */
    public static String[] listExternalDisplays(Context context) {
        if (context == null)
            return new String[0];
        DisplayManager dm = (DisplayManager) context.getSystemService(Context.DISPLAY_SERVICE);
        if (dm == null)
            return new String[0];

        Display[] displays = dm.getDisplays(DisplayManager.DISPLAY_CATEGORY_PRESENTATION);
        if (displays == null || displays.length == 0)
            return new String[0];

        ArrayList<String> out = new ArrayList<>();
        for (Display d : displays) {
            if (d == null || d.getDisplayId() == Display.DEFAULT_DISPLAY)
                continue;
            int w = 0;
            int h = 0;
            try {
                Display.Mode mode = d.getMode();
                if (mode != null) {
                    w = mode.getPhysicalWidth();
                    h = mode.getPhysicalHeight();
                }
            } catch (Exception ignored) {
            }
            if (w <= 0 || h <= 0) {
                w = 1920;
                h = 1080;
            }
            String name = d.getName();
            if (name == null || name.trim().isEmpty()) {
                name = "External Display " + d.getDisplayId();
            } else {
                name = name.replace('|', ' ').trim();
            }
            out.add(d.getDisplayId() + "|" + name + "|" + w + "|" + h);
        }
        return out.toArray(new String[0]);
    }

    public ObsPresentationHost(Context activityContext, int displayId, long id) {
        this.activityContext = activityContext;
        this.displayId = displayId;
        this.id = id;
        ui.post(this::mount);
    }

    private synchronized void mount() {
        if (closed || activityContext == null)
            return;

        DisplayManager dm = (DisplayManager) activityContext.getSystemService(Context.DISPLAY_SERVICE);
        Display target = dm != null ? dm.getDisplay(displayId) : null;
        if (target == null) {
            Log.w(TAG, "External display " + displayId + " not found");
            nativeDisplayDismissed(id);
            return;
        }

        try {
            presentation = new Presentation(activityContext, target) {
                @Override
                protected void onCreate(Bundle savedInstanceState) {
                    super.onCreate(savedInstanceState);
                    FrameLayout root = new FrameLayout(getContext());
                    root.setBackgroundColor(Color.BLACK);
                    TextureView tv = new TextureView(getContext());
                    tv.setFocusable(false);
                    tv.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
                    tv.setSurfaceTextureListener(ObsPresentationHost.this);
                    root.addView(tv, new FrameLayout.LayoutParams(
                            ViewGroup.LayoutParams.MATCH_PARENT,
                            ViewGroup.LayoutParams.MATCH_PARENT));
                    synchronized (ObsPresentationHost.this) {
                        view = tv;
                    }
                    setContentView(root);
                }

                @Override
                protected void onStop() {
                    super.onStop();
                    boolean notify;
                    synchronized (ObsPresentationHost.this) {
                        notify = !closed;
                    }
                    if (notify) {
                        nativeDisplayDismissed(id);
                    }
                }
            };
            presentation.show();
            Log.i(TAG, "Presentation shown on external display " + displayId);
        } catch (Exception e) {
            Log.e(TAG, "Failed to show Presentation on display " + displayId, e);
            presentation = null;
            nativeDisplayDismissed(id);
        }
    }

    @Override
    public synchronized void onSurfaceTextureAvailable(SurfaceTexture texture, int width, int height) {
        if (closed)
            return;
        surface = new Surface(texture);
        nativeSurfaceChanged(id, surface, width, height, ++generation);
    }

    @Override
    public synchronized void onSurfaceTextureSizeChanged(SurfaceTexture texture, int width, int height) {
        if (closed || surface == null)
            return;
        nativeSurfaceChanged(id, surface, width, height, generation);
    }

    @Override
    public synchronized boolean onSurfaceTextureDestroyed(SurfaceTexture texture) {
        if (surface == null)
            return true;

        Surface old = surface;
        surface = null;
        if (closed) {
            old.release();
            return true;
        }

        retired.add(new Retired(++generation, old, texture));
        nativeSurfaceChanged(id, null, 0, 0, generation);
        return false;
    }

    @Override
    public void onSurfaceTextureUpdated(SurfaceTexture texture) {}

    public synchronized void releaseRetired(int throughGeneration) {
        while (!retired.isEmpty() && retired.peek().generation <= throughGeneration)
            retired.remove().release();
    }

    public synchronized void close() {
        closed = true;
        releaseRetired(Integer.MAX_VALUE);
        final Presentation p = presentation;
        presentation = null;
        view = null;
        if (p != null) {
            ui.post(() -> {
                try {
                    if (p.isShowing())
                        p.dismiss();
                } catch (Exception ignored) {
                }
            });
        }
    }
}
