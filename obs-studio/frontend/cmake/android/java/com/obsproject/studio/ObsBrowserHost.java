/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.app.Presentation;
import android.content.Context;
import android.database.Cursor;
import android.graphics.Bitmap;
import android.graphics.Color;
import android.graphics.PixelFormat;
import android.graphics.drawable.ColorDrawable;
import android.net.Uri;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.os.Handler;
import android.os.Looper;
import android.os.SystemClock;
import android.provider.OpenableColumns;
import android.util.Base64;
import android.util.DisplayMetrics;
import android.util.Log;
import android.view.InputDevice;
import android.view.Surface;
import android.view.MotionEvent;
import android.view.ViewGroup;
import android.view.Window;
import android.view.WindowManager;
import android.webkit.JavascriptInterface;
import android.webkit.RenderProcessGoneDetail;
import android.webkit.WebResourceRequest;
import android.webkit.WebResourceResponse;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.FrameLayout;
import androidx.webkit.JavaScriptReplyProxy;
import androidx.webkit.UserAgentMetadata;
import androidx.webkit.WebViewCompat;
import androidx.webkit.WebSettingsCompat;
import androidx.webkit.WebViewFeature;
import org.json.JSONObject;
import org.json.JSONException;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import java.io.ByteArrayInputStream;
import java.io.InputStream;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.Collections;
import java.net.URI;
import java.util.HashMap;
import java.util.Locale;
import java.util.Set;
import java.util.Map;

