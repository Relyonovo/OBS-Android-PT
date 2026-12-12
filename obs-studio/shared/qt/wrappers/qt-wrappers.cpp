/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>

    This program is free software: you can redistribute it and/or modify
    it under the terms of the GNU General Public License as published by
    the Free Software Foundation, either version 2 of the License, or
    (at your option) any later version.

    This program is distributed in the hope that it will be useful,
    but WITHOUT ANY WARRANTY; without even the implied warranty of
    MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
    GNU General Public License for more details.

    You should have received a copy of the GNU General Public License
    along with this program.  If not, see <http://www.gnu.org/licenses/>.
******************************************************************************/

#include "moc_qt-wrappers.cpp"

#include <util/threading.h>
#include <QWidget>
#include <QLayout>
#include <QComboBox>
#include <QMessageBox>
#include <QDataStream>
#include <QKeyEvent>
#include <QFileDialog>
#ifdef __ANDROID__
#include <QUrl>
#include <QCoreApplication>
#include <QGuiApplication>
#include <QJniObject>
#include <util/base.h>

static bool androidAppIsBackground()
{
	return qGuiApp && qGuiApp->applicationState() != Qt::ApplicationActive;
}

static void androidPostBackgroundAlert(const QString &title, const QString &text)
{
	const QJniObject ctx = QNativeInterface::QAndroidApplication::context();
	if (!ctx.isValid())
		return;
	const QJniObject jTitle = QJniObject::fromString(title);
	const QJniObject jText = QJniObject::fromString(text);
	QJniObject::callStaticMethod<void>(
		"com/obsproject/studio/ObsForegroundService", "postBackgroundAlert",
		"(Landroid/content/Context;Ljava/lang/String;Ljava/lang/String;)V",
		ctx.object<jobject>(), jTitle.object<jstring>(), jText.object<jstring>());
}
#endif
#include <QStandardItemModel>
#include <QLabel>
#include <QPushButton>
#include <QToolBar>

static inline void OBSErrorBoxva(QWidget *parent, const char *msg, va_list args)
{
	char full_message[8192];
	vsnprintf(full_message, sizeof(full_message), msg, args);

#ifdef __ANDROID__
	if (androidAppIsBackground()) {
		blog(LOG_ERROR, "[Android-BG-Dialog] Error: %s", full_message);
		androidPostBackgroundAlert(QStringLiteral("OBS Studio"), QString::fromUtf8(full_message));
		return;
	}
#endif
	QMessageBox::critical(parent, "Error", full_message);
}

void OBSErrorBox(QWidget *parent, const char *msg, ...)
{
	va_list args;
	va_start(args, msg);
	OBSErrorBoxva(parent, msg, args);
	va_end(args);
}

