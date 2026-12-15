/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.hardware.HardwareBuffer;
import android.os.ParcelFileDescriptor;

/**
 * 零拷贝帧的 Java 侧中转站。
 *
 * FCL 通过 ContentProvider（Binder）把 AHardwareBuffer 与可选的 GPU fence 传进来
 * （内容进程之间不能连抽象 unix socket，SELinux 会拒绝）。这里只保留最新一帧的引用，
 * 由 native 插件（android-fcl-capture）在渲染线程里轮询取用，并用 AHardwareBuffer_acquire 持有。
 */
public final class FclCaptureHost {
    private FclCaptureHost() {}

    private static volatile HardwareBuffer latest;
    private static volatile int width;
    private static volatile int height;
    private static volatile long sequence;
    private static volatile ParcelFileDescriptor latestFence;

    public static synchronized void submit(HardwareBuffer buffer, int w, int h,
            ParcelFileDescriptor fence) {
        if (buffer == null || w <= 0 || h <= 0)
            return;
        latest = buffer;
        width = w;
        height = h;
        final ParcelFileDescriptor old = latestFence;
        latestFence = fence;
        if (old != null) {
            try {
                old.close();
            } catch (Throwable ignored) {
            }
        }
        sequence++;
    }

    public static long sequence() {
        return sequence;
    }

    public static HardwareBuffer buffer() {
        return latest;
    }

    public static int width() {
        return width;
    }

    public static int height() {
        return height;
    }

    /** 取走最新一帧的 acquire fence fd；调用方负责 close 或交给 EGL，没有时返回 -1。 */
    public static synchronized int takeFenceFd() {
        final ParcelFileDescriptor p = latestFence;
        latestFence = null;
        if (p == null)
            return -1;
        try {
            return p.detachFd();
        } catch (Throwable t) {
            try {
                p.close();
            } catch (Throwable ignored) {
            }
            return -1;
        }
    }
}