/** One offscreen browser per OBS source. No MediaProjection or CPU frame copy. */
public final class ObsBrowserHost {
    private static final String TAG = "OBS-browser";
    private static final String LOCAL_VIRTUAL_HOST = "obs-local.invalid";
    private static final int AUDIO_PACKET_FRAMES = 1024;
    private static final int PREFERRED_AUDIO_RATE = 48000;
    private static final int AUDIO_CHANNELS = 2;
    private static final String AUDIO_HOOK_JS =
            "(function(){" +
            "if(window.__obsAudioHooked){if(window.__obsScanMedia)window.__obsScanMedia();return;}" +
            "window.__obsAudioHooked=true;" +
            "var AC=window.AudioContext||window.webkitAudioContext;" +
            "if(!AC)return;" +
            "var origConnect=AudioNode.prototype.connect;" +
            "var origDisconnect=AudioNode.prototype.disconnect;" +
            // MediaStream inputs let Web Audio resample each context and mix overlapping audio.
            "var mixer=null;" +
            "function getMixer(){" +
            "if(mixer)return mixer;" +
            "var ctx;" +
            "try{ctx=new AC({sampleRate:" + PREFERRED_AUDIO_RATE + "});}catch(e){ctx=new AC();}" +
            "var proc=ctx.createScriptProcessor(" + AUDIO_PACKET_FRAMES + ",2,2);" +
            "var silentTail=0;" +
            "proc.onaudioprocess=function(ev){" +
            "var inBuf=ev.inputBuffer,outBuf=ev.outputBuffer;" +
            "var nCh=inBuf.numberOfChannels;" +
            "var L=inBuf.getChannelData(0);" +
            "var R=nCh>1?inBuf.getChannelData(1):L;" +
            "var len=L.length,outCh=outBuf.numberOfChannels;" +
            "for(var c=0;c<outCh;c++)outBuf.getChannelData(c).fill(0);" +
            "var maxAbs=0;" +
            "for(var i=0;i<len;i++){" +
            "var a=Math.abs(L[i]),b=Math.abs(R[i]);" +
            "if(a>maxAbs)maxAbs=a;if(b>maxAbs)maxAbs=b;" +
            "}" +
            "if(maxAbs>1e-5){silentTail=10;}" +
            "else if(silentTail>0){silentTail--;}" +
            "else{return;}" +
            "var pcm=new Int16Array(len*2);" +
            "for(var j=0;j<len;j++){" +
            "var sl=L[j];if(sl>1)sl=1;else if(sl<-1)sl=-1;" +
            "var sr=R[j];if(sr>1)sr=1;else if(sr<-1)sr=-1;" +
            "pcm[j*2]=sl<0?(sl*32768)|0:(sl*32767)|0;" +
            "pcm[j*2+1]=sr<0?(sr*32768)|0:(sr*32767)|0;" +
            "}" +
            "var bytes=new Uint8Array(pcm.buffer),bin='';" +
            "for(var k=0;k<bytes.length;k+=1024){" +
            "bin+=String.fromCharCode.apply(null,bytes.subarray(k,Math.min(k+1024,bytes.length)));" +
            "}" +
            "try{if(window.__obsAudio&&window.__obsAudio.pushPcm){" +
            "window.__obsAudio.pushPcm(btoa(bin),Math.round(ctx.sampleRate),2);" +
            "}}catch(e){}" +
            "};" +
            "origConnect.call(proc,ctx.destination);" +
            "mixer={ctx:ctx,proc:proc};return mixer;" +
            "}" +
            "function getTap(ctx){" +
            "var mix=getMixer();" +
            "if(mix.ctx.state==='suspended')mix.ctx.resume().catch(function(){});" +
            "if(ctx.__obsTap)return ctx.__obsTap;" +
            "var sink=ctx.createMediaStreamDestination();" +
            "var input=mix.ctx.createMediaStreamSource(sink.stream);" +
            "origConnect.call(input,mix.proc);" +
            "ctx.addEventListener('statechange',function(){" +
            "if(ctx.state==='closed'){" +
            "origDisconnect.call(input);" +
            "sink.stream.getAudioTracks().forEach(function(track){track.stop();});" +
            "}});" +
            "ctx.__obsTap=sink;" +
            "return ctx.__obsTap;" +
            "}" +
            "AudioNode.prototype.connect=function(dest){" +
            "var ctx=this.context;" +
            "if(ctx&&dest===ctx.destination&&(!mixer||this!==mixer.proc)){" +
            "var tap=getTap(ctx);" +
            "if(ctx.state==='suspended'&&ctx.resume)ctx.resume().catch(function(){});" +
            "origConnect.call(this,tap,arguments.length>1?arguments[1]:0,0);" +
            "return dest;" +
            "}" +
            "return origConnect.apply(this,arguments);" +
            "};" +
            "AudioNode.prototype.disconnect=function(dest){" +
            "var ctx=this.context;" +
            "if(ctx&&dest===ctx.destination&&ctx.__obsTap&&(!mixer||this!==mixer.proc)){" +
            "try{return origDisconnect.call(this,ctx.__obsTap);}catch(e){return;}" +
            "}" +
            "return origDisconnect.apply(this,arguments);" +
            "};" +
            "var mediaCtx=null;" +
            "function getMediaCtx(){" +
            "if(!mediaCtx)mediaCtx=new AC();" +
            "if(mediaCtx.state==='suspended'&&mediaCtx.resume)mediaCtx.resume().catch(function(){});" +
            "return mediaCtx;" +
            "}" +
            "function isCapturable(el){" +
            "if(el.srcObject)return true;" +
            "var s=el.currentSrc||el.getAttribute('src')||el.src||'';" +
            "if(!s)return true;" +
            "if(s.indexOf('blob:')===0||s.indexOf('data:')===0)return true;" +
            "if(el.crossOrigin)return true;" +
            "try{return new URL(s,location.href).origin===location.origin;}catch(e){return false;}" +
            "}" +
            "function connectMedia(el){" +
            "if(!el||el.__obsAttached)return;" +
            "try{" +
            "var ctx=getMediaCtx();" +
            "var srcNode=ctx.createMediaElementSource(el);" +
            "origConnect.call(srcNode,getTap(ctx));" +
            "el.__obsAttached=true;el.__obsSrcNode=srcNode;" +
            "}catch(e){}" +
            "}" +
            "function attachMedia(el){" +
            "if(!el||el.__obsAttached)return;" +
            "var s=el.currentSrc||el.getAttribute('src')||el.src||'';" +
            "if(!s&&!el.srcObject)return;" +
            "if(isCapturable(el))connectMedia(el);" +
            "}" +
            "var origPlay=HTMLMediaElement.prototype.play;" +
            "if(origPlay){HTMLMediaElement.prototype.play=function(){attachMedia(this);return origPlay.apply(this,arguments);};}" +
            "function scan(){var els=document.querySelectorAll('audio,video');for(var i=0;i<els.length;i++)attachMedia(els[i]);}" +
            "window.__obsScanMedia=scan;" +
            "document.addEventListener('play',function(e){if(e.target&&e.target.tagName)attachMedia(e.target);},true);" +
            "document.addEventListener('playing',function(e){if(e.target&&e.target.tagName)attachMedia(e.target);},true);" +
            "scan();" +
            "var obsRoot=document.documentElement;" +
            "if(obsRoot&&window.MutationObserver){new MutationObserver(function(){scan();}).observe(obsRoot,{childList:true,subtree:true});}" +
            "else{document.addEventListener('DOMContentLoaded',function(){scan();" +
            "if(document.documentElement&&window.MutationObserver){new MutationObserver(function(){scan();}).observe(document.documentElement,{childList:true,subtree:true});}},{once:true});}" +
            "})();";
    private final Handler ui = new Handler(Looper.getMainLooper());
    private final Context context;
    private final Object audioLock = new Object();
    private long nativeAudioSink;
    private short[] audioPacket;
    private final boolean audioReroute;
    private static boolean nativeCallbacksEnabled;

    private static synchronized void setNativeCallbacksEnabled(boolean enabled) {
        nativeCallbacksEnabled = enabled;
    }

    private static native void nativeOnPcm(long sink, short[] pcm, int frames, int sampleRate);

    private static synchronized void sendPcm(long sink, short[] pcm, int frames, int sampleRate) {
        if (nativeCallbacksEnabled)
            nativeOnPcm(sink, pcm, frames, sampleRate);
    }

    private static native boolean nativePageQuery(long session, int id, int method, String name);

    private static synchronized boolean requestPageQuery(long session, int id, int method, String name) {
        return nativeCallbacksEnabled && nativePageQuery(session, id, method, name);
    }

