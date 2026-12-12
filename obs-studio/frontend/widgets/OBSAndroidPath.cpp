/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OBSAndroidPath.hpp"

#include "OBSAndroidDisplay.hpp" // obsAndroidDisplayLog：与 3-3/3-4 其余探针同一个 tag，一条 logcat 看全

#include <OBSApp.hpp>
#include <qt-wrappers.hpp> // OBSMessageBox

#include <QApplication>
#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QJniArray>
#include <QJniObject>
#include <QSaveFile>
#include <obs-android.h>
#include <utility/AndroidJniContext.hpp>

static constexpr auto storageClass = "com/obsproject/studio/ObsStorageHost";

static int openDocument(const char *path, const char *mode)
{
	auto context = obsAndroidContext();
	if (!context.isValid())
		return -1;
	auto uri = QJniObject::fromString(QString::fromUtf8(path));
	auto access = QJniObject::fromString(QString::fromUtf8(mode));
	return QJniObject::callStaticMethod<jint>(storageClass, "open",
		"(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;)I",
		context.object<jobject>(), uri.object<jstring>(), access.object<jstring>());
}

QString obsAndroidStorageDefaultVideoDirectory()
{
	return QJniObject::callStaticObjectMethod(storageClass, "defaultVideoDirectory",
						  "()Ljava/lang/String;").toString();
}

bool obsAndroidStorageManaged(const QString &path)
{
	auto p = QJniObject::fromString(path);
	return QJniObject::callStaticMethod<jboolean>(storageClass, "managed", "(Ljava/lang/String;)Z",
						    p.object<jstring>());
}

bool obsAndroidStorageWritable(const QString &path)
{
	auto context = obsAndroidContext();
	if (!context.isValid())
		return false;
	auto p = QJniObject::fromString(path);
	return QJniObject::callStaticMethod<jboolean>(storageClass, "writable",
		"(Landroid/content/Context;Ljava/lang/String;)Z", context.object<jobject>(), p.object<jstring>());
}

QString obsAndroidStorageCreate(const QString &path, const QString &name)
{
	auto context = obsAndroidContext();
	if (!context.isValid())
		return {};
	auto p = QJniObject::fromString(path);
	auto n = QJniObject::fromString(name);
	return QJniObject::callStaticObjectMethod(storageClass, "create",
		"(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
		context.object<jobject>(), p.object<jstring>(), n.object<jstring>()).toString();
}

static bool createReplayDocument(const char *directory, const char *name, char **uri)
{
	const auto path = QString::fromUtf8(directory);
	if (!obsAndroidStorageManaged(path))
		return true;

	auto context = obsAndroidContext();
	if (!context.isValid())
		return false;
	auto p = QJniObject::fromString(path);
	auto n = QJniObject::fromString(QString::fromUtf8(name));
	const auto result = QJniObject::callStaticObjectMethod(storageClass, "createReplay",
		"(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;)Ljava/lang/String;",
		context.object<jobject>(), p.object<jstring>(), n.object<jstring>()).toString();
	if (result.isEmpty())
		return false;
	*uri = bstrdup(result.toUtf8().constData());
	return true;
}

void obsAndroidStorageRemove(const QString &path)
{
	auto context = obsAndroidContext();
	if (!context.isValid())
		return;
	auto uri = QJniObject::fromString(path);
	QJniObject::callStaticMethod<jboolean>(storageClass, "remove", "(Landroid/content/Context;Ljava/lang/String;)Z",
					      context.object<jobject>(), uri.object<jstring>());
}

static bool finishReplayDocument(const char *uri, bool publish)
{
	auto context = obsAndroidContext();
	if (!context.isValid())
		return false;
	auto path = QJniObject::fromString(QString::fromUtf8(uri));
	return QJniObject::callStaticMethod<jboolean>(storageClass, "finishReplay",
		"(Landroid/content/Context;Ljava/lang/String;Z)Z",
		context.object<jobject>(), path.object<jstring>(), jboolean(publish));
}

