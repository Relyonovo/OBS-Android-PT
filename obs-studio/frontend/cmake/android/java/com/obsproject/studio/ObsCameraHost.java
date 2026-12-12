/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.annotation.SuppressLint;
import android.content.Context;
import android.graphics.ImageFormat;
import android.hardware.camera2.CameraAccessException;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraConstrainedHighSpeedCaptureSession;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.OutputConfiguration;
import android.hardware.camera2.params.SessionConfiguration;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.util.Log;
import android.util.Range;
import android.util.Size;
import android.util.SizeF;
import android.view.Surface;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashMap;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.Executor;
import java.util.concurrent.atomic.AtomicLong;

/**
 * Unified, non-blocking, per-session Java Camera2 bridge for both regular and constrained high-speed sessions.
 *
 * Each start() allocates an independent session ID and passes camera Open/Close ownership through a per-camera
 * Handler slot so switches and retries never race against an asynchronous CameraDevice.onClosed().
 * Camera enumeration, capability queries, openCamera(), and createCaptureSession() all run via official
 * Java Camera2 APIs without linking libcamera2ndk.
 */
public final class ObsCameraHost {
    private static final String TAG = "ObsCamera";

    // Path bitmask constants kept in sync with camera2-jni.h
    public static final int PATH_GPU_PRIVATE = 1 << 0;
    public static final int PATH_GPU_YUV = 1 << 1;
    public static final int PATH_HIGH_SPEED = 1 << 2;
    public static final int PATH_CPU_YUV = 1 << 3;

    // Keep these values in sync with camera2_session_state.
    private static final int STARTING = 0;
    private static final int CAPTURING = 3;
    private static final int FAILURE_RETRY = 1;
    private static final int FAILURE_OUTPUT = 2;

    private static final Object THREAD_LOCK = new Object();
    private static HandlerThread sThread;
    private static Handler sHandler;

    private static final Object CACHE_LOCK = new Object();
    private static volatile String[] sCameraListCache;
    private static String[] sLastRawIds;
    private static boolean sAvailabilityRegistered = false;
    private static final ConcurrentHashMap<String, int[]> MODE_CACHE = new ConcurrentHashMap<>();

    private static final AtomicLong NEXT_ID = new AtomicLong(0);
    private static final ConcurrentHashMap<Long, SessionState> SESSIONS = new ConcurrentHashMap<>();

    // Only the camera Handler accesses these maps. Keep the owner until CameraDevice.onClosed().
    private static final Map<String, SessionState> OWNERS = new HashMap<>();
    private static final Map<String, SessionState> PENDING = new HashMap<>();

    private static final class SessionState {
        final long id;
        final String cameraId;
        final CameraManager manager;
        final int fpsLo;
        final int fpsHi;
        final boolean highSpeed;
        final boolean fpsIsSessionKey;
        final Object lock = new Object();

        Surface surface;
        CameraDevice device;
        CameraCaptureSession session;
        float zoomRatio;
        volatile boolean closed = false;
        volatile int state = STARTING;
        volatile String error = "";

        SessionState(long id, CameraManager manager, String cameraId, Surface surface, int fpsLo, int fpsHi,
                boolean highSpeed, boolean fpsIsSessionKey, float zoomRatio) {
            this.id = id;
            this.manager = manager;
            this.cameraId = cameraId;
            this.surface = surface;
            this.fpsLo = fpsLo;
            this.fpsHi = fpsHi;
            this.highSpeed = highSpeed;
            this.fpsIsSessionKey = fpsIsSessionKey;
            this.zoomRatio = zoomRatio > 0.0f ? zoomRatio : 1.0f;
        }
    }

    private ObsCameraHost() {}

    private static native void nativeOnSessionState(long sessionId, int state);

    // Publish while holding st.lock so stop() can discard the native entry
    // after every in-flight notification for this session is complete.
    private static void markFailedLocked(SessionState st, int failure, String message) {
        if (st.closed || st.state == FAILURE_RETRY || st.state == FAILURE_OUTPUT) return;
        st.error = message != null ? message : "unknown error";
        publishStateLocked(st, failure);
    }

    private static void publishStateLocked(SessionState st, int state) {
        if (st.closed) return;
        st.state = state;
        try {
            nativeOnSessionState(st.id, state);
        } catch (UnsatisfiedLinkError ignored) {
            // Older native hosts read getState() directly.
        }
    }

