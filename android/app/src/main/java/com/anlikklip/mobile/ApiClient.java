package com.anlikklip.mobile;

import android.content.ContentResolver;
import android.content.ContentValues;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.BitmapFactory;
import android.net.Network;
import android.media.MediaScannerConnection;
import android.net.Uri;
import android.os.Build;
import android.os.Environment;
import android.provider.MediaStore;
import android.util.LruCache;

import org.json.JSONArray;
import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.HttpURLConnection;
import java.net.URL;
import java.net.URLEncoder;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

public class ApiClient {
    public static class ServerInfo {
        public String pcName;
        public int port;
        public int clipCount;
        public String version;
    }

    public interface ProgressCallback {
        void onProgress(int percent);
    }

    private static final LruCache<String, Bitmap> thumbCache = new LruCache<>(64);

    // Limits for data coming from the server, which the phone cannot authenticate
    private static final int MAX_JSON_BYTES = 4 * 1024 * 1024;
    private static final int MAX_THUMB_BYTES = 2 * 1024 * 1024;
    private static final int MAX_CLIPS = 10000;
    private static final long MAX_CLIP_BYTES = 16L * 1024 * 1024 * 1024;

    // Network the user connected on. Requests are bound to it, so the PIN is not sent over another one.
    static volatile Network network;

    static HttpURLConnection open(URL url) throws IOException {
        Network n = network;
        return (HttpURLConnection) (n != null ? n.openConnection(url) : url.openConnection());
    }

    static Exception httpError(int code) {
        if (code == 401) return new SecurityException("PIN hatalı");
        if (code == 429) return new IllegalStateException("Çok fazla hatalı deneme. Bir süre bekleyip tekrar deneyin.");
        if (code == 403) return new IllegalStateException("PC bu adresi reddetti. PC'nin IP adresiyle bağlanın.");
        return new IllegalStateException("Sunucu hatası: HTTP " + code);
    }

    // A clip name must be a plain .mp4 base name: it is used to build local file paths.
    static boolean isSafeClipName(String name) {
        return isPlainMp4Name(name, 240);
    }

    private static boolean isPlainMp4Name(String name, int maxBytes) {
        if (name == null || name.length() <= 4
                || !name.regionMatches(true, name.length() - 4, ".mp4", 0, 4)
                || name.getBytes(StandardCharsets.UTF_8).length > maxBytes) return false;
        for (int i = 0; i < name.length(); i++) {
            char c = name.charAt(i);
            if (c == '/' || c == '\\' || Character.isISOControl(c)) return false;
        }
        return true;
    }

    static File safeChild(File dir, String name) throws IOException {
        File f = new File(dir, name);
        // 255: local names add "discord_" or "_kesit" to a listed name
        if (!isPlainMp4Name(name, 255) || !dir.getCanonicalFile().equals(f.getCanonicalFile().getParentFile())) {
            throw new IOException("Geçersiz dosya adı");
        }
        return f;
    }

    // Largest body accepted for a clip the server listed with this size
    static long maxClipBytes(long listedBytes) {
        if (listedBytes <= 0 || listedBytes >= MAX_CLIP_BYTES) return MAX_CLIP_BYTES;
        return Math.min(MAX_CLIP_BYTES, listedBytes + listedBytes / 8 + 16L * 1024 * 1024);
    }

    // org.json parses recursively: deeply nested input would end in StackOverflowError, which crashes the app
    static void checkJsonDepth(String json) throws IOException {
        int depth = 0;
        boolean inString = false;
        for (int i = 0; i < json.length(); i++) {
            char c = json.charAt(i);
            if (inString) {
                if (c == '\\') i++;
                else if (c == '"') inString = false;
            } else if (c == '"' || c == '\'') {
                // The server only writes double quotes; org.json's lenient single quotes are refused
                if (c == '\'') throw new IOException("Geçersiz sunucu yanıtı");
                inString = true;
            } else if (c == '/' || c == '#') {
                // org.json also accepts comments, which could hide quotes from this scan
                throw new IOException("Geçersiz sunucu yanıtı");
            } else if (c == '[' || c == '{') {
                if (++depth > 16) throw new IOException("Geçersiz sunucu yanıtı");
            } else if (c == ']' || c == '}') {
                depth--;
            }
        }
    }