static bool listDirectory(const char *uri, obs_android_storage_entry_cb cb, void *opaque)
{
	if (!uri || !*uri || strncmp(uri, "content://", 10) != 0)
		return false;
	auto context = obsAndroidContext();
	if (!context.isValid())
		return false;
	auto juri = QJniObject::fromString(QString::fromUtf8(uri));
	auto arrObj = QJniObject::callStaticObjectMethod(
		storageClass, "listDirectoryChildren",
		"(Landroid/content/Context;Ljava/lang/String;)[Ljava/lang/String;",
		context.object<jobject>(), juri.object<jstring>());
	if (!arrObj.isValid())
		return false;

	QJniEnvironment env;
	auto *arr = arrObj.object<jobjectArray>();
	if (!arr)
		return false;

	const jsize len = env->GetArrayLength(arr);
	for (jsize i = 0; i < len; ++i) {
		jobject elem = env->GetObjectArrayElement(arr, i);
		if (!elem)
			continue;
		const QString entry = QJniObject(elem).toString();
		env->DeleteLocalRef(elem);

		const int sep = entry.indexOf(QLatin1Char('|'));
		if (sep <= 0 || sep + 1 >= entry.size())
			continue;
		if (cb) {
			const QByteArray nameUtf8 = entry.left(sep).toUtf8();
			const QByteArray uriUtf8 = entry.mid(sep + 1).toUtf8();
			cb(nameUtf8.constData(), uriUtf8.constData(), opaque);
		}
	}
	return true;
}

bool obsAndroidStorageDocumentInfo(const QString &uri, QString *displayName, QString *mimeType)
{
	if (displayName)
		displayName->clear();
	if (mimeType)
		mimeType->clear();
	if (!uri.startsWith(QStringLiteral("content://")))
		return false;
	auto context = obsAndroidContext();
	if (!context.isValid())
		return false;
	auto juri = QJniObject::fromString(uri);
	const QString info = QJniObject::callStaticObjectMethod(
				     storageClass, "queryDocumentInfo",
				     "(Landroid/content/Context;Ljava/lang/String;)Ljava/lang/String;",
				     context.object<jobject>(), juri.object<jstring>())
				     .toString();
	const int sep = info.indexOf(QLatin1Char('|'));
	if (sep < 0)
		return false;
	if (displayName)
		*displayName = info.left(sep);
	if (mimeType)
		*mimeType = info.mid(sep + 1);
	return true;
}

void obsAndroidStorageInit()
{
	obs_android_set_storage_open(openDocument);
	obs_android_set_storage_list(listDirectory);
	obs_android_set_replay_storage(createReplayDocument, finishReplayDocument);
}

bool obsAndroidRecFormatSupported(const char *format)
{
	if (!format || !*format)
		return false;
	return strcmp(format, "hybrid_mp4") == 0 || strcmp(format, "hybrid_mov") == 0 ||
	       strcmp(format, "mkv") == 0 || strcmp(format, "mp4") == 0 ||
	       strcmp(format, "mov") == 0 || strcmp(format, "fragmented_mp4") == 0 ||
	       strcmp(format, "fragmented_mov") == 0 || strcmp(format, "flv") == 0 ||
	       strcmp(format, "mpegts") == 0;
}

qint64 obsAndroidStorageSpace(const QString &path)
{
	auto context = obsAndroidContext();
	if (!context.isValid())
		return -1;
	auto p = QJniObject::fromString(path);
	return QJniObject::callStaticMethod<jlong>(storageClass, "space",
		"(Landroid/content/Context;Ljava/lang/String;)J", context.object<jobject>(), p.object<jstring>());
}

void obsAndroidShowLocalPath(QWidget *parent, const QString &title, const QString &path)
{
	QClipboard *clipboard = QApplication::clipboard();
	clipboard->setText(path);

	// 回读自证：Android 上剪贴板写入可能被平台规则挡掉，所以"已复制"这句话只在回读一致时才说。
	const bool copied = (clipboard->text(QClipboard::Clipboard) == path);
	obsAndroidDisplayLog("3-4 openUrl 替代：%s → %s | 剪贴板回读=%s", title.toUtf8().constData(),
			     path.toUtf8().constData(), copied ? "一致" : "不一致");

	const QString body = copied ? QTStr("Android.PathDialog.CopiedText").arg(path)
				    : QTStr("Android.PathDialog.Text").arg(path);
	OBSMessageBox::information(parent, title, body);
}