    private static Handler ensureHandler() {
        synchronized (THREAD_LOCK) {
            if (sThread == null || !sThread.isAlive()) {
                sThread = new HandlerThread("ObsCamera");
                sThread.setDaemon(true);
                sThread.start();
                sHandler = new Handler(sThread.getLooper());
            }
            return sHandler;
        }
    }

    public static String lastError(long sessionId) {
        final SessionState st = SESSIONS.get(sessionId);
        return (st != null && st.error != null) ? st.error : "";
    }

    public static int getState(long sessionId) {
        final SessionState st = SESSIONS.get(sessionId);
        return st == null ? FAILURE_RETRY : st.state;
    }

    private static void invalidateCacheIfIdListChanged(CameraManager manager) {
        try {
            final String[] currentIds = manager.getCameraIdList();
            synchronized (CACHE_LOCK) {
                if (sLastRawIds != null && Arrays.equals(sLastRawIds, currentIds)) {
                    return;
                }
                sCameraListCache = null;
                sLastRawIds = currentIds;
                MODE_CACHE.clear();
            }
        } catch (Throwable ignored) {
        }
    }

    private static void ensureAvailabilityCallback(CameraManager manager) {
        synchronized (CACHE_LOCK) {
            if (sAvailabilityRegistered) {
                return;
            }
            sAvailabilityRegistered = true;
        }
        try {
            manager.registerAvailabilityCallback(new CameraManager.AvailabilityCallback() {
                @Override
                public void onCameraAvailable(String cameraId) {
                    invalidateCacheIfIdListChanged(manager);
                }

                @Override
                public void onCameraUnavailable(String cameraId) {
                    invalidateCacheIfIdListChanged(manager);
                }
            }, ensureHandler());
        } catch (Throwable t) {
            synchronized (CACHE_LOCK) {
                sAvailabilityRegistered = false;
            }
            Log.w(TAG, "registerAvailabilityCallback failed: " + t.getMessage());
        }
    }

    /**
     * Enumerates available cameras via Java CameraManager (cached until camera ID list changes).
     * Each entry is formatted as: id\tfacing\torientation\tfocal35mm\tlogicalMulti\tzoomMin\tzoomMax
     * Returns null if CameraManager cannot be queried.
     */
    public static String[] listCameras(Context ctx) {
        if (ctx == null) {
            return null;
        }
        final String[] cached = sCameraListCache;
        if (cached != null) {
            return cached;
        }
        try {
            final CameraManager manager = (CameraManager) ctx.getSystemService(Context.CAMERA_SERVICE);
            if (manager == null) {
                return null;
            }
            ensureAvailabilityCallback(manager);
            final String[] ids = manager.getCameraIdList();
            if (ids == null) {
                return null;
            }
            final String[] out = new String[ids.length];
            for (int i = 0; i < ids.length; i++) {
                final String id = ids[i] != null ? ids[i] : "";
                int facing = -1;
                int orientation = -1;
                int focal35mm = 0;
                int logicalMulti = 0;
                float zoomMin = 1.0f;
                float zoomMax = 1.0f;
                try {
                    final CameraCharacteristics chars = manager.getCameraCharacteristics(id);
                    final Integer facingVal = chars.get(CameraCharacteristics.LENS_FACING);
                    if (facingVal != null) {
                        facing = facingVal;
                    }
                    final Integer orientVal = chars.get(CameraCharacteristics.SENSOR_ORIENTATION);
                    if (orientVal != null) {
                        orientation = orientVal;
                    }
                    final float[] focals = chars.get(CameraCharacteristics.LENS_INFO_AVAILABLE_FOCAL_LENGTHS);
                    final SizeF phys = chars.get(CameraCharacteristics.SENSOR_INFO_PHYSICAL_SIZE);
                    if (focals != null && focals.length >= 1 && focals[0] > 0.0f && phys != null
                            && phys.getWidth() > 0.0f && phys.getHeight() > 0.0f) {
                        final double diag = Math.hypot(phys.getWidth(), phys.getHeight());
                        if (diag > 0.1) {
                            focal35mm = (int) Math.round((double) focals[0] * 43.2666 / diag);
                        }
                    }
                    final int[] caps = chars.get(CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES);
                    if (caps != null) {
                        for (int cap : caps) {
                            if (cap == CameraCharacteristics.REQUEST_AVAILABLE_CAPABILITIES_LOGICAL_MULTI_CAMERA) {
                                logicalMulti = 1;
                                break;
                            }
                        }
                    }
                    if (Build.VERSION.SDK_INT >= 30) {
                        final Range<Float> zrange = chars.get(CameraCharacteristics.CONTROL_ZOOM_RATIO_RANGE);
                        if (zrange != null && zrange.getLower() != null && zrange.getUpper() != null
                                && zrange.getLower() > 0.0f && zrange.getUpper() >= zrange.getLower()) {
                            zoomMin = zrange.getLower();
                            zoomMax = zrange.getUpper();
                        }
                    }
                } catch (Throwable t) {
                    Log.w(TAG, "listCameras(" + id + ") characteristics failed: " + t.getMessage());
                }
                out[i] = String.format(Locale.US, "%s\t%d\t%d\t%d\t%d\t%.4f\t%.4f",
                        id, facing, orientation, focal35mm, logicalMulti, zoomMin, zoomMax);
            }
            synchronized (CACHE_LOCK) {
                sLastRawIds = ids;
                sCameraListCache = out;
            }
            return out;
        } catch (Throwable t) {
            Log.w(TAG, "listCameras failed: " + t.getMessage());
            return null;
        }
    }