    private static final String PAGE_API_SCRIPT = """
            (() => {
                if (window !== window.top) return;
                const wire = window.__obsPageQuery;
                if (!wire) return;
                const queries = ['getControlLevel', 'getStatus', 'getCurrentScene', 'getScenes',
                                 'getCurrentTransition', 'getTransitions', 'getCurrentSceneCollection'];
                const actions = ['saveReplayBuffer', 'startReplayBuffer', 'stopReplayBuffer', 'setCurrentScene',
                                 'setCurrentTransition', 'startStreaming', 'stopStreaming', 'startRecording',
                                 'stopRecording', 'pauseRecording', 'unpauseRecording', 'startVirtualcam',
                                 'stopVirtualcam'];
                const callbacks = new Map();
                let sequence = 0;
                wire.onmessage = event => {
                    const { id, value } = JSON.parse(event.data);
                    const callback = callbacks.get(id);
                    callbacks.delete(id);
                    if (callback) callback(value);
                };
                const api = {};
                queries.forEach((name, method) => {
                    api[name] = callback => {
                        if (typeof callback !== 'function' || callbacks.size >= 16) return;
                        const id = ++sequence;
                        callbacks.set(id, callback);
                        setTimeout(() => callbacks.delete(id), 3000);
                        wire.postMessage(JSON.stringify({ id, method }));
                    };
                });
                actions.forEach((action, index) => {
                    api[action] = name => {
                        if ((action === 'setCurrentScene' || action === 'setCurrentTransition')
                                && typeof name !== 'string') return;
                        wire.postMessage(JSON.stringify({ id: ++sequence, method: queries.length + index, name }));
                    };
                });
                window.obsstudio = api;
            })();
            """;

    private static String pageOrigin(String url) {
        try {
            URI uri = URI.create(url);
            String scheme = uri.getScheme();
            String host = uri.getHost();
            if (scheme == null || host == null || uri.getRawUserInfo() != null)
                return null;
            scheme = scheme.toLowerCase(Locale.ROOT);
            host = host.toLowerCase(Locale.ROOT);
            boolean loopback = host.equals("localhost") || host.equals("127.0.0.1") || host.equals("[::1]");
            if (!scheme.equals("https") && !(scheme.equals("http") && loopback))
                return null;
            int port = uri.getPort();
            if (port == 0 || port > 65535)
                return null;
            return scheme + "://" + host
                    + (port < 0 || port == (scheme.equals("https") ? 443 : 80) ? "" : ":" + port);
        } catch (IllegalArgumentException e) {
            return null;
        }
    }

    private void installPageApi(WebView view, String target) {
        String origin = pageOrigin(target);
        if (session == 0 || origin == null
                || !WebViewFeature.isFeatureSupported(WebViewFeature.WEB_MESSAGE_LISTENER)
                || !WebViewFeature.isFeatureSupported(WebViewFeature.DOCUMENT_START_SCRIPT))
            return;

        Set<String> allowed = Collections.singleton(origin);
        WebViewCompat.addWebMessageListener(view, "__obsPageQuery", allowed,
                (sender, message, sourceOrigin, mainFrame, reply) -> {
                    if (closed || pagePermissionsRevoked || sender != web || !mainFrame
                            || !origin.equals(pageOrigin(sourceOrigin.toString())))
                        return;
                    String data = message.getData();
                    if (data == null || data.length() > 16384)
                        return;
                    try {
                        JSONObject request = new JSONObject(data);
                        int clientId = request.getInt("id");
                        int method = request.getInt("method");
                        if (pendingPageQueries.size() >= 16) {
                            postPageResult(reply, clientId, "null");
                            return;
                        }
                        int id = ++pageQueryId;
                        pendingPageQueries.put(id, new PageReply(reply, clientId));
                        if (requestPageQuery(session, id, method, request.optString("name", null))) {
                            ui.postDelayed(() -> pendingPageQueries.remove(id), 3000);
                        } else {
                            pendingPageQueries.remove(id);
                            postPageResult(reply, clientId, "null");
                        }
                    } catch (JSONException ignored) {
                        // Ignore messages outside the OBS query protocol.
                    }
                });
        WebViewCompat.addDocumentStartJavaScript(view, PAGE_API_SCRIPT, allowed);
    }

    private static final class PageReply {
        final JavaScriptReplyProxy proxy;
        final int clientId;

        PageReply(JavaScriptReplyProxy proxy, int clientId) {
            this.proxy = proxy;
            this.clientId = clientId;
        }
    }

    private static void postPageResult(JavaScriptReplyProxy proxy, int id, String json) {
        proxy.postMessage("{\"id\":" + id + ",\"value\":" + (json == null ? "null" : json) + "}");
    }

    private void pageQueryResult(int id, String json) {
        ui.post(() -> {
            PageReply reply = pendingPageQueries.remove(id);
            if (!closed && !pagePermissionsRevoked && reply != null)
                postPageResult(reply.proxy, reply.clientId, json);
        });
    }

    private void revokePagePermissions() {
        pagePermissionsRevoked = true;
    }

    private final class AudioBridge {
        private short readPcmSample(byte[] bytes, int frame, int ch, int channels) {
            int idx = (frame * channels + ch) * 2;
            return (short) ((bytes[idx + 1] << 8) | (bytes[idx] & 0xFF));
        }

