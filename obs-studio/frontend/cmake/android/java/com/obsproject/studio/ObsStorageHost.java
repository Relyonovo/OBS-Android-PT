/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.content.ContentValues;
import android.content.ContentResolver;
import android.content.Context;
import android.database.Cursor;
import android.net.Uri;
import android.os.Environment;
import android.os.ParcelFileDescriptor;
import android.os.StatFs;
import android.os.Build;
import android.os.storage.StorageManager;
import android.os.storage.StorageVolume;
import android.provider.DocumentsContract;
import android.provider.MediaStore;
import android.provider.OpenableColumns;
import android.util.Log;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.Arrays;
import java.util.List;
import java.util.Locale;

/** Scoped-storage recording destinations. No all-files-access permission. */
public final class ObsStorageHost {
    private static final String TAG = "OBS-storage";
    private ObsStorageHost() {}

    public static String defaultVideoDirectory() {
        if (!Environment.MEDIA_MOUNTED.equals(Environment.getExternalStorageState())) return "";
        File movies = Environment.getExternalStoragePublicDirectory(Environment.DIRECTORY_MOVIES);
        return movies == null ? "" : new File(movies, "OBS").getAbsolutePath();
    }

    private static String relative(String path) {
        if (path == null || path.isEmpty()) return null;
        String root = Environment.getExternalStorageDirectory().getAbsolutePath();
        String p = path.startsWith(root + "/") ? path.substring(root.length() + 1) : path;
        if (p.startsWith("/sdcard/")) p = p.substring(8);
        if (p.endsWith("/")) p = p.substring(0, p.length() - 1);
        if (p.contains("..") || p.contains("\\")) return null;
        for (String folder : new String[]{Environment.DIRECTORY_DOWNLOADS, Environment.DIRECTORY_MOVIES, Environment.DIRECTORY_DCIM, Environment.DIRECTORY_MUSIC})
            if (p.equals(folder) || p.startsWith(folder + "/")) return p + "/";
        return null;
    }
    public static boolean managed(String path) { return path != null && (path.startsWith("content://") || relative(path) != null); }
    private static boolean hasUriPermission(Context context, Uri uri, boolean requireWrite) {
        if (context == null || uri == null)
            return false;
        final int pid = android.os.Process.myPid();
        final int uid = android.os.Process.myUid();
        final int flag = requireWrite
                ? android.content.Intent.FLAG_GRANT_WRITE_URI_PERMISSION
                : android.content.Intent.FLAG_GRANT_READ_URI_PERMISSION;
        if (context.checkUriPermission(uri, pid, uid, flag)
                == android.content.pm.PackageManager.PERMISSION_GRANTED) {
            return true;
        }
        try {
            if (DocumentsContract.isTreeUri(uri)) {
                Uri doc = DocumentsContract.buildDocumentUriUsingTree(uri, DocumentsContract.getTreeDocumentId(uri));
                return context.checkUriPermission(doc, pid, uid, flag)
                        == android.content.pm.PackageManager.PERMISSION_GRANTED;
            }
        } catch (Exception ignored) {
        }
        return false;
    }

    static String reencodeContentUri(String uriString) {
        if (uriString == null || !uriString.startsWith("content://"))
            return uriString;
        final int schemeEnd = uriString.indexOf("://");
        final int pathStart = uriString.indexOf('/', schemeEnd + 3);
        if (pathStart < 0)
            return uriString;
        final String prefix = uriString.substring(0, pathStart);
        final String rest = uriString.substring(pathStart);
        // Preserve URI path/query structural delimiters and existing %XX escapes, while encoding
        // spaces, non-ASCII, brackets, hashes, etc. that QUrl::PrettyDecoded may have decoded.
        final StringBuilder out = new StringBuilder(uriString.length() + 16);
        out.append(prefix);
        for (int i = 0; i < rest.length(); i++) {
            final char ch = rest.charAt(i);
            if (ch == '%' && i + 2 < rest.length()
                    && isHexDigit(rest.charAt(i + 1)) && isHexDigit(rest.charAt(i + 2))) {
                out.append(ch).append(rest.charAt(i + 1)).append(rest.charAt(i + 2));
                i += 2;
            } else if (isAllowedUriRestChar(ch)) {
                out.append(ch);
            } else {
                out.append(Uri.encode(String.valueOf(ch)));
            }
        }
        return out.toString();
    }

