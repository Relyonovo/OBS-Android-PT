/* SPDX-License-Identifier: GPL-2.0-or-later */
package com.obsproject.studio;

import android.content.ContentProvider;
import android.content.ContentValues;
import android.database.Cursor;
import android.hardware.HardwareBuffer;
import android.net.Uri;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;

/** 接收 FCL 通过 Binder 传来的 AHardwareBuffer（零拷贝帧）与 GPU fence。 */
public class FclCaptureProvider extends ContentProvider {
    @Override
    public boolean onCreate() {
        return true;
    }

    @Override
    public Bundle call(String method, String arg, Bundle extras) {
        if ("frame".equals(method) && extras != null) {
            extras.setClassLoader(getClass().getClassLoader());
            final Object obj = extras.getParcelable("buffer");
            final Object fobj = extras.getParcelable("fence");
            final ParcelFileDescriptor fence = (fobj instanceof ParcelFileDescriptor)
                    ? (ParcelFileDescriptor) fobj
                    : null;
            if (obj instanceof HardwareBuffer) {
                FclCaptureHost.submit((HardwareBuffer) obj, extras.getInt("width"),
                        extras.getInt("height"), fence);
            } else if (fence != null) {
                try {
                    fence.close();
                } catch (Throwable ignored) {
                }
            }
        }
        return null;
    }

    @Override
    public Cursor query(Uri uri, String[] projection, String selection, String[] selectionArgs,
            String sortOrder) {
        return null;
    }

    @Override
    public String getType(Uri uri) {
        return null;
    }

    @Override
    public Uri insert(Uri uri, ContentValues values) {
        return null;
    }

    @Override
    public int delete(Uri uri, String selection, String[] selectionArgs) {
        return 0;
    }

    @Override
    public int update(Uri uri, ContentValues values, String selection, String[] selectionArgs) {
        return 0;
    }
}
