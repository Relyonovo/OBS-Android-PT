/* SPDX-License-Identifier: GPL-2.0-or-later */
/* Enumerates audio inputs, reports RECORD_AUDIO permission, and observes route changes.
 * AudioDeviceCallback reports device changes. Broadcasts cover microphone mute
 * and noisy output transitions. The native frontend supplies the Context.
 */
package com.obsproject.studio;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.content.pm.PackageManager;
import android.hardware.usb.UsbManager;
import android.media.AudioDeviceCallback;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;
import android.util.Log;

public final class ObsAudioHost {
    private static final String TAG = "OBS-audio";

    /** 冒烟用的自注入广播：模拟器上造不出真的设备插拔，至少能证明 receiver 链路是通的 */
    public static final String TEST_UPDATE_ACTION = "com.obsproject.studio.AUDIO_TEST_UPDATE";

    /** 快照一次最多带多少条（与 native 侧 AAUDIO_MON_DEV_MAX 一致，不足由调用方截断）。 */
    private static final int MAX_ENTRIES = 32;

    private static Context context;
    private static AudioManager manager;
    private static boolean callbackRegistered = false;
    private static boolean receiverRegistered = false;
    private static DeviceCallback callback;
    private static AudioReceiver receiver;

    private static int deviceCallbacks = 0;
    private static int hotplugEvents = 0;
    private static String lastAction = "<none>";
    private static int lastCallbackOnMain = -1; // -1 = 回调一次都没跑过
    private static volatile Runnable routeChangeListener;

    private ObsAudioHost() {}

    /** 幂等：native 在 obs_startup 前后调都行，重复调用不会重复注册。 */
    public static synchronized boolean install(Context ctx) {
        if (ctx == null) {
            Log.e(TAG, "install(null) —— 拿不到 Context，音频总线不会接通");
            return false;
        }
        context = ctx.getApplicationContext();
        manager = (AudioManager) context.getSystemService(Context.AUDIO_SERVICE);
        if (manager == null) {
            Log.e(TAG, "getSystemService(AUDIO_SERVICE) 返回 null —— 这台设备没有音频服务？");
            return false;
        }

        if (!callbackRegistered) {
            callback = new DeviceCallback();
            /* 显式挂主线程 Handler：不传的话回调排在调用者所在线程的 looper 上，
             * 而 native 冒烟恰好不在主线程（A3 实测过），会多一个变量。 */
            manager.registerAudioDeviceCallback(callback, new Handler(Looper.getMainLooper()));
            callbackRegistered = true;
        }

        if (!receiverRegistered) {
            receiver = new AudioReceiver();
            IntentFilter f = new IntentFilter();
            f.addAction(AudioManager.ACTION_HEADSET_PLUG);
            f.addAction(AudioManager.ACTION_MICROPHONE_MUTE_CHANGED);
            f.addAction(AudioManager.ACTION_AUDIO_BECOMING_NOISY);
            f.addAction(AudioManager.ACTION_SCO_AUDIO_STATE_UPDATED);
            f.addAction(UsbManager.ACTION_USB_DEVICE_ATTACHED);
            f.addAction(UsbManager.ACTION_USB_DEVICE_DETACHED);
            f.addAction(TEST_UPDATE_ACTION);
            /* Android 14 起注册非系统广播必须声明导出性；这里全是系统广播或自己发的，
               NOT_EXPORTED 够用，也不需要新权限（与 ObsUsbHost 同一处理）。 */
            int flags = 0;
            if (Build.VERSION.SDK_INT >= 33)
                flags = Context.RECEIVER_NOT_EXPORTED;
            context.registerReceiver(receiver, f, flags);
            receiverRegistered = true;
        }

        /* Log every input port once: a capture card's UAC input has to appear
         * here (type 11/22, isSource=true) before AAudio can even name it. */
        Log.i(TAG, "音频宿主已安装：callback=" + callbackRegistered + " receiver=" + receiverRegistered
                       + " 输入设备=" + inputs().length + " 输出设备=" + outputs().length
                       + " RECORD_AUDIO=" + hasRecordPermission() + describeInputs());
        return true;
    }

    public static synchronized boolean isInstalled() {
        return manager != null && callbackRegistered && receiverRegistered;
    }

    public static synchronized int deviceCallbacks() {
        return deviceCallbacks;
    }

    public static synchronized int hotplugEvents() {
        return hotplugEvents;
    }

    public static synchronized long routeRevision() {
        return ((long) hotplugEvents << 1) | (hasRecordPermission() ? 1L : 0L);
    }