    private static boolean isHexDigit(char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }

    private static boolean isAllowedUriRestChar(char c) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))
            return true;
        return c == '/' || c == '-' || c == '.' || c == '_' || c == '~'
                || c == ':' || c == '@' || c == '!' || c == '$' || c == '&'
                || c == '\'' || c == '(' || c == ')' || c == '*' || c == '+'
                || c == ',' || c == ';' || c == '=' || c == '?';
    }

    public static Uri resolveContentUri(Context context, String path, boolean requireWrite) {
        Uri raw = Uri.parse(path);
        if (context == null || path == null || !path.startsWith("content://"))
            return raw;
        if (hasUriPermission(context, raw, requireWrite))
            return raw;
        // Fallback 1: match against persisted URI permissions by decoded string so legacy saved
        // URIs decoded by QFileDialog::getOpenFileName/getExistingDirectory recover the exact grant.
        final String targetDecoded = Uri.decode(path);
        try {
            for (android.content.UriPermission perm : context.getContentResolver().getPersistedUriPermissions()) {
                if (requireWrite ? !perm.isWritePermission() : !perm.isReadPermission())
                    continue;
                Uri candidate = perm.getUri();
                if (candidate != null && targetDecoded.equals(Uri.decode(candidate.toString()))) {
                    return candidate;
                }
            }
        } catch (Exception ignored) {
        }
        // Fallback 2: re-encode raw spaces / non-ASCII / brackets / hashes for non-persisted grants.
        final String reencoded = reencodeContentUri(path);
        if (!reencoded.equals(path)) {
            Uri candidate = Uri.parse(reencoded);
            if (hasUriPermission(context, candidate, requireWrite)) {
                return candidate;
            }
        }
        return raw;
    }

    public static boolean writable(Context context, String path) {
        if (relative(path) != null) return true;
        try {
            Uri tree = resolveContentUri(context, path, true);
            Uri doc = DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
            try (Cursor c = context.getContentResolver().query(doc,
                    new String[]{DocumentsContract.Document.COLUMN_FLAGS}, null, null, null)) {
                return c != null && c.moveToFirst() && (c.getLong(0) & DocumentsContract.Document.FLAG_DIR_SUPPORTS_CREATE) != 0
                        && context.checkUriPermission(doc, android.os.Process.myPid(), android.os.Process.myUid(),
                            android.content.Intent.FLAG_GRANT_WRITE_URI_PERMISSION) == android.content.pm.PackageManager.PERMISSION_GRANTED;
            }
        } catch (Exception e) { Log.e(TAG, "Directory permission unavailable; select it again", e); return false; }
    }
    public static String create(Context context, String path, String name) {
        return create(context, path, name, false);
    }

    public static String createReplay(Context context, String path, String name) {
        return create(context, path, name, true);
    }

    private static String create(Context context, String path, String name, boolean pending) {
        try {
            if (name.isEmpty() || name.contains("/") || name.contains("\\"))
                throw new IllegalArgumentException("Filename subdirectories are unsupported for document destinations");
            String lowerName = name.toLowerCase(Locale.ROOT);
            int dot = lowerName.lastIndexOf('.');
            String ext = dot >= 0 ? lowerName.substring(dot + 1) : "";
            String mime;
            switch (ext) {
                case "png": mime = "image/png"; break;
                case "mov": mime = "video/quicktime"; break;
                case "flv": mime = "video/x-flv"; break;
                case "mkv": mime = "video/x-matroska"; break;
                case "webm": mime = "video/webm"; break;
                case "avi": mime = "video/x-msvideo"; break;
                case "ts": mime = "video/mp2t"; break;
                case "m4a": mime = "audio/mp4"; break;
                case "aac": mime = "audio/aac"; break;
                case "wav": mime = "audio/wav"; break;
                case "flac": mime = "audio/flac"; break;
                case "mp3": mime = "audio/mpeg"; break;
                case "opus": case "oga": mime = "audio/ogg"; break;
                default:
                    String detected = android.webkit.MimeTypeMap.getSingleton().getMimeTypeFromExtension(ext);
                    mime = detected != null ? detected : "application/octet-stream";
                    break;
            }
            boolean image = mime.startsWith("image/");
            boolean audio = mime.startsWith("audio/");
            Uri result;
            if (path.startsWith("content://")) {
                Uri tree = resolveContentUri(context, path, true);
                try {
                    context.getContentResolver().takePersistableUriPermission(tree,
                        android.content.Intent.FLAG_GRANT_READ_URI_PERMISSION | android.content.Intent.FLAG_GRANT_WRITE_URI_PERMISSION);
                } catch (SecurityException e) { Log.w(TAG, "Cannot extend directory grant; using existing permission", e); }
                Uri parent = DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
                result = DocumentsContract.createDocument(context.getContentResolver(), parent, mime, name);
            } else {
                String rel = relative(path);
                if (rel == null) return "";
                // MediaStore stores screenshots in Pictures when recordings are under Movies.
                if (image && rel.startsWith(Environment.DIRECTORY_MOVIES + "/"))
                    rel = Environment.DIRECTORY_PICTURES + rel.substring(Environment.DIRECTORY_MOVIES.length());
                ContentValues values = new ContentValues();
                values.put(MediaStore.MediaColumns.DISPLAY_NAME, name);
                values.put(MediaStore.MediaColumns.MIME_TYPE, mime);
                values.put(MediaStore.MediaColumns.RELATIVE_PATH, rel);
                if (pending) values.put(MediaStore.MediaColumns.IS_PENDING, 1);
                Uri collection;
                if (rel.startsWith(Environment.DIRECTORY_DOWNLOADS + "/"))
                    collection = MediaStore.Downloads.EXTERNAL_CONTENT_URI;
                else if (image)
                    collection = MediaStore.Images.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY);
                else if (audio && rel.startsWith(Environment.DIRECTORY_MUSIC + "/"))
                    collection = MediaStore.Audio.Media.getContentUri(MediaStore.VOLUME_EXTERNAL_PRIMARY);
                else if (mime.startsWith("video/") && !rel.startsWith(Environment.DIRECTORY_MUSIC + "/"))
                    collection = MediaStore.Video.Media.EXTERNAL_CONTENT_URI;
                else
                    throw new IllegalArgumentException("Use Music, Download or a document directory for audio output");
                result = context.getContentResolver().insert(collection, values);
            }
            if (result == null) throw new IllegalStateException("Provider could not create output document");
            return result.toString();
        } catch (Exception e) { Log.e(TAG, "Cannot create output document in " + path, e); return ""; }
    }

    public static boolean remove(Context context, String path) {
        try {
            Uri uri = Uri.parse(path);
            if (DocumentsContract.isDocumentUri(context, uri))
                return DocumentsContract.deleteDocument(context.getContentResolver(), uri);
            return context.getContentResolver().delete(uri, null, null) == 1;
        } catch (Exception e) {
            Log.w(TAG, "Cannot remove incomplete document", e);
            return false;
        }
    }

    public static boolean finishReplay(Context context, String path, boolean publish) {
        if (!publish) return remove(context, path);
        Uri uri = Uri.parse(path);
        try {
            if (DocumentsContract.isDocumentUri(context, uri)) return true;
            ContentValues values = new ContentValues();
            values.put(MediaStore.MediaColumns.IS_PENDING, 0);
            return context.getContentResolver().update(uri, values, null, null) == 1;
        } catch (Exception e) {
            Log.e(TAG, "Cannot finish replay document", e);
            return false;
        }
    }

    public static boolean exportProfile(Context context, String treePath, String sourcePath,
                                        String directoryName, String[] files) {
        ContentResolver resolver = context.getContentResolver();
        Uri folder = null;
        try {
            Uri tree = resolveContentUri(context, treePath, true);
            Uri parent = DocumentsContract.buildDocumentUriUsingTree(tree, DocumentsContract.getTreeDocumentId(tree));
            File source = new File(sourcePath);
            if (!new File(source, "basic.ini").isFile()) throw new IOException("Profile has no basic.ini");

            // Use a new folder so a failed export cannot damage an earlier backup.
            folder = DocumentsContract.createDocument(resolver, parent,
                    DocumentsContract.Document.MIME_TYPE_DIR, directoryName);
            if (folder == null) throw new IOException("Could not create profile directory");

            byte[] buffer = new byte[16384];
            for (String name : files) {
                File file = new File(source, name);
                if (!file.exists() && !"basic.ini".equals(name)) continue;
                String mime = name.endsWith(".json") ? "application/json" : "application/octet-stream";
                Uri document = DocumentsContract.createDocument(resolver, folder, mime, name);
                if (document == null) throw new IOException("Could not create " + name);
                try (InputStream input = new FileInputStream(file);
                     OutputStream output = resolver.openOutputStream(document, "wt")) {
                    copyProfileFile(input, output, buffer);
                }
            }
            return true;
        } catch (Exception e) {
            Log.e(TAG, "Could not export profile", e);
            if (folder != null) remove(context, folder.toString());
            return false;
        }
    }

    public static String importProfile(Context context, String treePath, String destinationPath, String[] files) {
        ContentResolver resolver = context.getContentResolver();
        try {
            Uri tree = resolveContentUri(context, treePath, false);
            String id = DocumentsContract.getTreeDocumentId(tree);
            Uri folder = DocumentsContract.buildDocumentUriUsingTree(tree, id);
            String directoryName;
            try (Cursor directory = resolver.query(folder,
                    new String[]{DocumentsContract.Document.COLUMN_DISPLAY_NAME}, null, null, null)) {
                if (directory == null || !directory.moveToFirst()) throw new IOException("Could not read profile directory");
                directoryName = directory.getString(0);
            }

            Uri children = DocumentsContract.buildChildDocumentsUriUsingTree(tree, id);
            String[] columns = {DocumentsContract.Document.COLUMN_DOCUMENT_ID, DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                    DocumentsContract.Document.COLUMN_MIME_TYPE};
            byte[] buffer = new byte[16384];
            List<String> profileFiles = Arrays.asList(files);
            try (Cursor list = resolver.query(children, columns, null, null, null)) {
                if (list == null) throw new IOException("Could not list profile directory");
                while (list.moveToNext()) {
                    String name = list.getString(1);
                    if (!profileFiles.contains(name) ||
                            DocumentsContract.Document.MIME_TYPE_DIR.equals(list.getString(2))) continue;
                    File destination = new File(destinationPath, name);
                    if (destination.exists()) throw new IOException("Duplicate profile file " + name);
                    Uri document = DocumentsContract.buildDocumentUriUsingTree(tree, list.getString(0));
                    try (InputStream input = resolver.openInputStream(document);
                         OutputStream output = new FileOutputStream(destination)) {
                        copyProfileFile(input, output, buffer);
                    }
                }
            }
            return directoryName;
        } catch (Exception e) {
            Log.e(TAG, "Could not import profile", e);
            return "";
        }
    }

    private static void copyProfileFile(InputStream input, OutputStream output, byte[] buffer) throws IOException {
        if (input == null || output == null) throw new IOException("Could not open profile file");
        int size;
        while ((size = input.read(buffer)) != -1) output.write(buffer, 0, size);
    }

    public static String exportFileToUri(Context context, String sourcePath, String destinationUri,
                                         boolean prependUtf8Bom) {
        if (context == null || sourcePath == null || destinationUri == null)
            return "Invalid arguments";
        ContentResolver resolver = context.getContentResolver();
        Uri uri = Uri.parse(destinationUri);
        OutputStream output = null;
        try {
            try {
                output = resolver.openOutputStream(uri, "wt");
            } catch (Exception first) {
                output = resolver.openOutputStream(uri, "w");
            }
            if (output == null)
                return "Could not open output stream for " + destinationUri;
            try (InputStream input = new FileInputStream(new File(sourcePath));
                 OutputStream out = output) {
                output = null;
                byte[] buffer = new byte[65536];
                int firstRead = input.read(buffer);
                if (prependUtf8Bom) {
                    boolean hasBom = firstRead >= 3 &&
                            (buffer[0] & 0xFF) == 0xEF &&
                            (buffer[1] & 0xFF) == 0xBB &&
                            (buffer[2] & 0xFF) == 0xBF;
                    if (!hasBom)
                        out.write(new byte[]{(byte) 0xEF, (byte) 0xBB, (byte) 0xBF});
                }
                if (firstRead > 0)
                    out.write(buffer, 0, firstRead);
                int size;
                while ((size = input.read(buffer)) != -1)
                    out.write(buffer, 0, size);
                out.flush();
            }
            return "";
        } catch (Exception e) {
            Log.e(TAG, "Cannot export file to " + destinationUri, e);
            return e.getMessage() != null && !e.getMessage().isEmpty() ? e.getMessage() : e.toString();
        } finally {
            if (output != null) {
                try { output.close(); } catch (IOException ignored) {}
            }
        }
    }

    public static int open(Context context, String path, String mode) {
        final String pfdMode = mode.startsWith("w") ? "rwt" : mode.startsWith("a") ? "wa" : "r";
        final boolean writeMode = !"r".equals(pfdMode);
        final Uri uri = resolveContentUri(context, path, writeMode);
        try (ParcelFileDescriptor fd = context.getContentResolver().openFileDescriptor(uri, pfdMode)) {
            if (fd == null) return -1;
            // MP4 finalisation seeks. Reject pipe/cloud providers before recording, but allow
            // sequential/pipe providers when opening read-only media/images/text documents.
            if (writeMode) {
                android.system.Os.lseek(fd.getFileDescriptor(), 0, android.system.OsConstants.SEEK_CUR);
            }
            return fd.detachFd(); // fclose in libobs owns this descriptor.
        } catch (Exception e) { Log.e(TAG, "Cannot open document (" + pfdMode + ")", e); return -1; }
    }
    /** Return "displayName|mimeType" for a content:// document or MediaStore URI, or "" if unavailable. */
    public static String queryDocumentInfo(Context context, String path) {
        if (context == null || path == null || !path.startsWith("content://"))
            return "";
        try {
            Uri uri = resolveContentUri(context, path, false);
            ContentResolver resolver = context.getContentResolver();
            String displayName = "";
            String mimeType = "";
            try (Cursor cursor = resolver.query(uri,
                    new String[] { OpenableColumns.DISPLAY_NAME }, null, null, null)) {
                if (cursor != null && cursor.moveToFirst() && !cursor.isNull(0)) {
                    String name = cursor.getString(0);
                    if (name != null)
                        displayName = name;
                }
            } catch (Exception ignored) {
            }
            try {
                String type = resolver.getType(uri);
                if (type != null)
                    mimeType = type;
            } catch (Exception ignored) {
            }
            if (displayName.isEmpty() && mimeType.isEmpty())
                return "";
            return displayName.replace('|', ' ') + "|" + mimeType.replace('|', ' ');
        } catch (Exception e) {
            Log.w(TAG, "Cannot query document info: " + path, e);
            return "";
        }
    }

    /** List immediate non-directory children of a SAF tree or subdirectory URI as "displayName|documentUri".
     *  Returns null when path is not a SAF directory URI (e.g. a single file inside a tree). */
    public static String[] listDirectoryChildren(Context context, String path) {
        if (context == null || path == null || !path.startsWith("content://"))
            return null;
        try {
            Uri uri = resolveContentUri(context, path, false);
            if (!DocumentsContract.isTreeUri(uri))
                return null;
            String targetDocId = DocumentsContract.isDocumentUri(context, uri)
                    ? DocumentsContract.getDocumentId(uri)
                    : DocumentsContract.getTreeDocumentId(uri);
            if (targetDocId == null || targetDocId.isEmpty())
                return null;
            ContentResolver resolver = context.getContentResolver();
            Uri targetDocUri = DocumentsContract.buildDocumentUriUsingTree(uri, targetDocId);
            boolean isDir = false;
            try (Cursor selfCursor = resolver.query(targetDocUri,
                    new String[] { DocumentsContract.Document.COLUMN_MIME_TYPE }, null, null, null)) {
                if (selfCursor != null && selfCursor.moveToFirst()) {
                    isDir = DocumentsContract.Document.MIME_TYPE_DIR.equals(selfCursor.getString(0));
                }
            }
            if (!isDir)
                return null;

            Uri childrenUri = DocumentsContract.buildChildDocumentsUriUsingTree(uri, targetDocId);
            String[] projection = new String[] {
                    DocumentsContract.Document.COLUMN_DOCUMENT_ID,
                    DocumentsContract.Document.COLUMN_DISPLAY_NAME,
                    DocumentsContract.Document.COLUMN_MIME_TYPE
            };
            java.util.ArrayList<String> out = new java.util.ArrayList<>();
            try (Cursor cursor = resolver.query(childrenUri, projection, null, null, null)) {
                if (cursor != null) {
                    while (cursor.moveToNext()) {
                        String docId = cursor.getString(0);
                        String displayName = cursor.getString(1);
                        String mime = cursor.getString(2);
                        if (docId == null || displayName == null || displayName.isEmpty()
                                || displayName.startsWith(".")) {
                            continue;
                        }
                        if (DocumentsContract.Document.MIME_TYPE_DIR.equals(mime))
                            continue;
                        Uri childUri = DocumentsContract.buildDocumentUriUsingTree(uri, docId);
                        if (childUri != null) {
                            out.add(displayName.replace('|', ' ') + "|" + childUri.toString());
                        }
                    }
                }
            }
            return out.toArray(new String[0]);
        } catch (Exception e) {
            Log.w(TAG, "Cannot list SAF directory: " + path, e);
            return new String[0];
        }
    }

    public static long space(Context context, String path) {
        try {
            if (relative(path) != null) return new StatFs(Environment.getExternalStorageDirectory().getAbsolutePath()).getAvailableBytes();
            if (path.startsWith("content://")) {
                Uri tree = resolveContentUri(context, path, false);
                if (!"com.android.externalstorage.documents".equals(tree.getAuthority())) return -1;
                String id = DocumentsContract.getTreeDocumentId(tree);
                int separator = id.indexOf(':');
                if (separator < 0) return -1;
                String volumeId = id.substring(0, separator);
                if ("primary".equalsIgnoreCase(volumeId))
                    return new StatFs(Environment.getExternalStorageDirectory().getAbsolutePath()).getAvailableBytes();
                // Match only an OS-reported mounted volume, never a path supplied by a provider.
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    StorageManager manager = (StorageManager) context.getSystemService(Context.STORAGE_SERVICE);
                    if (manager == null) return -1;
                    for (StorageVolume volume : manager.getStorageVolumes()) {
                        String uuid = volume.getUuid();
                        File root = volume.getDirectory();
                        if (uuid != null && uuid.equalsIgnoreCase(volumeId) && root != null &&
                                Environment.MEDIA_MOUNTED.equals(volume.getState()))
                            return new StatFs(root.getAbsolutePath()).getAvailableBytes();
                    }
                }
            } else {
                File f = new File(path);
                while (f != null && !f.exists()) f = f.getParentFile();
                if (f != null) return new StatFs(f.getAbsolutePath()).getAvailableBytes();
            }
        } catch (Exception e) { Log.w(TAG, "Available space unknown", e); }
        return -1; // Unknown is not an empty disk; actual writes still report ENOSPC.
    }
}
