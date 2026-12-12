/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Android 全局悬浮窗快捷控制宿主（Issue #53）：
 *   * 收起态：46dp 磨砂深色悬浮球，内嵌 OBS 图标与状态光环/角标，静置 3 秒自动半透明避让，
 *     支持单指拖拽与松手缓动吸边；
 *   * 展开态：紧贴停靠侧展开的圆角快捷控制胶囊，内含矢量图标圆钮 + 精简标签（直播/录制/
 *     暂停继续/存回放/设置/主界面/收起），带按压缩放反馈与点外部自动收起；
 *   * 全屏录屏避让：默认在屏幕采集处于直播/录制输出期间自动从 WindowManager 移除，避免录进
 *     画面或因 FLAG_SECURE 产生黑块（期间仍可通过通知栏快捷按钮控制）。
 */
package com.obsproject.studio;

import android.animation.ValueAnimator;
import android.content.Context;
import android.content.Intent;
import android.content.res.Configuration;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PixelFormat;
import android.graphics.RectF;
import android.graphics.drawable.GradientDrawable;
import android.net.Uri;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.util.DisplayMetrics;
import android.util.Log;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewConfiguration;
import android.view.WindowManager;
import android.view.animation.DecelerateInterpolator;
import android.widget.FrameLayout;
import android.widget.HorizontalScrollView;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.TextView;

import com.obsproject.studio.R;

import java.util.Locale;

public final class ObsFloatingControlsHost {
    private static final String TAG = "OBS-floating";
    private static final Handler MAIN_HANDLER = new Handler(Looper.getMainLooper());
    private static final long IDLE_TUCK_DELAY_MS = 2600L;
    private static final long LOW_PROFILE_TUCK_DELAY_MS = 1400L;
    private static final float IDLE_TUCK_ALPHA = 0.66f;
    private static final float LOW_PROFILE_TUCK_ALPHA = 0.38f;

    private static volatile boolean desiredEnabled = false;
    private static volatile boolean desiredHideOnScreenCapture = false;
    private static volatile int currentActionFlags = 0;
    private static volatile String appLocale = "";

    private static Context appContext = null;
    private static WindowManager wm = null;
    /* 双独立窗口架构：
     *   1) hostView（悬浮球）：尺寸恒定 50dp×50dp，绝不触发 WindowManager 缩放，彻底杜绝 Surface 缩窄时的左右跳位；
     *   2) panelHost（展开胶囊）：展开时按最终尺寸创建，从停靠边平滑缩放淡入；收起时先平滑缩回停靠边至完全透明再移除。 */
    private static FrameLayout hostView = null;
    private static WindowManager.LayoutParams layoutParams = null;
    private static FrameLayout panelHost = null;
    private static WindowManager.LayoutParams panelLayoutParams = null;
    private static FrameLayout closingPanelHost = null;
    private static ValueAnimator snapAnimator = null;
    private static boolean expanded = false;
    private static boolean edgeTucked = false;
    private static boolean bubbleDragging = false;
    private static boolean lowProfileCaptureMode = false;
    private static int renderedActionFlags = -1;
    private static boolean renderedNativeActionReady = false;
    private static String renderedLocale = "";

    /* 收起态悬浮球就地更新引用 */
    private static View bubbleRoot = null;
    private static GradientDrawable bubbleOrbBg = null;
    private static ImageView bubbleLogoView = null;
    private static IconGlyphView bubblePauseView = null;
    private static View bubbleDotView = null;
    private static GradientDrawable bubbleDotBg = null;

    /* 展开态胶囊就地更新引用 */
    private static HorizontalScrollView expandedScroll = null;
    private static LinearLayout expandedBar = null;

    /* 记住悬浮球停靠侧与垂直位置比例，旋转屏幕或重绘后保持就手位置 */
    private static boolean dockRight = true;
    private static float savedYFraction = 0.34f;

    private static final Runnable IDLE_TUCK_RUNNABLE = new Runnable() {
        @Override
        public void run() {
            if (!expanded && !bubbleDragging && !edgeTucked && hostView != null) {
                tuckToEdgeOnMain();
            }
        }
    };

    private ObsFloatingControlsHost() {}

    /**
     * Android 14 (API 34)+ 原生支持单应用 MediaProjection 采集（全局悬浮窗不会录入单应用视频）。
     * 录屏时默认以低透明紧贴边缘形态保留悬浮窗，用户也可在设置中手动开启录屏自动隐藏。
     */
    public static boolean supportsSingleAppCapture() {
        return Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE;
    }

    private static float targetTuckAlpha() {
        return lowProfileCaptureMode ? LOW_PROFILE_TUCK_ALPHA : IDLE_TUCK_ALPHA;
    }

    private static long targetIdleTuckDelayMs() {
        return lowProfileCaptureMode ? LOW_PROFILE_TUCK_DELAY_MS : IDLE_TUCK_DELAY_MS;
    }