    private static final class SizeCap {
        final int w;
        final int h;
        boolean hasPrivate;
        boolean hasYuv;
        int maxPrivateFps = Integer.MAX_VALUE;
        int maxYuvFps = Integer.MAX_VALUE;

        SizeCap(int w, int h) {
            this.w = w;
            this.h = h;
        }
    }

    private static final class ModeEntry {
        final int w;
        final int h;
        final int lo;
        final int hi;
        int mask;

        ModeEntry(int w, int h, int lo, int hi, int mask) {
            this.w = w;
            this.h = h;
            this.lo = lo;
            this.hi = hi;
            this.mask = mask;
        }
    }

    private static int queryMaxFps(StreamConfigurationMap map, int format, Size sz) {
        try {
            final long minDurNs = map.getOutputMinFrameDuration(format, sz);
            if (minDurNs > 0L) {
                return Math.max(1, (int) Math.round(1_000_000_000.0 / (double) minDurNs));
            }
        } catch (Throwable ignored) {
        }
        return Integer.MAX_VALUE;
    }

    private static void mergeMode(Map<String, ModeEntry> modes, int w, int h, int lo, int hi, int mask) {
        if (mask == 0 || w <= 0 || h <= 0) {
            return;
        }
        final String key = w + "x" + h + "@" + lo + "-" + hi;
        final ModeEntry existing = modes.get(key);
        if (existing != null) {
            existing.mask |= mask;
        } else {
            modes.put(key, new ModeEntry(w, h, lo, hi, mask));
        }
    }