        @JavascriptInterface
        public void pushPcm(String base64Pcm, int sampleRate, int channels) {
            if (closed || !audioReroute || base64Pcm == null || base64Pcm.isEmpty())
                return;
            if (sampleRate < 8000 || sampleRate > 192000 || (channels != 1 && channels != 2))
                return;
            final int frameBytes = channels * 2;
            final int maxBytes = AUDIO_PACKET_FRAMES * frameBytes;
            if (base64Pcm.length() > 4 * ((maxBytes + 2) / 3))
                return;
            final byte[] bytes;
            try {
                bytes = Base64.decode(base64Pcm, Base64.DEFAULT);
            } catch (IllegalArgumentException e) {
                return;
            }
            if (bytes.length == 0 || bytes.length > maxBytes || bytes.length % frameBytes != 0)
                return;
            final int frames = bytes.length / frameBytes;
            synchronized (audioLock) {
                if (nativeAudioSink == 0)
                    return;
                if (audioPacket == null)
                    audioPacket = new short[AUDIO_PACKET_FRAMES * AUDIO_CHANNELS];
                for (int f = 0; f < frames; f++) {
                    audioPacket[f * 2] = readPcmSample(bytes, f, 0, channels);
                    audioPacket[f * 2 + 1] = channels == 1 ? audioPacket[f * 2]
                            : readPcmSample(bytes, f, 1, channels);
                }
                sendPcm(nativeAudioSink, audioPacket, frames, sampleRate);
            }
        }
    }
    private final long session;
    private final Map<Integer, PageReply> pendingPageQueries = new HashMap<>();
    private int pageQueryId;
    private volatile boolean pagePermissionsRevoked;
    private final Surface surface;
    private final int width, height;
    private final String url, css;
    private final boolean desktopMode, fitWidth;
    private final Uri localContentUri;
    private final String localVirtualHost;
    private volatile Uri localVirtualUri;
    private volatile String localDisplayName;
    private final boolean allowFileAccess;
    private volatile boolean closed, failed;
    private VirtualDisplay display;
    private Presentation presentation;
    private FrameLayout container;
    private WebView web;
    private boolean visible = true;
    private boolean touching;
    private boolean multiTouching;
    private int lastMultiX0, lastMultiY0, lastMultiX1, lastMultiY1;
    private long downTime;

    private static final Pattern CHROME_VERSION_PATTERN = Pattern.compile("Chrome/\\d+(?:\\.\\d+)*");

