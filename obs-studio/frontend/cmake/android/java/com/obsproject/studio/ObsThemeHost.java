/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.drawable.ColorDrawable;
import android.os.Build;
import android.util.Log;
import android.view.View;
import android.view.Window;
import android.view.WindowInsetsController;

/**
 * Keeps Android's Activity window background, system bar colors/icons, and
 * Android 12+ cold-start splash screen theme aligned with the active OBS theme.
 */
public final class ObsThemeHost {
    private static final String TAG = "OBS-theme";

    private static final String[] PRESET_STYLES = {
        "ObsAndroidTheme",
        "ObsAndroidTheme.Acri",
        "ObsAndroidTheme.Grey",
        "ObsAndroidTheme.Rachni",
        "ObsAndroidTheme.Classic",
        "ObsAndroidTheme.Light",
    };

    private static final int[] PRESET_RGB = {
        0x1D1F26, // Yami Default
        0x101010, // Acri
        0x212121, // Grey
        0x31363B, // Rachni
        0x3A393A, // Classic
        0xD3D3D3, // Light
    };

    private ObsThemeHost() {}

    private static String resolveSplashStyleName(String themeId, int bgArgb) {
        if ("com.obsproject.Yami.Original".equals(themeId))
            return "ObsAndroidTheme";
        if ("com.obsproject.Yami.Acri".equals(themeId))
            return "ObsAndroidTheme.Acri";
        if ("com.obsproject.Yami.Grey".equals(themeId))
            return "ObsAndroidTheme.Grey";
        if ("com.obsproject.Yami.Rachni".equals(themeId))
            return "ObsAndroidTheme.Rachni";
        if ("com.obsproject.Yami.Classic".equals(themeId))
            return "ObsAndroidTheme.Classic";
        if ("com.obsproject.Yami.Light".equals(themeId))
            return "ObsAndroidTheme.Light";
        if ("com.obsproject.System".equals(themeId))
            return "ObsAndroidTheme.System";

        // Third-party / custom theme: pick closest built-in splash background by RGB distance.
        final int r = Color.red(bgArgb);
        final int g = Color.green(bgArgb);
        final int b = Color.blue(bgArgb);
        int bestIdx = 0;
        long bestDist = Long.MAX_VALUE;
        for (int i = 0; i < PRESET_RGB.length; i++) {
            final int dr = r - ((PRESET_RGB[i] >> 16) & 0xFF);
            final int dg = g - ((PRESET_RGB[i] >> 8) & 0xFF);
            final int db = b - (PRESET_RGB[i] & 0xFF);
            final long dist = (long) dr * dr + (long) dg * dg + (long) db * db;
            if (dist < bestDist) {
                bestDist = dist;
                bestIdx = i;
            }
        }
        return PRESET_STYLES[bestIdx];
    }

    @SuppressWarnings("deprecation")
    public static void applyTheme(Activity activity, String themeId, int bgArgb, boolean isDark) {
        if (activity == null)
            return;
        final int opaqueBg = bgArgb | 0xFF000000;
        final String styleName = resolveSplashStyleName(themeId, opaqueBg);

        activity.runOnUiThread(() -> {
            if (activity.isDestroyed() || activity.isFinishing())
                return;
            try {
                Window window = activity.getWindow();
                if (window != null) {
                    window.setBackgroundDrawable(new ColorDrawable(opaqueBg));
                    window.setStatusBarColor(opaqueBg);
                    window.setNavigationBarColor(opaqueBg);

                    if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                        WindowInsetsController controller = window.getInsetsController();
                        if (controller != null) {
                            int mask = WindowInsetsController.APPEARANCE_LIGHT_STATUS_BARS
                                    | WindowInsetsController.APPEARANCE_LIGHT_NAVIGATION_BARS;
                            controller.setSystemBarsAppearance(isDark ? 0 : mask, mask);
                        }
                    } else {
                        View decor = window.getDecorView();
                        if (decor != null) {
                            int flags = decor.getSystemUiVisibility();
                            int lightFlags = View.SYSTEM_UI_FLAG_LIGHT_STATUS_BAR
                                    | View.SYSTEM_UI_FLAG_LIGHT_NAVIGATION_BAR;
                            flags = isDark ? (flags & ~lightFlags) : (flags | lightFlags);
                            decor.setSystemUiVisibility(flags);
                        }
                    }
                }

                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                    int resId = activity.getResources().getIdentifier(
                            styleName, "style", activity.getPackageName());
                    if (resId != 0) {
                        activity.getSplashScreen().setSplashScreenTheme(resId);
                    }
                }
                Log.i(TAG, "Synced Android theme: id=" + themeId + " bg=#"
                        + String.format("%06X", opaqueBg & 0xFFFFFF)
                        + " dark=" + isDark + " splash=" + styleName);
            } catch (Throwable t) {
                Log.w(TAG, "Failed to sync Android theme: " + t.getMessage());
            }
        });
    }
}
