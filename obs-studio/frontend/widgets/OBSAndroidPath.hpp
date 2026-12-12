/* SPDX-License-Identifier: GPL-2.0-or-later */
// 3-4（plan.md §五）：桌面平台那 6 处 "QDesktopServices::openUrl(本地路径)" 的 Android 替代。
// 实测依据（34l / emulator-5554 / 文件→显示录像，21:21:53）：Qt 会把本地路径换成
// content://com.obsproject.studio.qtprovider/... 再发 ACTION_VIEW，系统把它派给了
// com.android.packageinstaller/.InstallStart —— 装包器秒退，用户侧看到的是"点了没反应"。
// Android 上没有"桌面文件管理器"这个概念，所以改成：把绝对路径显示出来 + 复制进剪贴板。
#pragma once

#include <QString>
#include <QStringList>

class QWidget;

// 模态框显示 path（标题用 title），并把 path 写进剪贴板。
// 这个框会走 3-3 的遮挡逻辑（弹出时销毁预览面，关闭后自动重建），不需要额外处理。
void obsAndroidShowLocalPath(QWidget *parent, const QString &title, const QString &path);
void obsAndroidExportLog(QWidget *parent, const char *name);

bool obsAndroidExportProfile(const QString &tree, const QString &source, const QString &name,
			     const QStringList &files);
QString obsAndroidImportProfile(const QString &tree, const QString &destination, const QStringList &files);

// Scoped-storage destinations use a resolver-owned, seekable file descriptor.
void obsAndroidStorageInit();
QString obsAndroidStorageDefaultVideoDirectory();
bool obsAndroidStorageManaged(const QString &path);
bool obsAndroidStorageWritable(const QString &path);
QString obsAndroidStorageCreate(const QString &path, const QString &name);
void obsAndroidStorageRemove(const QString &path);
qint64 obsAndroidStorageSpace(const QString &path);
bool obsAndroidStorageDocumentInfo(const QString &uri, QString *displayName, QString *mimeType);
bool obsAndroidRecFormatSupported(const char *format);