    /**
     * Builds the normalized executable mode table combining ImageFormat.PRIVATE, ImageFormat.YUV_420_888,
     * getOutputMinFrameDuration(), AE FPS ranges, constrained high-speed configs, and session-key support.
     * Layout: [numModes, fpsIsSessionKey, w0, h0, lo0, hi0, mask0, ...]
     */
    public static int[] getCameraModes(Context ctx, String cameraId) {
        if (ctx == null || cameraId == null || cameraId.isEmpty()) {
            return new int[0];
        }
        final int[] cached = MODE_CACHE.get(cameraId);
        if (cached != null) {
            return cached;
        }
        try {
            final CameraManager manager = (CameraManager) ctx.getSystemService(Context.CAMERA_SERVICE);
            if (manager == null) {
                return new int[0];
            }
            ensureAvailabilityCallback(manager);
            final CameraCharacteristics chars = manager.getCameraCharacteristics(cameraId);
            final StreamConfigurationMap map = chars.get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);

            final Map<Long, SizeCap> sizeCaps = new LinkedHashMap<>();
            if (map != null) {
                final Size[] privSizes = map.getOutputSizes(ImageFormat.PRIVATE);
                if (privSizes != null) {
                    for (Size sz : privSizes) {
                        if (sz != null && sz.getWidth() > 0 && sz.getHeight() > 0) {
                            final long key = (((long) sz.getWidth()) << 32) | (sz.getHeight() & 0xffffffffL);
                            SizeCap cap = sizeCaps.get(key);
                            if (cap == null) {
                                cap = new SizeCap(sz.getWidth(), sz.getHeight());
                                sizeCaps.put(key, cap);
                            }
                            cap.hasPrivate = true;
                            cap.maxPrivateFps = queryMaxFps(map, ImageFormat.PRIVATE, sz);
                        }
                    }
                }
                final Size[] yuvSizes = map.getOutputSizes(ImageFormat.YUV_420_888);
                if (yuvSizes != null) {
                    for (Size sz : yuvSizes) {
                        if (sz != null && sz.getWidth() > 0 && sz.getHeight() > 0) {
                            final long key = (((long) sz.getWidth()) << 32) | (sz.getHeight() & 0xffffffffL);
                            SizeCap cap = sizeCaps.get(key);
                            if (cap == null) {
                                cap = new SizeCap(sz.getWidth(), sz.getHeight());
                                sizeCaps.put(key, cap);
                            }
                            cap.hasYuv = true;
                            cap.maxYuvFps = queryMaxFps(map, ImageFormat.YUV_420_888, sz);
                        }
                    }
                }
            }

            final Range<Integer>[] aeRanges = chars.get(CameraCharacteristics.CONTROL_AE_AVAILABLE_TARGET_FPS_RANGES);
            final Map<String, ModeEntry> modeMap = new LinkedHashMap<>();
            for (SizeCap cap : sizeCaps.values()) {
                final int outputPaths = (cap.hasPrivate ? PATH_GPU_PRIVATE : 0)
                        | (cap.hasYuv ? (PATH_GPU_YUV | PATH_CPU_YUV) : 0);
                int pathsWithAe = 0;
                if (aeRanges != null) {
                    for (Range<Integer> r : aeRanges) {
                        if (r == null || r.getLower() == null || r.getUpper() == null) {
                            continue;
                        }
                        final int lo = r.getLower();
                        final int hi = r.getUpper();
                        if (lo <= 0 || hi < lo) {
                            continue;
                        }
                        int mask = 0;
                        if (cap.hasPrivate && hi <= cap.maxPrivateFps) {
                            mask |= PATH_GPU_PRIVATE;
                        }
                        if (cap.hasYuv && hi <= cap.maxYuvFps) {
                            mask |= PATH_GPU_YUV | PATH_CPU_YUV;
                        }
                        mergeMode(modeMap, cap.w, cap.h, lo, hi, mask);
                        pathsWithAe |= mask;
                    }
                }
                // A frame-rate range can fit one output format without fitting the other.
                mergeMode(modeMap, cap.w, cap.h, 0, 0, outputPaths & ~pathsWithAe);
            }

            if (map != null) {
                final Size[] hsSizes = map.getHighSpeedVideoSizes();
                if (hsSizes != null) {
                    for (Size sz : hsSizes) {
                        if (sz == null || sz.getWidth() <= 0 || sz.getHeight() <= 0) {
                            continue;
                        }
                        final Range<Integer>[] ranges = map.getHighSpeedVideoFpsRangesFor(sz);
                        if (ranges == null) {
                            continue;
                        }
                        for (Range<Integer> r : ranges) {
                            if (r != null && r.getLower() != null && r.getUpper() != null) {
                                final int lo = r.getLower();
                                final int hi = r.getUpper();
                                if (lo > 0 && hi >= 60 && lo <= hi) {
                                    mergeMode(modeMap, sz.getWidth(), sz.getHeight(), lo, hi, PATH_HIGH_SPEED);
                                }
                            }
                        }
                    }
                }
            }

            final List<ModeEntry> modes = new ArrayList<>(modeMap.values());
            Collections.sort(modes, (a, b) -> {
                final long areaA = (long) a.w * (long) a.h;
                final long areaB = (long) b.w * (long) b.h;
                if (areaA != areaB) {
                    return Long.compare(areaB, areaA);
                }
                if (a.w != b.w) {
                    return Integer.compare(b.w, a.w);
                }
                if (a.hi != b.hi) {
                    return Integer.compare(a.hi, b.hi);
                }
                return Integer.compare(a.lo, b.lo);
            });

            int fpsIsSessionKey = 0;
            if (Build.VERSION.SDK_INT >= 28) {
                final List<CaptureRequest.Key<?>> sessionKeys = chars.getAvailableSessionKeys();
                if (sessionKeys != null) {
                    for (CaptureRequest.Key<?> key : sessionKeys) {
                        if (CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE.equals(key)) {
                            fpsIsSessionKey = 1;
                            break;
                        }
                    }
                }
            }

            final int numModes = modes.size();
            final int[] out = new int[2 + numModes * 5];
            out[0] = numModes;
            out[1] = fpsIsSessionKey;
            int idx = 2;
            for (ModeEntry m : modes) {
                out[idx++] = m.w;
                out[idx++] = m.h;
                out[idx++] = m.lo;
                out[idx++] = m.hi;
                out[idx++] = m.mask;
            }
            MODE_CACHE.put(cameraId, out);
            return out;
        } catch (Throwable t) {
            Log.w(TAG, "getCameraModes(" + cameraId + ") failed: " + t.getMessage());
            return new int[0];
        }
    }

    /**
     * Starts an asynchronous capture session (regular or constrained high-speed) for one source.
     * Returns a positive session ID immediately without blocking the caller, or 0 on invalid arguments.
     * Ownership of {@code surface} is taken only when returning a non-zero ID.
     */
    @SuppressLint("MissingPermission")
    public static long start(Context ctx, String cameraId, Surface surface, int fpsLo, int fpsHi,
            boolean highSpeed, boolean fpsIsSessionKey, float zoomRatio) {
        if (ctx == null || cameraId == null || cameraId.isEmpty() || surface == null || !surface.isValid()) {
            Log.w(TAG, "start rejected: invalid arguments (ctx/cameraId/surface)");
            return 0L;
        }
        if (highSpeed) {
            if (fpsLo <= 0 || fpsHi < fpsLo) {
                Log.w(TAG, "start rejected: invalid high-speed fps range " + fpsLo + "-" + fpsHi);
                return 0L;
            }
        } else if ((fpsLo != 0 || fpsHi != 0) && (fpsLo <= 0 || fpsHi < fpsLo)) {
            Log.w(TAG, "start rejected: invalid fps range " + fpsLo + "-" + fpsHi);
            return 0L;
        }

        final CameraManager manager = (CameraManager) ctx.getSystemService(Context.CAMERA_SERVICE);
        if (manager == null) {
            Log.w(TAG, "start rejected: CameraManager unavailable");
            return 0L;
        }

        final Handler handler = ensureHandler();
        final long id = NEXT_ID.incrementAndGet();
        final SessionState st = new SessionState(
                id, manager, cameraId, surface, fpsLo, fpsHi, highSpeed, fpsIsSessionKey, zoomRatio);
        SESSIONS.put(id, st);

        if (!handler.post(() -> startOnHandler(st, handler))) {
            SESSIONS.remove(id);
            return 0L;
        }
        return id;
    }

    private static void startOnHandler(SessionState st, Handler handler) {
        if (st.closed) return;

        final SessionState owner = OWNERS.get(st.cameraId);
        if (owner != null) {
            final SessionState waiting = PENDING.get(st.cameraId);
            if ((!owner.closed && (owner.state == STARTING || owner.state == CAPTURING))
                    || (waiting != null && !waiting.closed)) {
                failSession(st, FAILURE_RETRY, "camera busy: " + st.cameraId);
            } else {
                PENDING.put(st.cameraId, st);
            }
            return;
        }

        OWNERS.put(st.cameraId, st);
        openAsync(st, handler);
    }

    private static void releaseOwner(SessionState st, Handler handler) {
        if (!OWNERS.remove(st.cameraId, st)) return;
        final SessionState next = PENDING.remove(st.cameraId);
        if (next != null) startOnHandler(next, handler);
    }

    @SuppressLint("MissingPermission")
    private static void openAsync(SessionState st, Handler handler) {
        if (st.closed) {
            releaseOwner(st, handler);
            return;
        }
        try {
            st.manager.openCamera(st.cameraId, new CameraDevice.StateCallback() {
                @Override
                public void onOpened(CameraDevice camera) {
                    Surface targetSurface;
                    synchronized (st.lock) {
                        if (st.closed) {
                            safeCloseDevice(camera);
                            return;
                        }
                        st.device = camera;
                        targetSurface = st.surface;
                    }
                    if (targetSurface == null || !targetSurface.isValid()) {
                        failSession(st, FAILURE_OUTPUT, "surface invalidated before configure");
                        return;
                    }
                    configureSessionAsync(st, camera, targetSurface, handler);
                }

                @Override
                public void onDisconnected(CameraDevice camera) {
                    Log.w(TAG, "session#" + st.id + " camera disconnected: " + st.cameraId);
                    synchronized (st.lock) {
                        if (st.device == camera) {
                            st.device = null;
                        }
                        safeCloseDevice(camera);
                        markFailedLocked(st, FAILURE_RETRY, "camera disconnected");
                    }
                }

                @Override
                public void onError(CameraDevice camera, int error) {
                    Log.w(TAG, "session#" + st.id + " camera error=" + error + " id=" + st.cameraId);
                    synchronized (st.lock) {
                        if (st.device == camera) {
                            st.device = null;
                        }
                        safeCloseDevice(camera);
                        markFailedLocked(st, FAILURE_RETRY, "camera error=" + error);
                    }
                }

                @Override
                public void onClosed(CameraDevice camera) {
                    releaseOwner(st, handler);
                }
            }, handler);
        } catch (CameraAccessException | RuntimeException e) {
            failSession(st, FAILURE_RETRY, "openCamera threw: " + e.getMessage());
            releaseOwner(st, handler);
        }
    }

    private static void configureSessionAsync(SessionState st, CameraDevice device, Surface surface, Handler handler) {
        final Executor executor = handler::post;
        try {
            final OutputConfiguration outCfg = new OutputConfiguration(surface);
            final int sessionType = st.highSpeed
                    ? SessionConfiguration.SESSION_HIGH_SPEED
                    : SessionConfiguration.SESSION_REGULAR;
            final SessionConfiguration sessCfg = new SessionConfiguration(
                    sessionType,
                    Collections.singletonList(outCfg),
                    executor,
                    new CameraCaptureSession.StateCallback() {
                        @Override
                        public void onConfigured(CameraCaptureSession session) {
                            if (st.highSpeed && !(session instanceof CameraConstrainedHighSpeedCaptureSession)) {
                                safeCloseSession(session);
                                failSession(st, FAILURE_OUTPUT, "session is not CameraConstrainedHighSpeedCaptureSession");
                                return;
                            }
                            CameraDevice dev;
                            Surface surf;
                            synchronized (st.lock) {
                                if (st.closed || st.device != device) {
                                    safeCloseSession(session);
                                    return;
                                }
                                st.session = session;
                                dev = st.device;
                                surf = st.surface;
                            }
                            if (dev == null || surf == null || !surf.isValid()) {
                                failSession(st, FAILURE_OUTPUT, "device/surface gone before repeating request");
                                return;
                            }
                            try {
                                submitRepeating(st, session, dev, surf, handler);
                                synchronized (st.lock) {
                                    if (st.closed || st.session != session) return;
                                    publishStateLocked(st, CAPTURING);
                                }
                                Log.i(TAG, "session#" + st.id + (st.highSpeed ? " high-speed" : " regular")
                                        + " capture started: camera=" + st.cameraId
                                        + " fps=" + st.fpsLo + "-" + st.fpsHi);
                            } catch (CameraAccessException | RuntimeException e) {
                                failSession(st, failureForRequest(e),
                                        "repeating(" + st.fpsLo + "-" + st.fpsHi + ") threw: " + e.getMessage());
                            }
                        }

                        @Override
                        public void onConfigureFailed(CameraCaptureSession session) {
                            safeCloseSession(session);
                            failSession(st, FAILURE_OUTPUT,
                                    (st.highSpeed ? "high-speed" : "regular") + " session configure failed");
                        }
                    });
            if (!st.highSpeed && st.fpsIsSessionKey && st.fpsLo > 0 && st.fpsHi >= st.fpsLo) {
                try {
                    final CaptureRequest.Builder sp = device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
                    sp.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, new Range<>(st.fpsLo, st.fpsHi));
                    sessCfg.setSessionParameters(sp.build());
                } catch (Throwable t) {
                    Log.w(TAG, "session#" + st.id + " setSessionParameters failed: " + t.getMessage());
                }
            }
            device.createCaptureSession(sessCfg);
        } catch (CameraAccessException | RuntimeException e) {
            failSession(st, failureForRequest(e),
                    "createCaptureSession(" + (st.highSpeed ? "HIGH_SPEED" : "REGULAR")
                            + ") threw: " + e.getMessage());
        }
    }

    private static int failureForRequest(Exception e) {
        return e instanceof IllegalArgumentException ? FAILURE_OUTPUT : FAILURE_RETRY;
    }

    private static void failSession(SessionState st, int failure, String msg) {
        synchronized (st.lock) {
            if (st.closed || st.state == FAILURE_RETRY || st.state == FAILURE_OUTPUT) return;
            if (st.session != null) safeCloseSession(st.session);
            if (st.device != null) safeCloseDevice(st.device);
            st.session = null;
            st.device = null;
            markFailedLocked(st, failure, msg);
        }
        Log.w(TAG, "session#" + st.id + " failed (" + st.cameraId + " " + st.fpsLo + "-" + st.fpsHi + "): " + msg);
    }

    private static void submitRepeating(SessionState st, CameraCaptureSession session,
            CameraDevice dev, Surface surf, Handler handler) throws CameraAccessException {
        final float zoom;
        synchronized (st.lock) {
            if (st.closed || st.session != session) {
                return;
            }
            zoom = st.zoomRatio;
        }
        final CaptureRequest.Builder builder = dev.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
        builder.addTarget(surf);
        builder.set(CaptureRequest.CONTROL_MODE, CaptureRequest.CONTROL_MODE_AUTO);
        if (st.fpsHi > 0 && st.fpsLo > 0) {
            builder.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, new Range<>(st.fpsLo, st.fpsHi));
        }
        if (Build.VERSION.SDK_INT >= 30 && zoom > 0.0f) {
            builder.set(CaptureRequest.CONTROL_ZOOM_RATIO, zoom);
        }
        if (st.highSpeed) {
            final CameraConstrainedHighSpeedCaptureSession hsSession =
                    (CameraConstrainedHighSpeedCaptureSession) session;
            final List<CaptureRequest> burst = hsSession.createHighSpeedRequestList(builder.build());
            synchronized (st.lock) {
                if (st.closed || st.session != session) {
                    return;
                }
            }
            hsSession.setRepeatingBurst(burst, null, handler);
        } else {
            final CaptureRequest req = builder.build();
            synchronized (st.lock) {
                if (st.closed || st.session != session) {
                    return;
                }
            }
            session.setRepeatingRequest(req, null, handler);
        }
    }

    /**
     * Updates CONTROL_ZOOM_RATIO live on a running session without restarting capture.
     */
    public static void setZoomRatio(long sessionId, float zoomRatio) {
        if (sessionId <= 0 || zoomRatio <= 0.0f) {
            return;
        }
        final SessionState st = SESSIONS.get(sessionId);
        if (st == null) {
            return;
        }
        final CameraCaptureSession sess;
        final CameraDevice dev;
        final Surface surf;
        synchronized (st.lock) {
            if (st.closed) {
                return;
            }
            st.zoomRatio = zoomRatio;
            sess = st.session;
            dev = st.device;
            surf = st.surface;
        }
        if (sess != null && dev != null && surf != null && surf.isValid()) {
            final Handler handler = ensureHandler();
            handler.post(() -> {
                try {
                    submitRepeating(st, sess, dev, surf, handler);
                } catch (Throwable t) {
                    Log.w(TAG, "session#" + st.id + " setZoomRatio(" + zoomRatio + ") failed: " + t.getMessage());
                }
            });
        }
    }

    /**
     * Stops only the session identified by {@code sessionId}.
     * Initiates device shutdown before native code deletes the reader. The camera Handler
     * keeps the ownership slot until onClosed(), so a successor cannot open it early.
     */
    public static void stop(long sessionId, String reason) {
        if (sessionId <= 0) {
            return;
        }
        final SessionState st = SESSIONS.remove(sessionId);
        if (st == null) {
            return;
        }

        final CameraCaptureSession sess;
        final CameraDevice dev;
        final Surface surf;
        synchronized (st.lock) {
            st.closed = true;
            sess = st.session;
            dev = st.device;
            surf = st.surface;
            st.session = null;
            st.device = null;
            st.surface = null;
        }

        if (sess != null) {
            try {
                sess.stopRepeating();
            } catch (Throwable ignored) {
            }
            safeCloseSession(sess);
        }
        if (dev != null) {
            safeCloseDevice(dev);
        }
        if (surf != null) {
            try {
                surf.release();
            } catch (Throwable ignored) {
            }
        }
        ensureHandler().post(() -> PENDING.remove(st.cameraId, st));
        Log.i(TAG, "session#" + sessionId + " capture stopped (" + (reason != null ? reason : "") + ")");
    }

    private static void safeCloseSession(CameraCaptureSession session) {
        try {
            session.close();
        } catch (Throwable ignored) {
        }
    }

    private static void safeCloseDevice(CameraDevice device) {
        try {
            device.close();
        } catch (Throwable ignored) {
        }
    }
}