    static void copyCapped(InputStream is,OutputStream os, long maxBytes) throws IOException {
        byte[] buf = new byte[64 * 1024];
        long copied = 0;
        int r;
        while ((r = is.read(buf)) != -1) {
            copied += r;
            if (copied > maxBytes) throw new IOException("Sunucu yanıtı çok büyük");
            os.write(buf, 0, r);
        }
        os.flush();
    }

    public static void clearThumbCache() {
        thumbCache.evictAll();
    }

    /** Returns the cached thumbnail without any I/O, or null. */
    public static Bitmap peekThumbnail(String host, int port, String fileName) {
        return thumbCache.get(host + ":" + port + "/" + fileName);
    }

    private static String baseUrl(String host, int port) {
        return "http://" + host.trim() + ":" + port;
    }

    private static String encode(String s) {
        try {
            return URLEncoder.encode(s, "UTF-8").replace("+", "%20");
        } catch (Exception e) {
            return s;
        }
    }

    public static String buildClipStreamUrl(String host, int port, String fileName) {
        return baseUrl(host, port) + "/api/clip?file=" + encode(fileName);
    }

    public static ServerInfo fetchInfo(String host, int port, String pin) throws Exception {
        String json = httpGetString(baseUrl(host, port) + "/api/info", pin);
        JSONObject obj = new JSONObject(json);
        ServerInfo info = new ServerInfo();
        info.pcName = obj.optString("pcName", "PC");
        info.port = obj.optInt("port", port);
        info.clipCount = obj.optInt("clipCount", 0);
        info.version = obj.optString("version", "1.2.0");
        return info;
    }

    public static List<ClipItem> fetchClips(String host, int port, String pin) throws Exception {
        String json = httpGetString(baseUrl(host, port) + "/api/clips", pin);
        JSONArray arr = new JSONArray(json);
        int count = Math.min(arr.length(), MAX_CLIPS);
        List<ClipItem> list = new ArrayList<>(count);
        for (int i = 0; i < count; i++) {
            JSONObject o = arr.getJSONObject(i);
            ClipItem item = new ClipItem();
            item.fileName = o.optString("fileName");
            if (!isSafeClipName(item.fileName)) continue;
            item.sizeBytes = o.optLong("sizeBytes", 0);
            item.durationSec = o.optDouble("durationSec", 0.0);
            item.width = o.optInt("width", 0);
            item.height = o.optInt("height", 0);
            item.date = o.optString("date", "");
            item.isFavorite = o.optBoolean("isFavorite", false);
            list.add(item);
        }
        return list;
    }

    public static Bitmap fetchThumbnail(String host, int port, String pin, String fileName) {
        String key = host + ":" + port + "/" + fileName;
        Bitmap cached = thumbCache.get(key);
        if (cached != null) return cached;

        HttpURLConnection conn = null;
        try {
            URL url = new URL(baseUrl(host, port) + "/api/thumb?file=" + encode(fileName));
            conn = open(url);
            conn.setConnectTimeout(4000);
            conn.setReadTimeout(6000);
            conn.setRequestProperty("X-Pin", pin);
            if (conn.getResponseCode() == 200) {
                try (InputStream is = conn.getInputStream()) {
                    ByteArrayOutputStream body = new ByteArrayOutputStream();
                    copyCapped(is, body, MAX_THUMB_BYTES);
                    Bitmap bmp = decodeThumbnail(body.toByteArray());
                    if (bmp != null) {
                        thumbCache.put(key, bmp);
                    }
                    return bmp;
                }
            }
        } catch (Exception | OutOfMemoryError ignored) {
        } finally {
            if (conn != null) conn.disconnect();
        }
        return null;
    }

    private static Bitmap decodeThumbnail(byte[] data) {
        BitmapFactory.Options opts = new BitmapFactory.Options();
        opts.inJustDecodeBounds = true;
        BitmapFactory.decodeByteArray(data, 0, data.length, opts);
        int side = Math.max(opts.outWidth, opts.outHeight);
        if (side <= 0 || side > 8192) return null;
        opts.inSampleSize = 1;
        while (side / opts.inSampleSize > 640) opts.inSampleSize *= 2;
        opts.inJustDecodeBounds = false;
        return BitmapFactory.decodeByteArray(data, 0, data.length, opts);
    }