QMessageBox::StandardButton OBSMessageBox::question(QWidget *parent, const QString &title, const QString &text,
						    QMessageBox::StandardButtons buttons,
						    QMessageBox::StandardButton defaultButton)
{
#ifdef __ANDROID__
	if (androidAppIsBackground()) {
		QMessageBox::StandardButton fallback = defaultButton;
		if (fallback == QMessageBox::NoButton) {
			if (buttons & QMessageBox::Cancel)
				fallback = QMessageBox::Cancel;
			else if (buttons & QMessageBox::No)
				fallback = QMessageBox::No;
			else if (buttons & QMessageBox::Abort)
				fallback = QMessageBox::Abort;
			else if (buttons & QMessageBox::Close)
				fallback = QMessageBox::Close;
			else if (buttons & QMessageBox::Ignore)
				fallback = QMessageBox::Ignore;
		}
		blog(LOG_WARNING, "[Android-BG-Dialog] Skipped question '%s' (returning 0x%x): %s",
		     title.toUtf8().constData(), (unsigned)fallback, text.toUtf8().constData());
		return fallback;
	}
#endif
	QMessageBox mb(QMessageBox::Question, title, text, QMessageBox::NoButton, parent);
	mb.setDefaultButton(defaultButton);

	if (buttons & QMessageBox::Ok) {
		QPushButton *button = mb.addButton(QMessageBox::Ok);
		button->setText(tr("OK"));
	}
#define add_button(x)                                               \
	if (buttons & QMessageBox::x) {                             \
		QPushButton *button = mb.addButton(QMessageBox::x); \
		button->setText(tr(#x));                            \
	}
	add_button(Open);
	add_button(Save);
	add_button(Cancel);
	add_button(Close);
	add_button(Discard);
	add_button(Apply);
	add_button(Reset);
	add_button(Yes);
	add_button(No);
	add_button(Abort);
	add_button(Retry);
	add_button(Ignore);
#undef add_button
	return (QMessageBox::StandardButton)mb.exec();
}

void OBSMessageBox::information(QWidget *parent, const QString &title, const QString &text)
{
#ifdef __ANDROID__
	if (androidAppIsBackground()) {
		blog(LOG_INFO, "[Android-BG-Dialog] %s: %s", title.toUtf8().constData(), text.toUtf8().constData());
		androidPostBackgroundAlert(title, text);
		return;
	}
#endif
	QMessageBox mb(QMessageBox::Information, title, text, QMessageBox::NoButton, parent);
	mb.addButton(tr("OK"), QMessageBox::AcceptRole);
	mb.exec();
}

void OBSMessageBox::warning(QWidget *parent, const QString &title, const QString &text, bool enableRichText)
{
#ifdef __ANDROID__
	if (androidAppIsBackground()) {
		blog(LOG_WARNING, "[Android-BG-Dialog] %s: %s", title.toUtf8().constData(),
		     text.toUtf8().constData());
		androidPostBackgroundAlert(title, text);
		return;
	}
#endif
	QMessageBox mb(QMessageBox::Warning, title, text, QMessageBox::NoButton, parent);
	if (enableRichText) {
		mb.setTextFormat(Qt::RichText);
		mb.setOption(QMessageBox::Option::DontUseNativeDialog, true);
	}
	mb.addButton(tr("OK"), QMessageBox::AcceptRole);
	mb.exec();
}

void OBSMessageBox::critical(QWidget *parent, const QString &title, const QString &text)
{
#ifdef __ANDROID__
	if (androidAppIsBackground()) {
		blog(LOG_ERROR, "[Android-BG-Dialog] %s: %s", title.toUtf8().constData(), text.toUtf8().constData());
		androidPostBackgroundAlert(title, text);
		return;
	}
#endif
	QMessageBox mb(QMessageBox::Critical, title, text, QMessageBox::NoButton, parent);
	mb.addButton(tr("OK"), QMessageBox::AcceptRole);
	mb.exec();
}

#ifdef __ANDROID__
void OBSMessageBox::showHelp(QWidget *parent, const QString &title, const QString &text)
{
	auto *box = new QMessageBox(QMessageBox::Information, title, text, QMessageBox::NoButton, parent);
	box->setOption(QMessageBox::Option::DontUseNativeDialog);
	box->setAttribute(Qt::WA_DeleteOnClose);
	box->addButton(tr("OK"), QMessageBox::AcceptRole);
	box->open();
}
#endif

void SetLabelHelp(QLabel *label, const QString &title, const QString &description, bool darkTheme)
{
	const char *icon = darkTheme ? ":/res/images/help_light.svg" : ":/res/images/help.svg";
	QString image = QStringLiteral("<img src='%1' style='vertical-align: bottom;' />").arg(QString::fromLatin1(icon));
#ifdef __ANDROID__
	const QString link = QStringLiteral("obs-help");
	image = QStringLiteral("<a href='%1'>%2</a>").arg(link, image);
	label->setOpenExternalLinks(false);
	label->setTextInteractionFlags(Qt::LinksAccessibleByMouse | Qt::LinksAccessibleByKeyboard);
	label->setAccessibleName(title);
	if (!label->property("obsHelpConnected").toBool()) {
		QObject::connect(label, &QLabel::linkActivated, label, [label, link](const QString &href) {
			if (href == link && !label->toolTip().isEmpty())
				OBSMessageBox::showHelp(label->window(), label->accessibleName(), label->toolTip());
		});
		label->setProperty("obsHelpConnected", true);
	}
#endif
	label->setText(QStringLiteral("<html>%1 %2</html>").arg(title.toHtmlEscaped(), image));
	label->setToolTip(description);
}

uint32_t TranslateQtKeyboardEventModifiers(Qt::KeyboardModifiers mods)
{
	int obsModifiers = INTERACT_NONE;

	if (mods.testFlag(Qt::ShiftModifier)) {
		obsModifiers |= INTERACT_SHIFT_KEY;
	}
	if (mods.testFlag(Qt::AltModifier)) {
		obsModifiers |= INTERACT_ALT_KEY;
	}
#ifdef __APPLE__
	// Mac: Meta = Control, Control = Command
	if (mods.testFlag(Qt::ControlModifier)) {
		obsModifiers |= INTERACT_COMMAND_KEY;
	}
	if (mods.testFlag(Qt::MetaModifier)) {
		obsModifiers |= INTERACT_CONTROL_KEY;
	}
#else
	// Handle windows key? Can a browser even trap that key?
	if (mods.testFlag(Qt::ControlModifier)) {
		obsModifiers |= INTERACT_CONTROL_KEY;
	}
	if (mods.testFlag(Qt::MetaModifier)) {
		obsModifiers |= INTERACT_COMMAND_KEY;
	}

#endif

	return obsModifiers;
}

QDataStream &operator<<(QDataStream &out, const std::vector<std::shared_ptr<OBSSignal>> &)
{
	return out;
}

QDataStream &operator>>(QDataStream &in, std::vector<std::shared_ptr<OBSSignal>> &)
{
	return in;
}

QDataStream &operator<<(QDataStream &out, const OBSScene &scene)
{
	return out << QString(obs_source_get_uuid(obs_scene_get_source(scene)));
}

QDataStream &operator>>(QDataStream &in, OBSScene &scene)
{
	QString uuid;

	in >> uuid;

	OBSSourceAutoRelease source = obs_get_source_by_uuid(QT_TO_UTF8(uuid));
	scene = obs_scene_from_source(source);

	return in;
}

QDataStream &operator<<(QDataStream &out, const OBSSource &source)
{
	return out << QString(obs_source_get_uuid(source));
}

QDataStream &operator>>(QDataStream &in, OBSSource &source)
{
	QString uuid;

	in >> uuid;

	OBSSourceAutoRelease source_ = obs_get_source_by_uuid(QT_TO_UTF8(uuid));
	source = source_;

	return in;
}

void DeleteLayout(QLayout *layout)
{
	if (!layout) {
		return;
	}

	for (;;) {
		QLayoutItem *item = layout->takeAt(0);
		if (!item) {
			break;
		}

		QLayout *subLayout = item->layout();
		if (subLayout) {
			DeleteLayout(subLayout);
		} else {
			delete item->widget();
			delete item;
		}
	}

	delete layout;
}

class QuickThread : public QThread {
public:
	explicit inline QuickThread(std::function<void()> func_) : func(func_) {}

private:
	virtual void run() override { func(); }

	std::function<void()> func;
};

QThread *CreateQThread(std::function<void()> func)
{
	return new QuickThread(func);
}

volatile long insideEventLoop = 0;

void ExecuteFuncSafeBlock(std::function<void()> func)
{
	QEventLoop eventLoop;

	auto wait = [&]() {
		func();
		QMetaObject::invokeMethod(&eventLoop, &QEventLoop::quit, Qt::QueuedConnection);
	};

	os_atomic_inc_long(&insideEventLoop);
	QScopedPointer<QThread> thread(CreateQThread(wait));
	thread->start();
	eventLoop.exec();
	thread->wait();
	os_atomic_dec_long(&insideEventLoop);
}

void ExecuteFuncSafeBlockMsgBox(std::function<void()> func, const QString &title, const QString &text)
{
	QMessageBox dlg;
	dlg.setWindowFlags(dlg.windowFlags() & ~Qt::WindowCloseButtonHint);
	dlg.setWindowTitle(title);
	dlg.setText(text);
	dlg.setStandardButtons(QMessageBox::StandardButtons());

	auto wait = [&]() {
		func();
		QMetaObject::invokeMethod(&dlg, &QMessageBox::accept, Qt::QueuedConnection);
	};

	os_atomic_inc_long(&insideEventLoop);
	QScopedPointer<QThread> thread(CreateQThread(wait));
	thread->start();
	dlg.exec();
	thread->wait();
	os_atomic_dec_long(&insideEventLoop);
}

static bool enable_message_boxes = false;

void EnableThreadedMessageBoxes(bool enable)
{
	enable_message_boxes = enable;
}

void ExecThreadedWithoutBlocking(std::function<void()> func, const QString &title, const QString &text)
{
	if (!enable_message_boxes) {
		ExecuteFuncSafeBlock(func);
	} else {
		ExecuteFuncSafeBlockMsgBox(func, title, text);
	}
}

bool LineEditCanceled(QEvent *event)
{
	if (event->type() == QEvent::KeyPress) {
		QKeyEvent *keyEvent = reinterpret_cast<QKeyEvent *>(event);
		return keyEvent->key() == Qt::Key_Escape;
	}

	return false;
}

bool LineEditChanged(QEvent *event)
{
	if (event->type() == QEvent::KeyPress) {
		QKeyEvent *keyEvent = reinterpret_cast<QKeyEvent *>(event);

		switch (keyEvent->key()) {
		case Qt::Key_Tab:
		case Qt::Key_Backtab:
		case Qt::Key_Enter:
		case Qt::Key_Return:
			return true;
		}
	} else if (event->type() == QEvent::FocusOut) {
		return true;
	}

	return false;
}

void SetComboItemEnabled(QComboBox *c, int idx, bool enabled)
{
	QStandardItemModel *model = dynamic_cast<QStandardItemModel *>(c->model());
	QStandardItem *item = model->item(idx);
	item->setFlags(enabled ? Qt::ItemIsSelectable | Qt::ItemIsEnabled : Qt::NoItemFlags);
}

void setClasses(QWidget *widget, const QString &newClasses)
{
	if (widget->property("class").toString() != newClasses) {
		widget->setProperty("class", newClasses);

		/* force style sheet recalculation */
		QString qss = widget->styleSheet();
		widget->setStyleSheet("/* */");
		widget->setStyleSheet(qss);
	}
}

#ifdef __ANDROID__
static QUrl androidStartUrl(const QString &path)
{
	if (path.isEmpty())
		return {};
	if (path.startsWith(QLatin1String("content://")) || path.startsWith(QLatin1String("file://")))
		return QUrl(path);
	return QUrl::fromLocalFile(path);
}

static QString androidUrlToPath(const QUrl &url)
{
	if (url.isEmpty())
		return {};
	if (url.isLocalFile())
		return url.toLocalFile();
	/* Preserve exact percent-encoding for Android content:// URIs so
	 * ContentResolver URI permission checks match the granted Uri. */
	return url.toString(QUrl::FullyEncoded);
}
#endif

QString SelectDirectory(QWidget *parent, QString title, QString path)
{
#ifdef __ANDROID__
	const QUrl dir = QFileDialog::getExistingDirectoryUrl(
		parent, title, androidStartUrl(path), QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);
	return androidUrlToPath(dir);
#else
	QString dir = QFileDialog::getExistingDirectory(parent, title, path,
							QFileDialog::ShowDirsOnly | QFileDialog::DontResolveSymlinks);

	return dir;
#endif
}

QString SaveFile(QWidget *parent, QString title, QString path, QString extensions)
{
#ifdef __ANDROID__
	const QUrl file = QFileDialog::getSaveFileUrl(parent, title, androidStartUrl(path), extensions);
	return androidUrlToPath(file);
#else
	QString file = QFileDialog::getSaveFileName(parent, title, path, extensions);

	return file;
#endif
}

QString OpenFile(QWidget *parent, QString title, QString path, QString extensions)
{
#ifdef __ANDROID__
	const QUrl file = QFileDialog::getOpenFileUrl(parent, title, androidStartUrl(path), extensions);
	return androidUrlToPath(file);
#else
	QString file = QFileDialog::getOpenFileName(parent, title, path, extensions);

	return file;
#endif
}

QStringList OpenFiles(QWidget *parent, QString title, QString path, QString extensions)
{
#ifdef __ANDROID__
	const QList<QUrl> urls = QFileDialog::getOpenFileUrls(parent, title, androidStartUrl(path), extensions);
	QStringList files;
	files.reserve(urls.size());
	for (const QUrl &url : urls) {
		const QString p = androidUrlToPath(url);
		if (!p.isEmpty())
			files.append(p);
	}
	return files;
#else
	QStringList files = QFileDialog::getOpenFileNames(parent, title, path, extensions);

	return files;
#endif
}

static void SetLabelText(QLabel *label, const QString &newText)
{
	if (label->text() != newText) {
		label->setText(newText);
	}
}

void TruncateLabel(QLabel *label, QString newText, int length)
{
	if (newText.length() < length) {
		label->setToolTip(QString());
		SetLabelText(label, newText);
		return;
	}

	label->setToolTip(newText);
	newText.truncate(length);
	newText += "...";

	SetLabelText(label, newText);
}

void RefreshToolBarStyling(QToolBar *toolBar)
{
	for (QAction *action : toolBar->actions()) {
		QWidget *widget = toolBar->widgetForAction(action);

		if (!widget) {
			continue;
		}

		widget->style()->unpolish(widget);
		widget->style()->polish(widget);
	}
}