    private ObsBrowserHost(Context context, Surface surface, int width, int height, String url, String css,
                           boolean desktopMode, boolean fitWidth, long session, boolean audioReroute) {
        this.context = context.getApplicationContext();
        String cleanUrl = url == null ? "" : url.trim();
        this.width = width; this.height = height; this.url = cleanUrl; this.css = css;
        this.surface = surface;
        this.session = session;
        this.nativeAudioSink = audioReroute ? session : 0;
        this.audioReroute = audioReroute;
        this.desktopMode = desktopMode;
        this.fitWidth = fitWidth;
        if (cleanUrl.regionMatches(true, 0, "content://", 0, 10)) {
            this.localContentUri = ObsStorageHost.resolveContentUri(this.context, cleanUrl, false);
            this.localVirtualHost = localHostForUri(this.localContentUri.toString());
            this.allowFileAccess = false;
        } else if (cleanUrl.regionMatches(true, 0, "file://", 0, 7)) {
            this.localContentUri = null;
            this.localVirtualHost = null;
            this.allowFileAccess = true;
        } else {
            this.localContentUri = null;
            this.localVirtualHost = null;
            this.allowFileAccess = false;
        }
        ui.post(this::startOnUi);
    }
    public static ObsBrowserHost create(Context context, Surface surface, int width, int height,
                                        String url, String css, boolean desktopMode, boolean fitWidth, long session, boolean audioReroute) {
        if (context == null || surface == null || width <= 0 || height <= 0) return null;
        try {
            return new ObsBrowserHost(context, surface, width, height, url, css, desktopMode, fitWidth, session, audioReroute);
        } catch (RuntimeException e) {
            Log.e(TAG, "Browser creation failed", e);
            return null;
        }
    }
    private void startOnUi() {
        if (closed) return;
        try {
            DisplayManager manager = (DisplayManager)context.getSystemService(Context.DISPLAY_SERVICE);
            final int densityDpi = desktopMode
                    ? DisplayMetrics.DENSITY_MEDIUM
                    : context.getResources().getDisplayMetrics().densityDpi;
            display = manager.createVirtualDisplay("OBS browser", width, height, densityDpi, surface,
                    DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY |
                            DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION);
            if (display == null) throw new IllegalStateException("createVirtualDisplay returned null");
            presentation = new Presentation(context, display.getDisplay());
            container = new FrameLayout(presentation.getContext());
            container.setBackgroundColor(Color.TRANSPARENT);
            // Content must be installed first: PhoneWindow.generateLayout() runs
            // inside setContentView() and re-applies the theme's window
            // background and FLAG_DIM_BEHIND, which would cover the whole
            // virtual display with an opaque/dim layer.
            presentation.setContentView(container);
            configureWindow(presentation.getWindow());
            presentation.show();
            Log.i(TAG, "browser " + width + "x" + height + " dpi=" + densityDpi + " desktop=" + desktopMode
                    + " fitWidth=" + fitWidth);
            createWebSafe();
        } catch (RuntimeException e) { Log.e(TAG, "Browser display creation failed", e); failed = true; cleanupUi(); }
    }
    /** Dialog themes restore their dim layer while setContentView() builds the
     *  decor, so window attributes must be applied afterwards and before
     *  show(). Nothing sits behind this window on an offscreen display, and a
     *  dim layer would fill uncovered pixels with translucent black. */
    private static void configureWindow(Window window) {
        if (window == null) return;
        // Force the decor first: installing it runs generateLayout(), which
        // re-applies the theme's dim flag and window background.
        window.getDecorView();
        window.setDimAmount(0f);
        window.clearFlags(WindowManager.LayoutParams.FLAG_DIM_BEHIND);
        window.setBackgroundDrawable(new ColorDrawable(Color.TRANSPARENT));
        window.getDecorView().setBackgroundColor(Color.TRANSPARENT);
        // RGBA window surface; the default floating-dialog format can be
        // opaque even when the views themselves are clear.
        window.setFormat(PixelFormat.TRANSLUCENT);
    }
    private void createWebSafe() {
        if (closed) return;
        try { createWeb(); }
        catch (RuntimeException e) { Log.e(TAG, "WebView creation failed", e); failed = true; cleanupUi(); }
    }
    private void injectAudioHook(WebView view) {
        if (audioReroute && !closed && view == web)
            view.evaluateJavascript(AUDIO_HOOK_JS, null);
    }
    private static String localHostForUri(String uri) {
        try {
            byte[] digest = MessageDigest.getInstance("SHA-256").digest(uri.getBytes(StandardCharsets.UTF_8));
            StringBuilder hex = new StringBuilder(16);
            for (int i = 0; i < 8; i++) {
                hex.append(String.format(Locale.ROOT, "%02x", digest[i] & 0xFF));
            }
            return hex + "." + LOCAL_VIRTUAL_HOST;
        } catch (NoSuchAlgorithmException e) {
            return "doc." + LOCAL_VIRTUAL_HOST;
        }
    }
    private static String resolveDisplayName(Context ctx, Uri uri) {
        String name = null;
        try (Cursor cursor = ctx.getContentResolver().query(
                uri, new String[]{OpenableColumns.DISPLAY_NAME}, null, null, null)) {
            if (cursor != null && cursor.moveToFirst()) {
                int idx = cursor.getColumnIndex(OpenableColumns.DISPLAY_NAME);
                if (idx >= 0) name = cursor.getString(idx);
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "Failed to query display name for " + uri, e);
        }
        if (name == null || name.isEmpty()) {
            name = uri.getLastPathSegment();
        }
        if (name != null) {
            int slash = Math.max(name.lastIndexOf('/'), name.lastIndexOf('\\'));
            if (slash >= 0) name = name.substring(slash + 1);
        }
        return (name == null || name.isEmpty() || ".".equals(name) || "..".equals(name))
                ? "index.html" : name;
    }
    private static String normalizeLocalHtmlMime(String rawMime, String displayName) {
        String base = "";
        if (rawMime != null) {
            int semi = rawMime.indexOf(';');
            base = (semi >= 0 ? rawMime.substring(0, semi) : rawMime).trim().toLowerCase(Locale.ROOT);
        }
        if ("text/html".equals(base) || "application/xhtml+xml".equals(base) || "image/svg+xml".equals(base)) {
            return base;
        }
        if (displayName != null) {
            String lower = displayName.toLowerCase(Locale.ROOT);
            if (lower.endsWith(".xhtml") || lower.endsWith(".xht")) return "application/xhtml+xml";
            if (lower.endsWith(".svg")) return "image/svg+xml";
            if (lower.endsWith(".html") || lower.endsWith(".htm")) return "text/html";
        }
        return "text/html";
    }
    private static String extractCharset(String rawMime) {
        if (rawMime == null) return "UTF-8";
        for (String part : rawMime.split(";")) {
            String trimmed = part.trim();
            if (trimmed.regionMatches(true, 0, "charset=", 0, 8)) {
                String charset = trimmed.substring(8).trim();
                if (charset.length() >= 2 && charset.startsWith("\"") && charset.endsWith("\"")) {
                    charset = charset.substring(1, charset.length() - 1).trim();
                }
                if (!charset.isEmpty()) return charset;
            }
        }
        return "UTF-8";
    }
    private static WebResourceResponse localNotFoundResponse() {
        byte[] body = ("<!doctype html><meta charset=utf-8>" +
                "<body style='margin:0;padding:16px;font:16px sans-serif;color:#eee;background:#222'>" +
                "Local HTML file could not be opened.</body>").getBytes(StandardCharsets.UTF_8);
        return new WebResourceResponse("text/html", "UTF-8", 404, "Not Found",
                Collections.singletonMap("Cache-Control", "no-store"), new ByteArrayInputStream(body));
    }
    private static WebResourceResponse emptyErrorResponse(int statusCode, String reason) {
        return new WebResourceResponse("text/plain", "UTF-8", statusCode, reason,
                Collections.singletonMap("Cache-Control", "no-store"), new ByteArrayInputStream(new byte[0]));
    }
    private boolean isDisallowedLocalScheme(Uri reqUri) {
        if (reqUri == null) return false;
        String scheme = reqUri.getScheme();
        if ("content".equalsIgnoreCase(scheme)) return true;
        return !allowFileAccess && "file".equalsIgnoreCase(scheme);
    }
    private WebResourceResponse openLocalDocumentResponse() {
        Map<String, String> headers = Collections.singletonMap("Cache-Control", "no-store");
        String rawMime = null;
        try {
            rawMime = context.getContentResolver().getType(localContentUri);
        } catch (RuntimeException e) {
            Log.w(TAG, "Failed to query MIME type for " + localContentUri, e);
        }
        String mime = normalizeLocalHtmlMime(rawMime, localDisplayName);
        String encoding = extractCharset(rawMime);
        try {
            InputStream stream = context.getContentResolver().openInputStream(localContentUri);
            if (stream == null) {
                Log.w(TAG, "ContentResolver returned null stream for " + localContentUri);
                return localNotFoundResponse();
            }
            return new WebResourceResponse(mime, encoding, 200, "OK", headers, stream);
        } catch (Exception e) {
            Log.w(TAG, "Failed to open local document: " + localContentUri, e);
            return localNotFoundResponse();
        }
    }
    private static String buildDesktopUserAgent(Context ctx) {
        String chromeToken = "Chrome/131.0.0.0";
        try {
            String defUa = WebSettings.getDefaultUserAgent(ctx);
            if (defUa != null) {
                Matcher m = CHROME_VERSION_PATTERN.matcher(defUa);
                if (m.find()) {
                    chromeToken = m.group(0);
                }
            }
        } catch (RuntimeException e) {
            Log.w(TAG, "Failed to read default WebView UA; using fallback Chrome version", e);
        }
        return "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
                + chromeToken + " Safari/537.36";
    }