void obsAndroidExportLog(QWidget *parent, const char *name)
{
	const QString title = QTStr("LogExport.Title");
	const auto showError = [parent, &title](const QString &message) {
		OBSMessageBox::warning(parent, title, QTStr("LogExport.Error").arg(message));
	};
	char logDir[512];
	if (!name || !*name || GetAppConfigPath(logDir, sizeof(logDir), "obs-studio/logs") <= 0) {
		showError(QTStr("LogExport.NoLogFile"));
		return;
	}

	const QString fileName = QString::fromUtf8(name);
	const QString sourcePath = QDir(QString::fromUtf8(logDir)).filePath(fileName);
	QFile source(sourcePath);
	if (!source.open(QIODevice::ReadOnly)) {
		showError(source.errorString());
		return;
	}

	const QUrl suggested = QUrl::fromLocalFile(QDir::home().filePath(fileName));
	const QUrl destination = QFileDialog::getSaveFileUrl(parent, title, suggested, QTStr("LogExport.Filter"));
	if (destination.isEmpty()) {
		return;
	}

	if (!destination.isLocalFile()) {
		source.close();
		const auto context = obsAndroidContext();
		if (!context.isValid()) {
			showError(QStringLiteral("Android context unavailable"));
			return;
		}
		const auto src = QJniObject::fromString(sourcePath);
		const auto dst = QJniObject::fromString(destination.toString(QUrl::FullyEncoded));
		const QJniObject result = QJniObject::callStaticObjectMethod(
			storageClass, "exportFileToUri",
			"(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;Z)Ljava/lang/String;",
			context.object<jobject>(), src.object<jstring>(), dst.object<jstring>(), jboolean(true));
		if (!result.isValid()) {
			showError(QStringLiteral("Android storage export unavailable"));
			return;
		}
		const QString err = result.toString();
		if (!err.isEmpty()) {
			showError(err);
			return;
		}
		OBSMessageBox::information(parent, title, QTStr("LogExport.Success"));
		return;
	}

	QSaveFile output(destination.toLocalFile());
	output.setDirectWriteFallback(true);
	if (!output.open(QIODevice::WriteOnly)) {
		showError(output.errorString());
		return;
	}

	const QByteArray utf8Bom = QByteArray::fromHex("efbbbf");
	if (source.peek(utf8Bom.size()) != utf8Bom && output.write(utf8Bom) != utf8Bom.size()) {
		showError(output.errorString());
		return;
	}
	while (true) {
		const QByteArray bytes = source.read(64 * 1024);
		if (bytes.isEmpty()) {
			break;
		}
		if (output.write(bytes) != bytes.size()) {
			showError(output.errorString());
			return;
		}
	}
	if (source.error() != QFileDevice::NoError) {
		showError(source.errorString());
		return;
	}
	if (!output.commit()) {
		showError(output.errorString());
		return;
	}
	OBSMessageBox::information(parent, title, QTStr("LogExport.Success"));
}

bool obsAndroidExportProfile(const QString &tree, const QString &source, const QString &name,
			     const QStringList &files)
{
	const auto context = obsAndroidContext();
	if (!context.isValid())
		return false;
	const auto uri = QJniObject::fromString(tree);
	const auto path = QJniObject::fromString(source);
	const auto directoryName = QJniObject::fromString(name);
	const QJniArray fileNames(files);
	return QJniObject::callStaticMethod<jboolean>(
		storageClass, "exportProfile",
		"(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;)Z",
		context.object<jobject>(), uri.object<jstring>(), path.object<jstring>(),
		directoryName.object<jstring>(), fileNames.object<jobjectArray>());
}

QString obsAndroidImportProfile(const QString &tree, const QString &destination, const QStringList &files)
{
	const auto context = obsAndroidContext();
	if (!context.isValid())
		return {};
	const auto uri = QJniObject::fromString(tree);
	const auto path = QJniObject::fromString(destination);
	const QJniArray fileNames(files);
	return QJniObject::callStaticObjectMethod(
		       storageClass, "importProfile",
		       "(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;)Ljava/lang/String;",
		       context.object<jobject>(), uri.object<jstring>(), path.object<jstring>(),
		       fileNames.object<jobjectArray>())
		.toString();
}