    public static void setRouteChangeListener(Runnable listener) {
        routeChangeListener = listener;
    }

    public static synchronized String lastAction() {
        return lastAction;
    }

    /** 上一次 AudioDeviceCallback 是不是跑在主线程：-1 从没跑过 / 0 不是 / 1 是 */
    public static synchronized int lastCallbackOnMain() {
        return lastCallbackOnMain;
    }

    /** 冒烟专用：走与真广播同一段 onReceive，证明"注册上了 + 过滤器命中 + 刷新逻辑执行" */
    public static synchronized boolean sendTestUpdate() {
        if (context == null) {
            Log.e(TAG, "sendTestUpdate()：还没 install()");
            return false;
        }
        context.sendBroadcast(new Intent(TEST_UPDATE_ACTION).setPackage(context.getPackageName()));
        return true;
    }

    /** RECORD_AUDIO 有没有授予。没它 Android 10+ 读不到输入设备的属性。 */
    public static synchronized boolean hasRecordPermission() {
        if (context == null)
            return false;
        return context.checkSelfPermission("android.permission.RECORD_AUDIO") == PackageManager.PERMISSION_GRANTED;
    }

    public static synchronized int deviceCount() {
        return manager == null ? -1 : inputs().length;
    }

    /** Returns the Android input ID when it can be associated with this USB device. */
    public static synchronized int findUsbInput(String usbDeviceName) {
        if (manager == null || context == null || usbDeviceName == null || usbDeviceName.isEmpty())
            return -1;
        return ObsUsbAudioMatcher.findUsbInput(context, inputs(), usbDeviceName);
    }

    /** 只取采集侧（GET_DEVICES_INPUTS=1，值取自 javap）。调用方须保证 manager 已就位。 */
    private static AudioDeviceInfo[] inputs() {
        return manager.getDevices(AudioManager.GET_DEVICES_INPUTS);
    }

    /** 只取播放侧（用于音频监听设备枚举）。调用方须保证 manager 已就位。 */
    private static AudioDeviceInfo[] outputs() {
        return manager.getDevices(AudioManager.GET_DEVICES_OUTPUTS);
    }

    /** "id|type|isAvailable|product|label" 用 ';' 拼成的单串，native 侧拆开填结构体。 */
    private static String buildSnapshot(AudioDeviceInfo[] all, boolean outputMode) {
        StringBuilder sb = new StringBuilder();
        int included = 0;
        int eligible = 0;
        for (int i = 0; i < all.length; i++) {
            AudioDeviceInfo d = all[i];
            if (outputMode) {
                final int t = d.getType();
                if (!d.isSink() || d.getId() <= 0 ||
                    t == AudioDeviceInfo.TYPE_TELEPHONY || t == AudioDeviceInfo.TYPE_REMOTE_SUBMIX) {
                    continue;
                }
            }
            eligible++;
            if (included >= MAX_ENTRIES)
                continue;
            if (sb.length() > 0)
                sb.append(ENTRY_SEP);
            String product = scrub(safeProductName(d));
            boolean available = outputMode ? d.isSink() : d.isSource();
            sb.append(d.getId()).append(FIELD_SEP).append(d.getType()).append(FIELD_SEP)
              .append(available ? "1" : "0").append(FIELD_SEP).append(product).append(FIELD_SEP)
              .append(scrub(labelOf(d, product, outputMode)));
            included++;
        }
        if (eligible > MAX_ENTRIES) {
            Log.w(TAG, (outputMode ? "输出设备共 " : "输入设备共 ") + eligible +
                       " 台，快照只带前 " + MAX_ENTRIES + " 条进 native");
        }
        return sb.toString();
    }

    /** "id|type|isSource|product|label" 用 ';' 拼成的单串，native 侧拆开填结构体。 */
    public static synchronized String snapshot() {
        if (manager == null)
            return "";
        return buildSnapshot(inputs(), false);
    }

    /** "id|type|isSink|product|label" 用 ';' 拼成的单串，供音频监听枚举播放设备。 */
    public static synchronized String snapshotOutputs() {
        if (manager == null)
            return "";
        return buildSnapshot(outputs(), true);
    }

    /* --- 快照协议 ---------------------------------------------------------- */

    private static final char ENTRY_SEP = ';';
    private static final char FIELD_SEP = '|';