    private static void applyDesktopClientHints(WebSettings settings) {
        try {
            if (!WebViewFeature.isFeatureSupported(WebViewFeature.USER_AGENT_METADATA)) {
                Log.i(TAG, "WebView USER_AGENT_METADATA not supported; desktop UA only");
                return;
            }
            UserAgentMetadata current = WebSettingsCompat.getUserAgentMetadata(settings);
            UserAgentMetadata desktopMeta = new UserAgentMetadata.Builder(current)
                    .setMobile(false)
                    .setPlatform("Linux")
                    .setPlatformVersion("")
                    .setModel("")
                    .setArchitecture("x86")
                    .setBitness(64)
                    .build();
            WebSettingsCompat.setUserAgentMetadata(settings, desktopMeta);
            Log.i(TAG, "Applied desktop Client Hints (mobile=false, platform=Linux, bitness=64)");
        } catch (Throwable t) {
            Log.w(TAG, "Failed to apply desktop Client Hints; desktop UA still active", t);
        }
    }

    private void createWeb() {
        if (closed || container == null) return;
        if (localContentUri != null && localVirtualUri == null) {
            String displayName = resolveDisplayName(context, localContentUri);
            localDisplayName = displayName;
            localVirtualUri = new Uri.Builder()
                    .scheme("https")
                    .authority(localVirtualHost != null ? localVirtualHost : LOCAL_VIRTUAL_HOST)
                    .appendPath(displayName)
                    .build();
        }
        web = new WebView(presentation.getContext());
        web.setBackgroundColor(Color.TRANSPARENT);
        WebSettings settings = web.getSettings();
        settings.setJavaScriptEnabled(true);
        settings.setDomStorageEnabled(true);
        settings.setSupportZoom(true);
        settings.setBuiltInZoomControls(true);
        settings.setDisplayZoomControls(false);
        settings.setAllowFileAccess(allowFileAccess);
        settings.setAllowContentAccess(false);
        settings.setAllowFileAccessFromFileURLs(false);
        settings.setAllowUniversalAccessFromFileURLs(false);
        if (desktopMode) {
            String desktopUa = buildDesktopUserAgent(presentation.getContext());
            settings.setUserAgentString(desktopUa);
            applyDesktopClientHints(settings);
        }
        if (fitWidth) {
            settings.setUseWideViewPort(true);
            settings.setLoadWithOverviewMode(true);
        }
        if (audioReroute) {
            settings.setMediaPlaybackRequiresUserGesture(false);
            web.addJavascriptInterface(new AudioBridge(), "__obsAudio");
        }
        web.setWebViewClient(new WebViewClient() {
            @Override public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest request) {
                return request != null && isDisallowedLocalScheme(request.getUrl());
            }
            @Override public WebResourceResponse shouldInterceptRequest(WebView view, WebResourceRequest request) {
                if (closed || request == null)
                    return null;
                Uri reqUri = request.getUrl();
                if (isDisallowedLocalScheme(reqUri)) {
                    return emptyErrorResponse(403, "Forbidden");
                }
                if (localContentUri == null || localVirtualUri == null || localVirtualHost == null)
                    return null;
                if (reqUri == null || !"https".equalsIgnoreCase(reqUri.getScheme())
                        || !localVirtualHost.equalsIgnoreCase(reqUri.getHost())) {
                    return null;
                }
                String expectedPath = localVirtualUri.getPath();
                if (expectedPath != null && expectedPath.equals(reqUri.getPath())) {
                    return openLocalDocumentResponse();
                }
                return emptyErrorResponse(404, "Not Found");
            }
            @Override public void onPageStarted(WebView view, String pageUrl, Bitmap favicon) {
                injectAudioHook(view);
            }
            @Override public void onPageFinished(WebView view, String pageUrl) {
                if (closed || view != web) return;
                injectAudioHook(view);
                if (css != null && !css.isEmpty()) {
                    String quoted = JSONObject.quote(css);
                    view.evaluateJavascript("(function(){var s=document.getElementById('__obs_custom_css');" +
                            "if(!s){s=document.createElement('style');s.id='__obs_custom_css';document.head.appendChild(s);}" +
                            "s.textContent=" + quoted + ";})()", null);
                }
            }
            @Override public boolean onRenderProcessGone(WebView view, RenderProcessGoneDetail detail) {
                if (view != web) return true;
                Log.w(TAG, "WebView renderer exited; recreating");
                if (container != null) container.removeView(view);
                view.destroy();
                if (web == view) { web = null; touching = false; multiTouching = false; }
                if (!closed) ui.postDelayed(ObsBrowserHost.this::createWebSafe, 1000);
                return true;
            }
        });
        container.addView(web, new FrameLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));
        String loadTarget = localVirtualUri != null ? localVirtualUri.toString()
                : (url == null || url.isEmpty() ? "about:blank" : url);
        if (!visible)
            web.onPause();
        installPageApi(web, loadTarget);
        web.loadUrl(loadTarget);
    }
    public boolean hasFailed() {
        return failed;
    }

    public void reload() {
        ui.post(() -> {
            if (!closed && web != null) {
                Log.i(TAG, "reload url=" + web.getUrl());
                web.stopLoading();
                web.reload();
            }
        });
    }
    public void goBack() {
        ui.post(() -> {
            if (!closed && web != null) {
                boolean can = web.canGoBack();
                Log.i(TAG, "goBack canGoBack=" + can + " url=" + web.getUrl());
                if (can) web.goBack();
            }
        });
    }
    public void setVisible(boolean visible) {
        ui.post(() -> {
            if (closed || this.visible == visible)
                return;
            this.visible = visible;
            if (web != null) {
                if (visible)
                    web.onResume();
                else
                    web.onPause();
            }
        });
    }
    public void touch(int x, int y, int action) {
        ui.post(() -> {
            if (closed || web == null) return;
            long now = SystemClock.uptimeMillis();
            if (multiTouching) {
                dispatchMultiTouch(MotionEvent.ACTION_CANCEL, 2, lastMultiX0, lastMultiY0, lastMultiX1, lastMultiY1, now);
                multiTouching = false;
            }
            if (action == MotionEvent.ACTION_DOWN) {
                if (touching) dispatchTouch(MotionEvent.ACTION_CANCEL, x, y, now);
                downTime = now; touching = true;
                web.requestFocus();
            } else if (!touching) return;
            dispatchTouch(action, x, y, now);
            if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) touching = false;
        });
    }
    /** 2-finger pinch-to-zoom / pan: action 0=begin, 1=move, 2=end, 3=cancel. */
    public void touchMulti(int action, int x0, int y0, int x1, int y1) {
        ui.post(() -> {
            if (closed || web == null) return;
            long now = SystemClock.uptimeMillis();
            if (action == 0) {
                if (touching) {
                    dispatchTouch(MotionEvent.ACTION_CANCEL, x0, y0, now);
                    touching = false;
                }
                if (multiTouching) {
                    dispatchMultiTouch(MotionEvent.ACTION_CANCEL, 2, lastMultiX0, lastMultiY0, lastMultiX1, lastMultiY1, now);
                }
                downTime = now;
                multiTouching = true;
                lastMultiX0 = x0; lastMultiY0 = y0; lastMultiX1 = x1; lastMultiY1 = y1;
                web.requestFocus();
                dispatchMultiTouch(MotionEvent.ACTION_DOWN, 1, x0, y0, x1, y1, now);
                dispatchMultiTouch(MotionEvent.ACTION_POINTER_DOWN | (1 << MotionEvent.ACTION_POINTER_INDEX_SHIFT),
                        2, x0, y0, x1, y1, now + 1);
            } else if (action == 1) {
                if (!multiTouching) return;
                lastMultiX0 = x0; lastMultiY0 = y0; lastMultiX1 = x1; lastMultiY1 = y1;
                dispatchMultiTouch(MotionEvent.ACTION_MOVE, 2, x0, y0, x1, y1, Math.max(now, downTime + 2));
            } else if (action == 2) {
                if (!multiTouching) return;
                lastMultiX0 = x0; lastMultiY0 = y0; lastMultiX1 = x1; lastMultiY1 = y1;
                long endTime = Math.max(now, downTime + 3);
                dispatchMultiTouch(MotionEvent.ACTION_POINTER_UP | (1 << MotionEvent.ACTION_POINTER_INDEX_SHIFT),
                        2, x0, y0, x1, y1, endTime);
                dispatchMultiTouch(MotionEvent.ACTION_UP, 1, x0, y0, x1, y1, endTime + 1);
                multiTouching = false;
            } else if (action == 3) {
                if (!multiTouching) return;
                dispatchMultiTouch(MotionEvent.ACTION_CANCEL, 2, x0, y0, x1, y1, now);
                multiTouching = false;
            }
        });
    }
    public void rightClick(int x, int y) {
        ui.post(() -> {
            if (closed || web == null) return;
            long now = SystemClock.uptimeMillis();
            if (multiTouching) {
                dispatchMultiTouch(MotionEvent.ACTION_CANCEL, 2, lastMultiX0, lastMultiY0, lastMultiX1, lastMultiY1, now);
                multiTouching = false;
            }
            if (touching) {
                dispatchTouch(MotionEvent.ACTION_CANCEL, x, y, now);
                touching = false;
            }
            web.requestFocus();
            dispatchMouseButton(MotionEvent.ACTION_DOWN, MotionEvent.BUTTON_SECONDARY, x, y, now, now);
            dispatchMouseButton(MotionEvent.ACTION_BUTTON_PRESS, MotionEvent.BUTTON_SECONDARY, x, y, now, now);
            dispatchMouseButton(MotionEvent.ACTION_BUTTON_RELEASE, 0, x, y, now, now + 1);
            dispatchMouseButton(MotionEvent.ACTION_UP, 0, x, y, now, now + 1);
        });
    }
    public void wheel(int x, int y, int dx, int dy) {
        ui.post(() -> {
            if (closed || web == null) return;
            long now = SystemClock.uptimeMillis();
            MotionEvent.PointerProperties[] props = new MotionEvent.PointerProperties[1];
            props[0] = new MotionEvent.PointerProperties();
            props[0].id = 0;
            props[0].toolType = MotionEvent.TOOL_TYPE_MOUSE;
            MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[1];
            coords[0] = new MotionEvent.PointerCoords();
            coords[0].x = x;
            coords[0].y = y;
            coords[0].setAxisValue(MotionEvent.AXIS_HSCROLL, dx / 40f);
            coords[0].setAxisValue(MotionEvent.AXIS_VSCROLL, dy / 40f);
            MotionEvent ev = MotionEvent.obtain(now, now, MotionEvent.ACTION_SCROLL, 1, props, coords,
                    0, 0, 1f, 1f, 0, 0, InputDevice.SOURCE_MOUSE, 0);
            try { web.dispatchGenericMotionEvent(ev); } finally { ev.recycle(); }
        });
    }
    private void dispatchTouch(int action, int x, int y, long now) {
        MotionEvent event = MotionEvent.obtain(downTime, now, action, x, y, 0);
        try { web.dispatchTouchEvent(event); } finally { event.recycle(); }
    }
    private void dispatchMultiTouch(int action, int count, int x0, int y0, int x1, int y1, long now) {
        MotionEvent.PointerProperties[] props = new MotionEvent.PointerProperties[count];
        MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[count];
        for (int i = 0; i < count; i++) {
            props[i] = new MotionEvent.PointerProperties();
            props[i].id = i;
            props[i].toolType = MotionEvent.TOOL_TYPE_FINGER;
            coords[i] = new MotionEvent.PointerCoords();
            coords[i].x = (i == 0) ? x0 : x1;
            coords[i].y = (i == 0) ? y0 : y1;
            coords[i].pressure = 1f;
            coords[i].size = 1f;
        }
        MotionEvent ev = MotionEvent.obtain(downTime, now, action, count, props, coords,
                0, 0, 1f, 1f, 0, 0, InputDevice.SOURCE_TOUCHSCREEN, 0);
        try { web.dispatchTouchEvent(ev); } finally { ev.recycle(); }
    }
    private void dispatchMouseButton(int action, int buttonState, int x, int y, long down, long now) {
        MotionEvent.PointerProperties[] props = new MotionEvent.PointerProperties[1];
        props[0] = new MotionEvent.PointerProperties();
        props[0].id = 0;
        props[0].toolType = MotionEvent.TOOL_TYPE_MOUSE;
        MotionEvent.PointerCoords[] coords = new MotionEvent.PointerCoords[1];
        coords[0] = new MotionEvent.PointerCoords();
        coords[0].x = x;
        coords[0].y = y;
        coords[0].pressure = (action == MotionEvent.ACTION_DOWN) ? 1f : 0f;
        coords[0].size = 1f;
        MotionEvent ev = MotionEvent.obtain(down, now, action, 1, props, coords,
                0, buttonState, 1f, 1f, 0, 0, InputDevice.SOURCE_MOUSE, 0);
        try {
            if (action == MotionEvent.ACTION_DOWN || action == MotionEvent.ACTION_UP) {
                web.dispatchTouchEvent(ev);
            } else {
                web.dispatchGenericMotionEvent(ev);
            }
        } finally {
            ev.recycle();
        }
    }
    /** No UI-thread wait: the producer is disconnected asynchronously. */
    public synchronized void close() {
        if (closed) return;
        closed = true;
        synchronized (audioLock) {
            nativeAudioSink = 0;
            audioPacket = null;
        }
        ui.post(() -> {
            try {
                cleanupUi();
            } finally {
                surface.release();
            }
        });
    }
    private void cleanupUi() {
        pendingPageQueries.clear();
        if (web != null) { touching = false; multiTouching = false; if (container != null) container.removeView(web); web.destroy(); web = null; }
        if (presentation != null) { try { presentation.dismiss(); } catch (RuntimeException e) { Log.w(TAG, "Presentation dismiss failed", e); } presentation = null; }
        if (display != null) { display.release(); display = null; }
        container = null;
    }
}