    public static boolean canDrawOverlays(Context ctx) {
        if (ctx == null)
            return false;
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.M)
            return true;
        return Settings.canDrawOverlays(ctx.getApplicationContext());
    }

    public static void requestOverlayPermission(Context ctx) {
        if (ctx == null || Build.VERSION.SDK_INT < Build.VERSION_CODES.M)
            return;
        final Context app = ctx.getApplicationContext();
        if (Settings.canDrawOverlays(app))
            return;
        MAIN_HANDLER.post(new Runnable() {
            @Override
            public void run() {
                try {
                    Intent it = new Intent(Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                            Uri.parse("package:" + app.getPackageName()));
                    it.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK);
                    app.startActivity(it);
                } catch (Throwable t) {
                    Log.w(TAG, "打开悬浮窗权限设置页失败: " + t);
                }
            }
        });
    }

    public static void setAppLocale(String bcp47Locale) {
        appLocale = bcp47Locale == null ? "" : bcp47Locale.trim();
        MAIN_HANDLER.post(new Runnable() {
            @Override
            public void run() {
                if (hostView != null && appContext != null)
                    syncVisibleContentOnMain();
            }
        });
    }

    static void onNativeActionReadyChanged() {
        MAIN_HANDLER.post(new Runnable() {
            @Override
            public void run() {
                if (hostView != null && appContext != null)
                    syncVisibleContentOnMain();
            }
        });
    }

    public static void syncState(final Context ctx, final boolean enabled,
                                 final boolean hideOnScreenCapture, final int actionFlags) {
        desiredEnabled = enabled;
        desiredHideOnScreenCapture = hideOnScreenCapture;
        currentActionFlags = actionFlags;
        if (ctx != null)
            appContext = ctx.getApplicationContext();
        MAIN_HANDLER.post(new Runnable() {
            @Override
            public void run() {
                applyStateOnMain();
            }
        });
    }

    public static void shutdown() {
        desiredEnabled = false;
        MAIN_HANDLER.post(new Runnable() {
            @Override
            public void run() {
                removeViewOnMain();
                expanded = false;
            }
        });
    }

    private static void applyStateOnMain() {
        final Context ctx = appContext;
        if (ctx == null || !desiredEnabled || !canDrawOverlays(ctx)) {
            removeViewOnMain();
            expanded = false;
            return;
        }
        /* 直播、录制、回放缓存均会把采集画面编码进输出，整屏投影期间一律纳入自动隐藏判定 */
        final boolean outputActive = (currentActionFlags & (
                ObsForegroundService.ACTION_FLAG_STREAMING
                | ObsForegroundService.ACTION_FLAG_RECORDING
                | ObsForegroundService.ACTION_FLAG_REPLAY_ACTIVE)) != 0;
        final boolean screenCaptureOutput = ObsProjectionHost.projectionActive() && outputActive;
        final boolean hideForScreenCapture = desiredHideOnScreenCapture && screenCaptureOutput;
        if (hideForScreenCapture) {
            lowProfileCaptureMode = false;
            removeViewOnMain();
            expanded = false;
            return;
        }
        /* 低版本 Android（API <= 33）用户主动取消“自动隐藏”且处于全屏录屏输出时，启用低打扰贴边形态 */
        final boolean nextLowProfile = !supportsSingleAppCapture() && screenCaptureOutput;
        final boolean lowProfileChanged = (nextLowProfile != lowProfileCaptureMode);
        lowProfileCaptureMode = nextLowProfile;

        if (hostView == null) {
            showBubbleWindowOnMain();
        } else if (renderedActionFlags != currentActionFlags
                || renderedNativeActionReady != ObsForegroundService.isNativeActionReady()
                || !appLocale.equals(renderedLocale)) {
            syncVisibleContentOnMain();
        }
        if (lowProfileChanged && hostView != null && !expanded && !bubbleDragging) {
            if (edgeTucked) {
                hostView.animate().alpha(targetTuckAlpha()).setDuration(180).start();
            } else if (lowProfileCaptureMode) {
                scheduleIdleTuck(800L);
            }
        }
    }

    private static Context localizedContext(Context base) {
        final String tag = appLocale;
        if (tag == null || tag.isEmpty())
            return base;
        try {
            final Locale loc = Locale.forLanguageTag(tag);
            if (loc.getLanguage().isEmpty())
                return base;
            final Configuration cfg = new Configuration(base.getResources().getConfiguration());
            cfg.setLocale(loc);
            return base.createConfigurationContext(cfg);
        } catch (Throwable ignored) {
            return base;
        }
    }

    private static int dp(Context ctx, float value) {
        return Math.round(TypedValue.applyDimension(
                TypedValue.COMPLEX_UNIT_DIP, value, ctx.getResources().getDisplayMetrics()));
    }

    private static DisplayMetrics displayMetrics(Context ctx) {
        DisplayMetrics dm = new DisplayMetrics();
        WindowManager manager = (WindowManager) ctx.getSystemService(Context.WINDOW_SERVICE);
        if (manager != null && manager.getDefaultDisplay() != null) {
            manager.getDefaultDisplay().getMetrics(dm);
        } else {
            dm = ctx.getResources().getDisplayMetrics();
        }
        return dm;
    }

    private static void scheduleIdleTuck(long delayMs) {
        MAIN_HANDLER.removeCallbacks(IDLE_TUCK_RUNNABLE);
        if (!expanded && hostView != null) {
            MAIN_HANDLER.postDelayed(IDLE_TUCK_RUNNABLE, delayMs);
        }
    }

    private static void cancelIdleTuck() {
        MAIN_HANDLER.removeCallbacks(IDLE_TUCK_RUNNABLE);
    }

    private static void cancelSnapAnimator() {
        if (snapAnimator != null) {
            snapAnimator.cancel();
            snapAnimator = null;
        }
    }

    private static int bubbleOuterPx(Context ctx) {
        return dp(ctx, 50);
    }

    private static int tuckOffsetPx(Context ctx) {
        return dp(ctx, 20);
    }

    private static int bubblePoppedX(Context ctx) {
        return dp(ctx, 10);
    }

    private static int bubbleFlushX() {
        return 0;
    }

    private static int dockedGravity() {
        return Gravity.TOP | (dockRight ? Gravity.END : Gravity.START);
    }

    private static void animateBubbleDockState(final Context ctx, final int toX,
                                               final float toTransX, final float toAlpha,
                                               long durationMs) {
        if (hostView == null || layoutParams == null || wm == null || bubbleRoot == null || expanded)
            return;
        cancelSnapAnimator();
        final FrameLayout animHost = hostView;
        final View animBubble = bubbleRoot;
        final int fromX = layoutParams.x;
        final float fromTransX = animBubble.getTranslationX();
        final float fromAlpha = animHost.getAlpha();
        animHost.animate().cancel();
        snapAnimator = ValueAnimator.ofFloat(0f, 1f);
        snapAnimator.setDuration(durationMs);
        snapAnimator.setInterpolator(new DecelerateInterpolator());
        snapAnimator.addUpdateListener(new ValueAnimator.AnimatorUpdateListener() {
            @Override
            public void onAnimationUpdate(ValueAnimator anim) {
                if (layoutParams == null || wm == null || hostView != animHost
                        || bubbleRoot != animBubble || expanded) {
                    return;
                }
                float f = (Float) anim.getAnimatedValue();
                layoutParams.x = Math.round(fromX + (toX - fromX) * f);
                animBubble.setTranslationX(fromTransX + (toTransX - fromTransX) * f);
                animHost.setAlpha(fromAlpha + (toAlpha - fromAlpha) * f);
                try {
                    wm.updateViewLayout(animHost, layoutParams);
                } catch (Throwable ignored) {}
            }
        });
        snapAnimator.start();
    }

    private static void tuckToEdgeOnMain() {
        final Context ctx = appContext;
        if (ctx == null || hostView == null || layoutParams == null || bubbleRoot == null || expanded)
            return;
        cancelIdleTuck();
        edgeTucked = true;
        float targetTrans = dockRight ? tuckOffsetPx(ctx) : -tuckOffsetPx(ctx);
        animateBubbleDockState(ctx, bubbleFlushX(), targetTrans, targetTuckAlpha(), 260);
    }

    private static void untuckFromEdgeOnMain() {
        final Context ctx = appContext;
        if (ctx == null || hostView == null || layoutParams == null || bubbleRoot == null || expanded)
            return;
        cancelIdleTuck();
        edgeTucked = false;
        animateBubbleDockState(ctx, bubblePoppedX(ctx), 0f, 1.0f, 200);
        scheduleIdleTuck(lowProfileCaptureMode ? LOW_PROFILE_TUCK_DELAY_MS : 3000L);
    }

    private static void repositionForConfigChangeOnMain() {
        final Context ctx = appContext;
        if (ctx == null || wm == null || hostView == null || layoutParams == null || bubbleDragging)
            return;
        cancelSnapAnimator();
        removePanelWindowImmediate();
        expanded = false;
        populateBubbleLayoutParams(ctx, layoutParams);
        hostView.setVisibility(View.VISIBLE);
        if (bubbleRoot != null) {
            bubbleRoot.animate().cancel();
            bubbleRoot.setAlpha(1f);
            bubbleRoot.setScaleX(1f);
            bubbleRoot.setScaleY(1f);
            if (edgeTucked) {
                bubbleRoot.setTranslationX(dockRight ? tuckOffsetPx(ctx) : -tuckOffsetPx(ctx));
                hostView.setAlpha(targetTuckAlpha());
            } else {
                bubbleRoot.setTranslationX(0f);
                hostView.setAlpha(1.0f);
            }
        }
        try {
            wm.updateViewLayout(hostView, layoutParams);
        } catch (Throwable ignored) {}
    }

    private static int overlayWindowType() {
        return Build.VERSION.SDK_INT >= Build.VERSION_CODES.O
                ? WindowManager.LayoutParams.TYPE_APPLICATION_OVERLAY
                : WindowManager.LayoutParams.TYPE_PHONE;
    }

    private static int computeBubbleY(Context ctx) {
        DisplayMetrics dm = displayMetrics(ctx);
        int minY = dp(ctx, 36);
        int maxY = Math.max(minY, dm.heightPixels - dp(ctx, 68));
        return Math.max(minY, Math.min(maxY, Math.round(dm.heightPixels * savedYFraction)));
    }

    private static void populateBubbleLayoutParams(Context ctx, WindowManager.LayoutParams lp) {
        lp.flags = WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN;
        lp.width = WindowManager.LayoutParams.WRAP_CONTENT;
        lp.height = WindowManager.LayoutParams.WRAP_CONTENT;
        lp.gravity = dockedGravity();
        lp.x = edgeTucked ? bubbleFlushX() : bubblePoppedX(ctx);
        lp.y = computeBubbleY(ctx);
    }

    private static WindowManager.LayoutParams createBubbleLayoutParams(Context ctx) {
        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.WRAP_CONTENT,
                overlayWindowType(),
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN,
                PixelFormat.TRANSLUCENT);
        populateBubbleLayoutParams(ctx, lp);
        return lp;
    }

    private static WindowManager.LayoutParams createPanelLayoutParams(Context ctx) {
        DisplayMetrics dm = displayMetrics(ctx);
        int bubbleY = (layoutParams != null) ? layoutParams.y : computeBubbleY(ctx);
        int minY = dp(ctx, 28);
        int maxY = Math.max(minY, dm.heightPixels - dp(ctx, 88));
        /* 与悬浮球垂直居中对齐（含 6dp 上边距给阴影留空间，让收起键正好落在悬浮球原位） */
        int panelY = Math.max(minY, Math.min(maxY, bubbleY - dp(ctx, 15)));

        WindowManager.LayoutParams lp = new WindowManager.LayoutParams(
                WindowManager.LayoutParams.WRAP_CONTENT,
                WindowManager.LayoutParams.WRAP_CONTENT,
                overlayWindowType(),
                WindowManager.LayoutParams.FLAG_NOT_FOCUSABLE
                        | WindowManager.LayoutParams.FLAG_LAYOUT_IN_SCREEN
                        | WindowManager.LayoutParams.FLAG_WATCH_OUTSIDE_TOUCH,
                PixelFormat.TRANSLUCENT);
        lp.gravity = dockedGravity();
        lp.x = Math.max(0, bubblePoppedX(ctx) - dp(ctx, 6));
        lp.y = panelY;
        return lp;
    }

    private static final class HostFrameLayout extends FrameLayout {
        HostFrameLayout(Context ctx) {
            super(ctx);
            setClipChildren(true);
            setClipToPadding(true);
        }

        @Override
        protected void onConfigurationChanged(Configuration newConfig) {
            super.onConfigurationChanged(newConfig);
            MAIN_HANDLER.post(new Runnable() {
                @Override
                public void run() {
                    repositionForConfigChangeOnMain();
                }
            });
        }
    }

    private static void safeRemoveWindow(View v) {
        if (wm == null || v == null)
            return;
        try {
            wm.removeViewImmediate(v);
        } catch (Throwable t) {
            try {
                wm.removeView(v);
            } catch (Throwable ignored) {}
        }
    }

    private static void removePanelWindowImmediate() {
        if (expandedScroll != null)
            expandedScroll.animate().cancel();
        if (panelHost != null) {
            panelHost.animate().cancel();
            safeRemoveWindow(panelHost);
        }
        if (closingPanelHost != null) {
            closingPanelHost.animate().cancel();
            safeRemoveWindow(closingPanelHost);
        }
        panelHost = null;
        panelLayoutParams = null;
        closingPanelHost = null;
        expandedScroll = null;
        expandedBar = null;
    }

    private static void showBubbleWindowOnMain() {
        final Context ctx = appContext;
        if (ctx == null)
            return;
        if (wm == null)
            wm = (WindowManager) ctx.getSystemService(Context.WINDOW_SERVICE);
        if (wm == null)
            return;
        try {
            expanded = false;
            layoutParams = createBubbleLayoutParams(ctx);
            hostView = new HostFrameLayout(ctx);
            View content = buildBubbleView(ctx);
            FrameLayout.LayoutParams clp = (FrameLayout.LayoutParams) content.getLayoutParams();
            clp.gravity = dockedGravity();
            hostView.addView(content, clp);
            if (edgeTucked) {
                content.setTranslationX(dockRight ? tuckOffsetPx(ctx) : -tuckOffsetPx(ctx));
                hostView.setAlpha(targetTuckAlpha());
            } else {
                hostView.setAlpha(1.0f);
            }
            renderedActionFlags = currentActionFlags;
            renderedNativeActionReady = ObsForegroundService.isNativeActionReady();
            renderedLocale = appLocale;
            wm.addView(hostView, layoutParams);
            if (!edgeTucked)
                scheduleIdleTuck(targetIdleTuckDelayMs());
        } catch (Throwable t) {
            Log.e(TAG, "添加悬浮窗失败: " + t, t);
            clearViewRefs();
        }
    }

    private static void syncVisibleContentOnMain() {
        final Context ctx = appContext;
        if (ctx == null || hostView == null)
            return;
        if (bubbleRoot != null && bubbleOrbBg != null) {
            applyBubbleVisualState(ctx);
        }
        if (expanded && expandedBar != null && panelHost != null && panelLayoutParams != null) {
            populateExpandedBar(ctx, expandedBar);
            if (panelLayoutParams.width != WindowManager.LayoutParams.WRAP_CONTENT) {
                panelLayoutParams.width = WindowManager.LayoutParams.WRAP_CONTENT;
                try {
                    wm.updateViewLayout(panelHost, panelLayoutParams);
                } catch (Throwable ignored) {}
            }
        }
        renderedActionFlags = currentActionFlags;
        renderedNativeActionReady = ObsForegroundService.isNativeActionReady();
        renderedLocale = appLocale;
    }

    private static void expandPanelOnMain() {
        final Context ctx = appContext;
        if (ctx == null || wm == null || hostView == null || expanded)
            return;
        cancelSnapAnimator();
        cancelIdleTuck();
        removePanelWindowImmediate();
        expanded = true;
        edgeTucked = false;
        bubbleDragging = false;

        try {
            final FrameLayout pHost = new FrameLayout(ctx);
            int padH = dp(ctx, 6);
            int padTop = dp(ctx, 6);
            int padBottom = dp(ctx, 10);
            pHost.setPadding(padH, padTop, padH, padBottom);
            pHost.setClipChildren(false);
            pHost.setClipToPadding(false);
            pHost.setOnTouchListener(new View.OnTouchListener() {
                @Override
                public boolean onTouch(View v, MotionEvent ev) {
                    if (ev.getActionMasked() == MotionEvent.ACTION_OUTSIDE) {
                        collapsePanelOnMain();
                        return true;
                    }
                    return false;
                }
            });
            final View panelView = buildExpandedPanel(ctx);
            FrameLayout.LayoutParams plp = new FrameLayout.LayoutParams(
                    FrameLayout.LayoutParams.WRAP_CONTENT, FrameLayout.LayoutParams.WRAP_CONTENT);
            plp.gravity = dockedGravity();
            pHost.addView(panelView, plp);
            /* 首帧先置全透明，等 PreDraw 拿到准确宽高后再从停靠边平滑绽放，绝不出现未缩放闪帧 */
            pHost.setAlpha(0f);

            final WindowManager.LayoutParams wmLp = createPanelLayoutParams(ctx);
            panelHost = pHost;
            panelLayoutParams = wmLp;
            renderedActionFlags = currentActionFlags;
            renderedNativeActionReady = ObsForegroundService.isNativeActionReady();
            renderedLocale = appLocale;
            wm.addView(pHost, wmLp);

            final boolean rightAnchored = dockRight;
            panelView.getViewTreeObserver().addOnPreDrawListener(new android.view.ViewTreeObserver.OnPreDrawListener() {
                @Override
                public boolean onPreDraw() {
                    panelView.getViewTreeObserver().removeOnPreDrawListener(this);
                    if (panelHost != pHost)
                        return true;
                    panelView.setPivotX(rightAnchored ? panelView.getWidth() : 0f);
                    panelView.setPivotY(panelView.getHeight() * 0.5f);
                    panelView.setScaleX(0.72f);
                    panelView.setScaleY(0.84f);
                    panelView.setAlpha(0f);
                    pHost.setAlpha(1f);
                    panelView.animate()
                            .alpha(1f)
                            .scaleX(1f)
                            .scaleY(1f)
                            .setDuration(180)
                            .setInterpolator(new DecelerateInterpolator(2.2f))
                            .start();
                    return true;
                }
            });

            /* 悬浮球同步柔和缩隐，保持原窗口不动不销毁 */
            if (bubbleRoot != null) {
                final View bView = bubbleRoot;
                final FrameLayout bHost = hostView;
                bView.animate().cancel();
                bView.animate()
                        .alpha(0f)
                        .scaleX(0.72f)
                        .scaleY(0.72f)
                        .setDuration(100)
                        .setInterpolator(new DecelerateInterpolator())
                        .withEndAction(new Runnable() {
                            @Override
                            public void run() {
                                if (expanded && hostView == bHost) {
                                    bHost.setVisibility(View.INVISIBLE);
                                }
                            }
                        })
                        .start();
            }
        } catch (Throwable t) {
            Log.e(TAG, "展开悬浮面板失败: " + t, t);
            expanded = false;
            removePanelWindowImmediate();
            if (hostView != null) {
                hostView.setVisibility(View.VISIBLE);
                hostView.setAlpha(1f);
            }
        }
    }

    private static void collapsePanelOnMain() {
        final Context ctx = appContext;
        if (!expanded)
            return;
        expanded = false;
        edgeTucked = false;

        final FrameLayout outgoingHost = panelHost;
        final View outgoingView = expandedScroll;
        panelHost = null;
        panelLayoutParams = null;
        expandedScroll = null;
        expandedBar = null;

        if (closingPanelHost != null && closingPanelHost != outgoingHost) {
            closingPanelHost.animate().cancel();
            safeRemoveWindow(closingPanelHost);
        }
        closingPanelHost = outgoingHost;

        if (outgoingHost != null && outgoingView != null && ctx != null) {
            final boolean rightAnchored = dockRight;
            outgoingView.animate().cancel();
            outgoingView.setPivotX(rightAnchored ? outgoingView.getWidth() : 0f);
            outgoingView.setPivotY(outgoingView.getHeight() * 0.5f);
            outgoingView.animate()
                    .alpha(0f)
                    .scaleX(0.72f)
                    .scaleY(0.84f)
                    .setDuration(145)
                    .setInterpolator(new DecelerateInterpolator(1.8f))
                    .withEndAction(new Runnable() {
                        @Override
                        public void run() {
                            safeRemoveWindow(outgoingHost);
                            if (closingPanelHost == outgoingHost)
                                closingPanelHost = null;
                        }
                    })
                    .start();
        } else if (outgoingHost != null) {
            safeRemoveWindow(outgoingHost);
            if (closingPanelHost == outgoingHost)
                closingPanelHost = null;
        }

        /* 悬浮球就在原停靠边原地显现并柔和弹回，绝不会跨越屏幕跳位 */
        if (hostView != null && bubbleRoot != null) {
            hostView.animate().cancel();
            hostView.setAlpha(1f);
            hostView.setVisibility(View.VISIBLE);
            bubbleRoot.animate().cancel();
            bubbleRoot.setTranslationX(0f);
            bubbleRoot.setAlpha(0f);
            bubbleRoot.setScaleX(0.76f);
            bubbleRoot.setScaleY(0.76f);
            bubbleRoot.animate()
                    .alpha(1f)
                    .scaleX(1f)
                    .scaleY(1f)
                    .setStartDelay(30)
                    .setDuration(155)
                    .setInterpolator(new DecelerateInterpolator(1.8f))
                    .start();
            scheduleIdleTuck(targetIdleTuckDelayMs());
        }
    }

    private static void clearViewRefs() {
        hostView = null;
        layoutParams = null;
        panelHost = null;
        panelLayoutParams = null;
        closingPanelHost = null;
        renderedActionFlags = -1;
        expanded = false;
        edgeTucked = false;
        bubbleDragging = false;
        bubbleRoot = null;
        bubbleOrbBg = null;
        bubbleLogoView = null;
        bubblePauseView = null;
        bubbleDotView = null;
        bubbleDotBg = null;
        expandedScroll = null;
        expandedBar = null;
    }

    private static void removeViewOnMain() {
        cancelIdleTuck();
        cancelSnapAnimator();
        removePanelWindowImmediate();
        if (bubbleRoot != null)
            bubbleRoot.animate().cancel();
        if (hostView != null) {
            hostView.animate().cancel();
            safeRemoveWindow(hostView);
        }
        clearViewRefs();
    }

    /* ===================== 自定义抗锯齿矢量图标绘制 ===================== */

    private enum Glyph {
        STREAM,
        RECORD_START,
        RECORD_STOP,
        PAUSE,
        RESUME,
        REPLAY,
        HOME,
        CLOSE
    }

    private static final class IconGlyphView extends View {
        private final Glyph glyph;
        private final int color;
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Path path = new Path();
        private final RectF rect = new RectF();

        IconGlyphView(Context ctx, Glyph glyph, int color) {
            super(ctx);
            this.glyph = glyph;
            this.color = color;
        }

        @Override
        protected void onDraw(Canvas canvas) {
            super.onDraw(canvas);
            final float w = getWidth();
            final float h = getHeight();
            final float cx = w * 0.5f;
            final float cy = h * 0.5f;
            final float s = Math.min(w, h);
            final float sw = Math.max(1.5f, s * 0.095f);

            paint.reset();
            paint.setAntiAlias(true);
            paint.setColor(color);
            paint.setStrokeCap(Paint.Cap.ROUND);
            paint.setStrokeJoin(Paint.Join.ROUND);

            switch (glyph) {
                case STREAM: {
                    /* 直播广播波纹：中心实心圆点 + 左右双层对称弧 */
                    paint.setStyle(Paint.Style.FILL);
                    canvas.drawCircle(cx, cy, s * 0.13f, paint);

                    paint.setStyle(Paint.Style.STROKE);
                    paint.setStrokeWidth(sw);
                    float r1 = s * 0.27f;
                    rect.set(cx - r1, cy - r1, cx + r1, cy + r1);
                    canvas.drawArc(rect, -42, 84, false, paint);
                    canvas.drawArc(rect, 138, 84, false, paint);

                    float r2 = s * 0.43f;
                    rect.set(cx - r2, cy - r2, cx + r2, cy + r2);
                    canvas.drawArc(rect, -46, 92, false, paint);
                    canvas.drawArc(rect, 134, 92, false, paint);
                    break;
                }
                case RECORD_START: {
                    /* 录制：清晰圆环 + 中心实心红点 */
                    paint.setStyle(Paint.Style.STROKE);
                    paint.setStrokeWidth(sw);
                    canvas.drawCircle(cx, cy, s * 0.38f, paint);
                    paint.setStyle(Paint.Style.FILL);
                    canvas.drawCircle(cx, cy, s * 0.21f, paint);
                    break;
                }
                case RECORD_STOP: {
                    /* 停止：圆角实心方块 */
                    paint.setStyle(Paint.Style.FILL);
                    float half = s * 0.26f;
                    rect.set(cx - half, cy - half, cx + half, cy + half);
                    canvas.drawRoundRect(rect, s * 0.08f, s * 0.08f, paint);
                    break;
                }
                case PAUSE: {
                    /* 暂停：两条圆角竖杠 */
                    paint.setStyle(Paint.Style.FILL);
                    float bw = s * 0.14f;
                    float bh = s * 0.50f;
                    float gap = s * 0.12f;
                    float cr = bw * 0.45f;
                    rect.set(cx - gap - bw, cy - bh * 0.5f, cx - gap, cy + bh * 0.5f);
                    canvas.drawRoundRect(rect, cr, cr, paint);
                    rect.set(cx + gap, cy - bh * 0.5f, cx + gap + bw, cy + bh * 0.5f);
                    canvas.drawRoundRect(rect, cr, cr, paint);
                    break;
                }
                case RESUME: {
                    /* 继续：居中视觉修正三角形 */
                    paint.setStyle(Paint.Style.FILL);
                    path.reset();
                    float left = cx - s * 0.18f;
                    float right = cx + s * 0.28f;
                    float top = cy - s * 0.28f;
                    float bottom = cy + s * 0.28f;
                    path.moveTo(left, top);
                    path.lineTo(right, cy);
                    path.lineTo(left, bottom);
                    path.close();
                    canvas.drawPath(path, paint);
                    break;
                }
                case REPLAY: {
                    /* 保存回放：270° 逆时针圆弧 + 箭头 */
                    paint.setStyle(Paint.Style.STROKE);
                    paint.setStrokeWidth(sw);
                    float r = s * 0.34f;
                    rect.set(cx - r, cy - r, cx + r, cy + r);
                    canvas.drawArc(rect, -60, 290, false, paint);
                    /* 顶部回指箭头 */
                    float ax = cx - r * 0.5f;
                    float ay = cy - r * 0.86f;
                    canvas.drawLine(ax, ay, ax - s * 0.14f, ay + s * 0.10f, paint);
                    canvas.drawLine(ax, ay, ax + s * 0.14f, ay + s * 0.08f, paint);
                    break;
                }
                case HOME: {
                    /* 返回主界面：圆角方框 + 右上拉起箭头 */
                    paint.setStyle(Paint.Style.STROKE);
                    paint.setStrokeWidth(sw);
                    float half = s * 0.32f;
                    rect.set(cx - half, cy - half, cx + half, cy + half);
                    canvas.drawRoundRect(rect, s * 0.10f, s * 0.10f, paint);
                    canvas.drawLine(cx - s * 0.10f, cy + s * 0.10f, cx + s * 0.16f, cy - s * 0.16f, paint);
                    canvas.drawLine(cx + s * 0.02f, cy - s * 0.16f, cx + s * 0.16f, cy - s * 0.16f, paint);
                    canvas.drawLine(cx + s * 0.16f, cy - s * 0.16f, cx + s * 0.16f, cy - s * 0.02f, paint);
                    break;
                }
                case CLOSE: {
                    /* 收起：纤细对称 × */
                    paint.setStyle(Paint.Style.STROKE);
                    paint.setStrokeWidth(sw * 0.95f);
                    float d = s * 0.24f;
                    canvas.drawLine(cx - d, cy - d, cx + d, cy + d, paint);
                    canvas.drawLine(cx + d, cy - d, cx - d, cy + d, paint);
                    break;
                }
            }
        }
    }

    /* ===================== 收起态：磨砂悬浮球 ===================== */

    private static void applyBubbleVisualState(Context ctx) {
        if (bubbleOrbBg == null || bubbleLogoView == null || bubblePauseView == null
                || bubbleDotView == null || bubbleDotBg == null) {
            return;
        }
        final ObsForegroundService.QuickActionState qa =
                ObsForegroundService.resolveQuickActionState(currentActionFlags);

        final int ringColor;
        final int dotColor;
        if (qa.streaming || (qa.recording && !qa.recPaused)) {
            ringColor = Color.argb(235, 239, 68, 68);
            dotColor = Color.rgb(239, 68, 68);
        } else if (qa.recording && qa.recPaused) {
            ringColor = Color.argb(235, 245, 158, 11);
            dotColor = Color.rgb(245, 158, 11);
        } else if (qa.replayActive) {
            ringColor = Color.argb(220, 59, 130, 246);
            dotColor = Color.rgb(59, 130, 246);
        } else {
            ringColor = Color.argb(95, 255, 255, 255);
            dotColor = 0;
        }

        bubbleOrbBg.setStroke(dp(ctx, 1.5f), ringColor);
        final boolean showPause = qa.recording && qa.recPaused && !qa.streaming;
        bubblePauseView.setVisibility(showPause ? View.VISIBLE : View.GONE);
        bubbleLogoView.setVisibility(showPause ? View.GONE : View.VISIBLE);

        if (dotColor != 0) {
            bubbleDotBg.setColor(dotColor);
            bubbleDotView.setVisibility(View.VISIBLE);
        } else {
            bubbleDotView.setVisibility(View.GONE);
        }
    }

    private static View buildBubbleView(final Context ctx) {
        final int outerSize = dp(ctx, 50);
        final int orbSize = dp(ctx, 44);
        final FrameLayout container = new FrameLayout(ctx);
        container.setLayoutParams(new FrameLayout.LayoutParams(outerSize, outerSize));

        final FrameLayout orb = new FrameLayout(ctx);
        FrameLayout.LayoutParams orbLp = new FrameLayout.LayoutParams(orbSize, orbSize, Gravity.CENTER);
        orb.setLayoutParams(orbLp);

        GradientDrawable orbBg = new GradientDrawable();
        orbBg.setShape(GradientDrawable.OVAL);
        orbBg.setColor(Color.argb(232, 20, 23, 31));
        orb.setBackground(orbBg);
        orb.setElevation(dp(ctx, 6));

        IconGlyphView pauseGlyph = new IconGlyphView(ctx, Glyph.PAUSE, Color.rgb(251, 191, 36));
        int pauseIconSz = dp(ctx, 20);
        orb.addView(pauseGlyph, new FrameLayout.LayoutParams(pauseIconSz, pauseIconSz, Gravity.CENTER));

        ImageView logo = new ImageView(ctx);
        logo.setImageResource(R.drawable.obs_launcher);
        logo.setScaleType(ImageView.ScaleType.FIT_CENTER);
        int logoIconSz = dp(ctx, 26);
        orb.addView(logo, new FrameLayout.LayoutParams(logoIconSz, logoIconSz, Gravity.CENTER));
        container.addView(orb);

        /* 靠内侧顶部状态指示小圆点：即使悬浮球半嵌入屏幕边缘，也能清晰看到直播/录制/暂停/回放状态 */
        View dot = new View(ctx);
        int dotSz = dp(ctx, 11);
        GradientDrawable dotBg = new GradientDrawable();
        dotBg.setShape(GradientDrawable.OVAL);
        dotBg.setStroke(dp(ctx, 2), Color.argb(240, 20, 23, 31));
        dot.setBackground(dotBg);
        FrameLayout.LayoutParams dotLp = new FrameLayout.LayoutParams(
                dotSz, dotSz, Gravity.TOP | (dockRight ? Gravity.START : Gravity.END));
        dotLp.topMargin = dp(ctx, 2);
        dotLp.leftMargin = dp(ctx, 2);
        dotLp.rightMargin = dp(ctx, 2);
        dot.setElevation(dp(ctx, 7));
        container.addView(dot, dotLp);

        bubbleRoot = container;
        bubbleOrbBg = orbBg;
        bubbleLogoView = logo;
        bubblePauseView = pauseGlyph;
        bubbleDotView = dot;
        bubbleDotBg = dotBg;
        applyBubbleVisualState(ctx);

        final int touchSlop = ViewConfiguration.get(ctx).getScaledTouchSlop();
        container.setOnTouchListener(new View.OnTouchListener() {
            private float downRawX, downRawY;
            private int startX, startY;
            private boolean startDockRight = true;
            private boolean dragging = false;

            @Override
            public boolean onTouch(View v, MotionEvent ev) {
                if (layoutParams == null || wm == null || hostView == null)
                    return false;
                switch (ev.getActionMasked()) {
                    case MotionEvent.ACTION_DOWN:
                        cancelIdleTuck();
                        cancelSnapAnimator();
                        downRawX = ev.getRawX();
                        downRawY = ev.getRawY();
                        startX = layoutParams.x;
                        startY = layoutParams.y;
                        startDockRight = dockRight;
                        dragging = false;
                        bubbleDragging = false;
                        orb.animate().scaleX(0.92f).scaleY(0.92f).setDuration(80).start();
                        return true;
                    case MotionEvent.ACTION_MOVE: {
                        float dx = ev.getRawX() - downRawX;
                        float dy = ev.getRawY() - downRawY;
                        if (!dragging && (Math.abs(dx) > touchSlop || Math.abs(dy) > touchSlop)) {
                            dragging = true;
                            bubbleDragging = true;
                            if (edgeTucked) {
                                edgeTucked = false;
                                container.setTranslationX(0f);
                                hostView.setAlpha(1.0f);
                            }
                        }
                        if (dragging) {
                            DisplayMetrics dm = displayMetrics(ctx);
                            int hostW = hostView.getWidth() > 0 ? hostView.getWidth() : outerSize;
                            int hostH = hostView.getHeight() > 0 ? hostView.getHeight() : outerSize;
                            /* layoutParams.x 始终表示距当前停靠侧边缘的距离：靠右时右移减小、左移增大 */
                            int deltaFromEdge = startDockRight ? Math.round(-dx) : Math.round(dx);
                            int nx = Math.max(0, Math.min(dm.widthPixels - hostW, startX + deltaFromEdge));
                            int ny = Math.max(dp(ctx, 24),
                                    Math.min(dm.heightPixels - hostH - dp(ctx, 24), Math.round(startY + dy)));
                            layoutParams.x = nx;
                            layoutParams.y = ny;
                            try {
                                wm.updateViewLayout(hostView, layoutParams);
                            } catch (Throwable ignored) {}
                        }
                        return true;
                    }
                    case MotionEvent.ACTION_UP:
                    case MotionEvent.ACTION_CANCEL:
                        orb.animate().scaleX(1f).scaleY(1f).setDuration(100).start();
                        bubbleDragging = false;
                        if (!dragging && ev.getActionMasked() == MotionEvent.ACTION_UP) {
                            if (edgeTucked) {
                                /* 贴壁嵌入态点击一下：先平滑弹出到屏幕内侧，防误触且方便再次点击展开或拖拽 */
                                untuckFromEdgeOnMain();
                            } else {
                                expandPanelOnMain();
                            }
                        } else if (!dragging && edgeTucked) {
                            /* 嵌入态被系统手势取消时保持原贴壁嵌入位置 */
                            tuckToEdgeOnMain();
                        } else {
                            DisplayMetrics dm = displayMetrics(ctx);
                            int hostW = hostView.getWidth() > 0 ? hostView.getWidth() : outerSize;
                            int screenLeft = startDockRight
                                    ? Math.max(0, dm.widthPixels - hostW - layoutParams.x)
                                    : layoutParams.x;
                            boolean newDockRight = (screenLeft + hostW / 2) >= dm.widthPixels / 2;
                            if (newDockRight != dockRight) {
                                dockRight = newDockRight;
                                layoutParams.gravity = dockedGravity();
                                layoutParams.x = dockRight
                                        ? Math.max(0, dm.widthPixels - hostW - screenLeft)
                                        : Math.max(0, screenLeft);
                                if (container.getLayoutParams() instanceof FrameLayout.LayoutParams) {
                                    FrameLayout.LayoutParams clp =
                                            (FrameLayout.LayoutParams) container.getLayoutParams();
                                    clp.gravity = dockedGravity();
                                    container.setLayoutParams(clp);
                                }
                                try {
                                    wm.updateViewLayout(hostView, layoutParams);
                                } catch (Throwable ignored) {}
                            }
                            updateBubbleDotGravity();
                            if (dm.heightPixels > 0)
                                savedYFraction = Math.max(0.05f, Math.min(0.86f,
                                        (float) layoutParams.y / (float) dm.heightPixels));
                            /* 如果用户主动拖到最贴边（距离停靠侧边缘 ≤ 4dp），松手直接平滑嵌入屏幕边缘；否则吸边停靠并在静置后嵌入 */
                            int edgeThreshold = dp(ctx, 4);
                            boolean pushedIntoWall = layoutParams.x <= edgeThreshold;
                            if (pushedIntoWall) {
                                tuckToEdgeOnMain();
                            } else {
                                edgeTucked = false;
                                animateBubbleDockState(ctx, bubblePoppedX(ctx), 0f, 1.0f, 180);
                                scheduleIdleTuck(targetIdleTuckDelayMs());
                            }
                        }
                        return true;
                    default:
                        return false;
                }
            }
        });
        return container;
    }

    private static void updateBubbleDotGravity() {
        if (bubbleDotView == null)
            return;
        if (bubbleDotView.getLayoutParams() instanceof FrameLayout.LayoutParams) {
            FrameLayout.LayoutParams lp = (FrameLayout.LayoutParams) bubbleDotView.getLayoutParams();
            int targetGravity = Gravity.TOP | (dockRight ? Gravity.START : Gravity.END);
            if (lp.gravity != targetGravity) {
                lp.gravity = targetGravity;
                bubbleDotView.setLayoutParams(lp);
            }
        }
    }

    /* ===================== 展开态：快捷控制胶囊 ===================== */

    private static View createActionCell(final Context ctx, Glyph glyph, int iconColor, int circleBgColor,
                                         String label, final Runnable action) {
        final LinearLayout cell = new LinearLayout(ctx);
        cell.setOrientation(LinearLayout.VERTICAL);
        cell.setGravity(Gravity.CENTER_HORIZONTAL);
        cell.setClickable(true);
        cell.setFocusable(false);
        int cellW = dp(ctx, 50);
        LinearLayout.LayoutParams cellLp = new LinearLayout.LayoutParams(
                cellW, LinearLayout.LayoutParams.WRAP_CONTENT);
        cellLp.setMargins(dp(ctx, 2), 0, dp(ctx, 2), 0);
        cell.setLayoutParams(cellLp);

        final int circleSz = dp(ctx, 38);
        final FrameLayout circle = new FrameLayout(ctx);
        GradientDrawable gd = new GradientDrawable();
        gd.setShape(GradientDrawable.OVAL);
        gd.setColor(circleBgColor);
        circle.setBackground(gd);

        int glyphSz = dp(ctx, 20);
        IconGlyphView iconView = new IconGlyphView(ctx, glyph, iconColor);
        circle.addView(iconView, new FrameLayout.LayoutParams(glyphSz, glyphSz, Gravity.CENTER));
        cell.addView(circle, new LinearLayout.LayoutParams(circleSz, circleSz));

        TextView tv = new TextView(ctx);
        tv.setText(label);
        tv.setTextColor(Color.argb(225, 236, 240, 248));
        tv.setTextSize(TypedValue.COMPLEX_UNIT_SP, 9.5f);
        tv.setSingleLine(true);
        tv.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams tvLp = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.WRAP_CONTENT, LinearLayout.LayoutParams.WRAP_CONTENT);
        tvLp.topMargin = dp(ctx, 3);
        cell.addView(tv, tvLp);

        cell.setOnTouchListener(new View.OnTouchListener() {
            @Override
            public boolean onTouch(View v, MotionEvent ev) {
                switch (ev.getActionMasked()) {
                    case MotionEvent.ACTION_DOWN:
                        circle.animate().scaleX(0.88f).scaleY(0.88f).setDuration(70).start();
                        break;
                    case MotionEvent.ACTION_UP:
                    case MotionEvent.ACTION_CANCEL:
                        circle.animate().scaleX(1f).scaleY(1f).setDuration(90).start();
                        break;
                }
                return false;
            }
        });
        cell.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                action.run();
            }
        });
        return cell;
    }

    private static View createCollapseButton(Context ctx) {
        final int btnSz = dp(ctx, 30);
        final FrameLayout btn = new FrameLayout(ctx);
        GradientDrawable gd = new GradientDrawable();
        gd.setShape(GradientDrawable.OVAL);
        gd.setColor(Color.argb(38, 255, 255, 255));
        btn.setBackground(gd);

        int glyphSz = dp(ctx, 15);
        btn.addView(new IconGlyphView(ctx, Glyph.CLOSE, Color.argb(215, 255, 255, 255)),
                new FrameLayout.LayoutParams(glyphSz, glyphSz, Gravity.CENTER));

        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(btnSz, btnSz);
        lp.gravity = Gravity.CENTER_VERTICAL;
        lp.setMargins(dp(ctx, 4), 0, dp(ctx, 4), dp(ctx, 8));
        btn.setLayoutParams(lp);
        btn.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                collapsePanelOnMain();
            }
        });
        return btn;
    }

    private static void triggerActionAndCollapse(final int actionCode) {
        Log.i(TAG, "悬浮窗触发快捷操作 code=" + actionCode);
        ObsForegroundService.dispatchQuickAction(actionCode);
        collapsePanelOnMain();
    }

    private static void populateExpandedBar(final Context ctx, final LinearLayout bar) {
        bar.removeAllViews();
        final Context lctx = localizedContext(ctx);
        final ObsForegroundService.QuickActionState qa =
                ObsForegroundService.resolveQuickActionState(currentActionFlags);

        final int bgIdle = Color.rgb(38, 43, 56);
        final int bgRed = Color.rgb(229, 57, 53);
        final int bgAmber = Color.rgb(217, 119, 6);
        final int bgBlue = Color.rgb(37, 99, 235);
        final int redTint = Color.rgb(255, 82, 82);

        /* 靠左停靠时收起键放最左侧，靠右停靠时放最右侧，方便拇指原位收起 */
        if (!dockRight)
            bar.addView(createCollapseButton(ctx));

        /* 与通知栏共用 nativeActionReady 状态：JNI 回调未就绪时隐藏无效的控制按钮，仅保留返回主界面与收起 */
        if (ObsForegroundService.isNativeActionReady()) {
            /* 1) 直播 / 停播 */
            bar.addView(createActionCell(
                    ctx,
                    Glyph.STREAM,
                    Color.WHITE,
                    qa.streaming ? bgRed : bgIdle,
                    lctx.getString(qa.streaming ? R.string.obs_floating_short_stop_stream
                            : R.string.obs_floating_short_stream),
                    new Runnable() {
                        @Override
                        public void run() {
                            triggerActionAndCollapse(qa.streamAction);
                        }
                    }));

            /* 2) 录制 / 停录 */
            bar.addView(createActionCell(
                    ctx,
                    qa.recording ? Glyph.RECORD_STOP : Glyph.RECORD_START,
                    qa.recording ? Color.WHITE : redTint,
                    qa.recording ? bgRed : bgIdle,
                    lctx.getString(qa.recording ? R.string.obs_floating_short_stop_record
                            : R.string.obs_floating_short_record),
                    new Runnable() {
                        @Override
                        public void run() {
                            triggerActionAndCollapse(qa.recordAction);
                        }
                    }));

            /* 3) 暂停 / 继续录制 */
            if (qa.canPause) {
                bar.addView(createActionCell(
                        ctx,
                        qa.recPaused ? Glyph.RESUME : Glyph.PAUSE,
                        Color.WHITE,
                        qa.recPaused ? bgAmber : bgIdle,
                        lctx.getString(qa.recPaused ? R.string.obs_floating_short_resume
                                : R.string.obs_floating_short_pause),
                        new Runnable() {
                            @Override
                            public void run() {
                                triggerActionAndCollapse(qa.pauseAction);
                            }
                        }));
            }

            /* 4) 保存回放 */
            if (qa.canSaveReplay) {
                bar.addView(createActionCell(
                        ctx,
                        Glyph.REPLAY,
                        Color.WHITE,
                        bgBlue,
                        lctx.getString(R.string.obs_floating_short_replay),
                        new Runnable() {
                            @Override
                            public void run() {
                                triggerActionAndCollapse(ObsForegroundService.ACTION_SAVE_REPLAY);
                            }
                        }));
            }
        }

        /* 5) 返回 OBS 主界面 */
        bar.addView(createActionCell(
                ctx,
                Glyph.HOME,
                Color.argb(235, 232, 236, 245),
                bgIdle,
                lctx.getString(R.string.obs_floating_short_home),
                new Runnable() {
                    @Override
                    public void run() {
                        Log.i(TAG, "悬浮窗返回 OBS 主界面");
                        ObsForegroundService.bringAppToFront(ctx);
                        collapsePanelOnMain();
                    }
                }));

        if (dockRight)
            bar.addView(createCollapseButton(ctx));
    }

    private static View buildExpandedPanel(final Context ctx) {
        LinearLayout bar = new LinearLayout(ctx);
        bar.setOrientation(LinearLayout.HORIZONTAL);
        bar.setGravity(Gravity.CENTER_VERTICAL);
        bar.setPadding(dp(ctx, 8), dp(ctx, 8), dp(ctx, 8), dp(ctx, 6));
        populateExpandedBar(ctx, bar);

        HorizontalScrollView scroll = new HorizontalScrollView(ctx);
        scroll.setHorizontalScrollBarEnabled(false);
        scroll.setOverScrollMode(View.OVER_SCROLL_NEVER);
        scroll.addView(bar);

        GradientDrawable panelBg = new GradientDrawable();
        panelBg.setShape(GradientDrawable.RECTANGLE);
        panelBg.setCornerRadius(dp(ctx, 28));
        panelBg.setColor(Color.argb(242, 20, 23, 31));
        panelBg.setStroke(dp(ctx, 1), Color.argb(52, 255, 255, 255));
        scroll.setBackground(panelBg);
        scroll.setElevation(dp(ctx, 12));

        scroll.addOnLayoutChangeListener(new View.OnLayoutChangeListener() {
            @Override
            public void onLayoutChange(View v, int l, int t, int r, int b, int ol, int ot, int or, int ob) {
                if (panelLayoutParams == null || wm == null || panelHost == null || expandedScroll != v)
                    return;
                int maxW = Math.max(dp(ctx, 220), displayMetrics(ctx).widthPixels - dp(ctx, 20));
                if (v.getWidth() > maxW && panelLayoutParams.width != maxW) {
                    panelLayoutParams.width = maxW;
                    try {
                        wm.updateViewLayout(panelHost, panelLayoutParams);
                    } catch (Throwable ignored) {}
                }
            }
        });

        expandedScroll = scroll;
        expandedBar = bar;
        return scroll;
    }
}