    /** 产品名是设备/HAL 报上来的字符串，属于不可信输入：分隔符与控制字符全换成空格，
     *  否则一台设备就能自己改写快照串的字段结构（ObsUsbHost 的 scrub 同一处理）。 */
    private static String scrub(String s) {
        if (s == null)
            return "";
        StringBuilder out = new StringBuilder(s.length());
        for (int i = 0; i < s.length(); i++) {
            char c = s.charAt(i);
            out.append(c == ENTRY_SEP || c == FIELD_SEP || Character.isISOControl(c) ? ' ' : c);
        }
        return out.toString();
    }

    /** getProductName() 在没授予 RECORD_AUDIO 时可能返回 null 或抛 SecurityException。 */
    static String safeProductName(AudioDeviceInfo d) {
        try {
            CharSequence cs = d.getProductName();
            return cs == null ? "" : cs.toString();
        } catch (SecurityException e) {
            return "";
        }
    }

    private static String labelOf(AudioDeviceInfo d, String product, boolean outputMode) {
        StringBuilder sb = new StringBuilder();
        sb.append(typeName(d.getType()));
        if (!product.isEmpty())
            sb.append(' ').append(product);
        sb.append("（id=").append(d.getId()).append(", type=").append(d.getType());
        if (outputMode ? !d.isSink() : !d.isSource())
            sb.append(outputMode ? ", 不可输出" : ", 不可采集");
        sb.append('）');
        return sb.toString();
    }

    /** AudioDeviceInfo device type values, also used by AAudio_DeviceType. */
    private static String typeName(int t) {
        switch (t) {
            case 0: return "未知设备";
            case 1: return "内置听筒";
            case 2: return "内置扬声器";
            case 3: return "有线耳机（带麦）";
            case 4: return "有线耳机";
            case 5: return "模拟线路输入";
            case 6: return "数字线路输入";
            case 7: return "蓝牙 SCO 耳机";
            case 8: return "蓝牙 A2DP";
            case 9: return "HDMI";
            case 10: return "HDMI ARC";
            case 11: return "USB 设备";
            case 12: return "USB 配件";
            case 13: return "底座";
            case 15: return "内置麦克风";
            case 16: return "FM 调谐器";
            case 17: return "TV 调谐器";
            case 18: return "电话线路";
            case 19: return "辅助线路";
            case 20: return "IP 音频";
            case 21: return "BUS";
            case 22: return "USB 耳机";
            case 23: return "助听器";
            case 24: return "内置扬声器（安全输出）";
            case 25: return "远程混音（虚拟设备）";
            case 26: return "蓝牙 LE 耳机";
            case 27: return "蓝牙 LE 扬声器";
            case 29: return "HDMI eARC";
            default: return "type=" + t;
        }
    }

    /** One line per input port, prefixed with a newline so logcat stays readable. */
    private static String describeInputs() {
        if (manager == null)
            return "";
        StringBuilder sb = new StringBuilder();
        for (AudioDeviceInfo d : inputs())
            sb.append("\n  id=").append(d.getId()).append(" type=").append(d.getType())
              .append(" isSource=").append(d.isSource()).append(" name=").append(safeProductName(d));
        return sb.toString();
    }

    private static void refresh(String why) {
        final Runnable listener;
        synchronized (ObsAudioHost.class) {
            lastAction = why;
            hotplugEvents++;
            listener = routeChangeListener;
        }
        Log.i(TAG, "刷新音频输入清单（" + why + "）：共 " + (manager == null ? -1 : inputs().length)
                       + " 台，RECORD_AUDIO=" + hasRecordPermission() + describeInputs());
        if (listener != null)
            listener.run();
    }

    private static final class DeviceCallback extends AudioDeviceCallback {
        @Override
        public void onAudioDevicesAdded(AudioDeviceInfo[] added) {
            record("added");
            refresh("AudioDeviceCallback.added/" + (added == null ? 0 : added.length));
        }

        @Override
        public void onAudioDevicesRemoved(AudioDeviceInfo[] removed) {
            record("removed");
            refresh("AudioDeviceCallback.removed/" + (removed == null ? 0 : removed.length));
        }

        /** 回调跑在哪个线程要留证据：native 侧靠这个判断"没收到回调"是链路坏了还是压根没插拔 */
        private void record(String what) {
            synchronized (ObsAudioHost.class) {
                deviceCallbacks++;
                lastCallbackOnMain =
                    (Looper.myLooper() == Looper.getMainLooper()) ? 1 : 0;
            }
        }
    }

    private static final class AudioReceiver extends BroadcastReceiver {
        @Override
        public void onReceive(Context ctx, Intent intent) {
            String action = intent == null ? "<null>" : intent.getAction();
            if (action == null)
                action = "<null>";
            refresh("broadcast/" + action);
        }
    }
}