    public static void downloadClipToGallery(
            Context context,
            String host,
            int port,
            String pin,
            ClipItem clip,
            ProgressCallback progressCallback
    ) throws Exception {
        HttpURLConnection conn = null;
        try {
            if (!isSafeClipName(clip.fileName)) throw new IllegalStateException("Geçersiz dosya adı");
            URL url = new URL(buildClipStreamUrl(host, port, clip.fileName));
            conn = open(url);
            conn.setConnectTimeout(6000);
            conn.setReadTimeout(30000);
            conn.setRequestProperty("X-Pin", pin);

            int code = conn.getResponseCode();
            if (code != 200) throw httpError(code);

            long totalBytes = conn.getContentLengthLong();
            if (totalBytes <= 0) totalBytes = clip.sizeBytes;

            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                ContentResolver resolver = context.getContentResolver();
                ContentValues values = new ContentValues();
                values.put(MediaStore.Video.Media.DISPLAY_NAME, clip.fileName);
                values.put(MediaStore.Video.Media.MIME_TYPE, "video/mp4");
                values.put(MediaStore.Video.Media.RELATIVE_PATH, Environment.DIRECTORY_MOVIES + "/AnlikKlip");
                values.put(MediaStore.Video.Media.IS_PENDING, 1);

                Uri uri = resolver.insert(MediaStore.Video.Media.EXTERNAL_CONTENT_URI, values);
                if (uri == null) throw new IllegalStateException("Galeriye dosya oluşturulamadı");

                try (InputStream is = conn.getInputStream();
                     OutputStream os = resolver.openOutputStream(uri)) {
                    if (os == null) throw new IllegalStateException("Çıkış akışı açılamadı");
                    copyStreamWithProgress(is, os, totalBytes, maxClipBytes(clip.sizeBytes), progressCallback);
                } catch (Exception e) {
                    resolver.delete(uri, null, null);
                    throw e;
                }

                ContentValues doneValues = new ContentValues();
                doneValues.put(MediaStore.Video.Media.IS_PENDING, 0);
                resolver.update(uri, doneValues, null, null);
            } else {
                File dir = new File(Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_MOVIES), "AnlikKlip");
                if (!dir.exists() && !dir.mkdirs()) {
                    throw new IllegalStateException("Klasör oluşturulamadı");
                }
                File outFile = safeChild(dir, clip.fileName);
                try (InputStream is = conn.getInputStream();
                     OutputStream os = new FileOutputStream(outFile)) {
                    copyStreamWithProgress(is, os, totalBytes, maxClipBytes(clip.sizeBytes), progressCallback);
                } catch (Exception e) {
                    outFile.delete();
                    throw e;
                }
                MediaScannerConnection.scanFile(context, new String[]{outFile.getAbsolutePath()}, new String[]{"video/mp4"}, null);
            }
        } finally {
            if (conn != null) conn.disconnect();
        }
    }

    private static void copyStreamWithProgress(InputStream is, OutputStream os, long totalBytes, long maxBytes, ProgressCallback cb) throws Exception {
        byte[] buf = new byte[64 * 1024];
        long copied = 0;
        int lastPct = -1;
        int r;
        while ((r = is.read(buf)) != -1) {
            copied += r;
            if (copied > maxBytes) throw new IOException("Sunucu yanıtı çok büyük");
            os.write(buf, 0, r);
            if (cb != null && totalBytes > 0) {
                int pct = (int) Math.min(100, (copied * 100L) / totalBytes);
                if (pct != lastPct) {
                    lastPct = pct;
                    cb.onProgress(pct);
                }
            }
        }
        os.flush();
    }

    private static String httpGetString(String urlStr, String pin) throws Exception {
        HttpURLConnection conn = null;
        try {
            URL url = new URL(urlStr);
            conn = open(url);
            conn.setConnectTimeout(4000);
            conn.setReadTimeout(8000);
            conn.setRequestProperty("X-Pin", pin);
            int code = conn.getResponseCode();
            if (code != 200) throw httpError(code);

            ByteArrayOutputStream body = new ByteArrayOutputStream();
            try (InputStream is = conn.getInputStream()) {
                copyCapped(is, body, MAX_JSON_BYTES);
            }
            String json = new String(body.toByteArray(), StandardCharsets.UTF_8);
            checkJsonDepth(json);
            return json;
        } finally {
            if (conn != null) conn.disconnect();
        }
    }
}
