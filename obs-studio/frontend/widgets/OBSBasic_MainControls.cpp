/******************************************************************************
    Copyright (C) 2023 by Lain Bailey <lain@obsproject.com>
                          Zachary Lund <admin@computerquip.com>
                          Philippe Groarke <philippe.groarke@gmail.com>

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

#include "OBSBasic.hpp"
#include "OBSBasicStats.hpp"

#ifndef __ANDROID__
#include <dialogs/LogUploadDialog.hpp>
#include <nlohmann/json.hpp>
#include <utility/RemoteTextThread.hpp>
#include <sstream>
#endif
#include <dialogs/OBSAbout.hpp>
#include <dialogs/OBSBasicAdvAudio.hpp>
#include <dialogs/OBSBasicFilters.hpp>
#include <dialogs/OBSBasicInteraction.hpp>
#include <dialogs/OBSBasicProperties.hpp>
#include <dialogs/OBSBasicTransform.hpp>
#ifdef ENABLE_IDIAN_PLAYGROUND
#include <dialogs/OBSIdianPlayground.hpp>
#endif
#include <dialogs/OBSLogViewer.hpp>
#ifdef __APPLE__
#include <dialogs/OBSPermissions.hpp>
#endif
#include <dialogs/OBSRemux.hpp>
#include <settings/OBSBasicSettings.hpp>
#ifdef _WIN32
#include <utility/AutoUpdateThread.hpp>
#endif
#if defined(_WIN32) || defined(WHATSNEW_ENABLED)
#include <utility/WhatsNewInfoThread.hpp>
#endif
#include <wizards/AutoConfig.hpp>

#include <qt-wrappers.hpp>

#ifdef __ANDROID__
#include "OBSAndroidPath.hpp" // 3-4：openUrl(本地路径) 的 Android 替代
#include <QScrollArea>
#endif

#include <QDesktopServices>
#include <QScopedValueRollback>

extern bool restart;
extern bool restart_safe;
extern volatile long insideEventLoop;
extern bool safe_mode;

struct QCef;
struct QCefCookieManager;

extern QCef *cef;
extern QCefCookieManager *panel_cookies;

using namespace std;
#ifndef __ANDROID__
using LogUploadDialog = OBS::LogUploadDialog;
using LogUploadType = OBS::LogFileType;
#endif

template<typename Dialog>
static void ReplaceSourceDialog(OBSBasic *owner, QPointer<Dialog> &dialog, bool &replacing, OBSSource source)
{
	if (replacing || owner->isClosing())
		return;
	const QScopedValueRollback guard(replacing, true);

	// Closing can ask about unsaved changes and enter a nested Qt event loop.
	// WA_DeleteOnClose retires the old dialog after its pending events.
	if ((dialog && !dialog->close()) || owner->isClosing())
		return;
	dialog = new Dialog(owner, source);
	dialog->setAttribute(Qt::WA_DeleteOnClose, true);
	dialog->Init();
}

void OBSBasic::CreateInteractionWindow(obs_source_t *source)
{
	ReplaceSourceDialog(this, interaction, replacingSourceDialog, source);
}

void OBSBasic::CreatePropertiesWindow(obs_source_t *source)
{
	ReplaceSourceDialog(this, properties, replacingSourceDialog, source);
}

void OBSBasic::CreateFiltersWindow(obs_source_t *source)
{
	ReplaceSourceDialog(this, filters, replacingSourceDialog, source);
}

void OBSBasic::updateCheckFinished()
{
	if (ui->actionCheckForUpdates)
		ui->actionCheckForUpdates->setEnabled(true);
	if (ui->actionRepair)
		ui->actionRepair->setEnabled(true);
}

void OBSBasic::ResetUI()
{
	bool studioPortraitLayout = config_get_bool(App()->GetUserConfig(), "BasicWindow", "StudioPortraitLayout");

#ifdef __ANDROID__
	auto *options = programOptions ? qobject_cast<QBoxLayout *>(programOptions->layout()) : nullptr;
	if (options && (androidStudioOptionsScroll || ui->previewLayout->indexOf(programOptions) >= 0)) {
		const bool phone = !androidRegularDockLayout.isEmpty();
		studioPortraitLayout |= phone;
		const bool stacked = studioPortraitLayout;
		options->setDirection(stacked ? QBoxLayout::LeftToRight : QBoxLayout::TopToBottom);
		if (stacked)
			options->setContentsMargins(4, 2, 4, 2);
		else
			options->setContentsMargins(-1, -1, -1, -1);
		if (tBar)
			tBar->setMinimumWidth(stacked ? 120 : 0);
		options->invalidate();
		options->activate();
		if (stacked) {
			auto *scroll = static_cast<QScrollArea *>(androidStudioOptionsScroll.data());
			if (!scroll) {
				scroll = new QScrollArea(this);
				scroll->setFrameShape(QFrame::NoFrame);
				scroll->setWidgetResizable(true);
				scroll->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
				androidStudioOptionsScroll = scroll;
				// The scrollbar handles horizontal scrolling so buttons and
				// the T-bar can receive their own touch gestures.
				delete ui->previewLayout->replaceWidget(programOptions, scroll);
				ui->previewLayout->setAlignment(scroll, {});
				scroll->setWidget(programOptions);
			}
			scroll->setFixedHeight(programOptions->minimumSizeHint().height() +
					       (phone ? scroll->style()->pixelMetric(QStyle::PM_ScrollBarExtent) : 8));
		} else if (auto *scroll = static_cast<QScrollArea *>(androidStudioOptionsScroll.data())) {
			androidStudioOptionsScroll.clear();
			// Qt's QScrollArea::takeWidget() nulls d->widget before setParent(nullptr);
			// if a child holds focus, hide_helper() triggers focusNextPrevChild() ->
			// ensureWidgetVisible() and dereferences the null d->widget. Clear focus first.
			if (QWidget *focused = QApplication::focusWidget(); focused && scroll->isAncestorOf(focused))
				focused->clearFocus();
			scroll->takeWidget();
			delete ui->previewLayout->replaceWidget(scroll, programOptions);
			ui->previewLayout->setAlignment(programOptions, Qt::AlignCenter);
			programOptions->show();
			scroll->hide();
			scroll->deleteLater();
		}
	}
#endif
	if (studioPortraitLayout) {
		ui->previewLayout->setDirection(QBoxLayout::BottomToTop);
	} else {
		ui->previewLayout->setDirection(QBoxLayout::LeftToRight);
	}

	UpdatePreviewProgramIndicators();
}

void OBSBasic::CloseDialogs()
{
	QList<QPointer<QDialog>> childDialogs;
	for (QDialog *dialog : findChildren<QDialog *>())
		childDialogs.emplaceBack(dialog);
	for (const auto &dialog : childDialogs)
		if (dialog)
			dialog->close();

	if (!stats.isNull()) {
		stats->close(); //call close to save Stats geometry
	}
	if (!remux.isNull()) {
		remux->close();
	}
}

void OBSBasic::EnumDialogs()
{
	visDialogs.clear();
	modalDialogs.clear();
	visMsgBoxes.clear();

	/* fill list of Visible dialogs and Modal dialogs */
	QList<QDialog *> dialogs = findChildren<QDialog *>();
	for (QDialog *dialog : dialogs) {
		if (dialog->isVisible()) {
			visDialogs.append(dialog);
		}
		if (dialog->isModal()) {
			modalDialogs.append(dialog);
		}
	}

	/* fill list of Visible message boxes */
	QList<QMessageBox *> msgBoxes = findChildren<QMessageBox *>();
	for (QMessageBox *msgbox : msgBoxes) {
		if (msgbox->isVisible()) {
			visMsgBoxes.append(msgbox);
		}
	}
}

void OBSBasic::on_actionRemux_triggered()
{
	if (!remux.isNull()) {
		remux->show();
		remux->raise();
		return;
	}

	const char *mode = config_get_string(activeConfiguration, "Output", "Mode");
	const char *path = strcmp(mode, "Advanced") ? config_get_string(activeConfiguration, "SimpleOutput", "FilePath")
						    : config_get_string(activeConfiguration, "AdvOut", "RecFilePath");

	OBSRemux *remuxDlg;
	remuxDlg = new OBSRemux(path, this);
	remuxDlg->show();
	remux = remuxDlg;
}

void OBSBasic::on_action_Settings_triggered()
{
	static bool settings_already_executing = false;

	/* Do not load settings window if inside of a temporary event loop
	 * because we could be inside of an Auth::LoadUI call.  Keep trying
	 * once per second until we've exit any known sub-loops. */
	if (os_atomic_load_long(&insideEventLoop) != 0) {
		QTimer::singleShot(1000, this, &OBSBasic::on_action_Settings_triggered);
		return;
	}

	if (settings_already_executing) {
		return;
	}

	settings_already_executing = true;

	{
		OBSBasicSettings settings(this);
		settings.exec();
	}

	settings_already_executing = false;

	if (restart) {
		QMessageBox::StandardButton button =
			OBSMessageBox::question(this, QTStr("Restart"), QTStr("NeedsRestart"));

		if (button == QMessageBox::Yes) {
			close();
		} else {
			restart = false;
		}
	}
}

void OBSBasic::on_actionShowMacPermissions_triggered()
{
#ifdef __APPLE__
	OBSPermissions check(this, CheckPermission(kScreenCapture), CheckPermission(kVideoDeviceAccess),
			     CheckPermission(kAudioDeviceAccess), CheckPermission(kInputMonitoring));
	check.exec();
#endif
}

void OBSBasic::on_actionAdvAudioProperties_triggered()
{
	if (advAudioWindow != nullptr) {
		advAudioWindow->raise();
		return;
	}

	bool iconsVisible = config_get_bool(App()->GetUserConfig(), "BasicWindow", "ShowSourceIcons");

	advAudioWindow = new OBSBasicAdvAudio(this);
	advAudioWindow->show();
	advAudioWindow->setAttribute(Qt::WA_DeleteOnClose, true);
	advAudioWindow->SetIconsVisible(iconsVisible);
}

#ifndef __ANDROID__
static BPtr<char> ReadLogFile(const char *subdir, const char *log)
{
	char logDir[512];
	if (GetAppConfigPath(logDir, sizeof(logDir), subdir) <= 0) {
		return nullptr;
	}

	string path = logDir;
	path += "/";
	path += log;

	BPtr<char> file = os_quick_read_utf8_file(path.c_str());
	if (!file) {
		blog(LOG_WARNING, "Failed to read log file %s", path.c_str());
	}

	return file;
}

void OBSBasic::UploadLog(const char *subdir, const char *file, const LogUploadType uploadType)
{
	BPtr<char> fileString{ReadLogFile(subdir, file)};

	if (!fileString || !*fileString) {
		OBSApp *app = App();
		emit app->logUploadFailed(uploadType, QTStr("LogUploadDialog.Errors.NoLogFile"));
		return;
	}

	ui->menuLogFiles->setEnabled(false);

	stringstream ss;
	ss << "OBS " << App()->GetVersionString(false) << " log file uploaded at " << CurrentDateTimeString()
	   << ((uploadType == OBS::LogFileType::CurrentAppLog) ? " (Active Log)" : " (Complete Log)") << "\n\n"
	   << fileString;

	if (logUploadThread) {
		logUploadThread->wait();
	}

	RemoteTextThread *thread = new RemoteTextThread("https://obsproject.com/logs/upload", "text/plain", ss.str());

	logUploadThread.reset(thread);

	connect(thread, &RemoteTextThread::Result, this,
		[this, uploadType](const std::string &text, const std::string &error) {
			logUploadFinished(text, error, uploadType);
		});

	logUploadThread->start();
}

void OBSBasic::on_actionShowLogs_triggered()
{
	char logDir[512];
	if (GetAppConfigPath(logDir, sizeof(logDir), "obs-studio/logs") <= 0) {
		return;
	}

	QDesktopServices::openUrl(QUrl::fromLocalFile(QT_UTF8(logDir)));
}

void OBSBasic::on_actionUploadCurrentLog_triggered()
{
	ui->menuLogFiles->setEnabled(false);

	LogUploadDialog uploadDialog{this, LogUploadType::CurrentAppLog};

	uploadDialog.exec();

	ui->menuLogFiles->setEnabled(true);
}

void OBSBasic::on_actionUploadLastLog_triggered()
{
	ui->menuLogFiles->setEnabled(false);

	LogUploadDialog uploadDialog{this, LogUploadType::LastAppLog};

	uploadDialog.exec();

	ui->menuLogFiles->setEnabled(true);
}
#endif

void OBSBasic::on_actionViewCurrentLog_triggered()
{
	if (!logView) {
		logView = new OBSLogViewer();
	}

	logView->show();
	logView->setWindowState((logView->windowState() & ~Qt::WindowMinimized) | Qt::WindowActive);
	logView->activateWindow();
	logView->raise();
}

void OBSBasic::on_actionShowCrashLogs_triggered()
{
	App()->openCrashLogDirectory();
}

#ifndef __ANDROID__
void OBSBasic::on_actionUploadLastCrashLog_triggered()
{
	ui->menuCrashLogs->setEnabled(false);

	LogUploadDialog uploadDialog{this, LogUploadType::CrashLog};

	uploadDialog.exec();

	ui->menuCrashLogs->setEnabled(true);
}
#endif

void OBSBasic::on_actionCheckForUpdates_triggered()
{
	CheckForUpdates(true);
}

void OBSBasic::on_actionRepair_triggered()
{
#if defined(_WIN32)
	ui->actionCheckForUpdates->setEnabled(false);
	ui->actionRepair->setEnabled(false);

	if (updateCheckThread && updateCheckThread->isRunning()) {
		return;
	}

	updateCheckThread.reset(new AutoUpdateThread(false, true));
	updateCheckThread->start();
#endif
}

void OBSBasic::on_actionRestartSafe_triggered()
{
	QMessageBox::StandardButton button = OBSMessageBox::question(
		this, QTStr("Restart"), safe_mode ? QTStr("SafeMode.RestartNormal") : QTStr("SafeMode.Restart"));

	if (button == QMessageBox::Yes) {
		restart = safe_mode;
		restart_safe = !safe_mode;
		close();
	}
}

#ifndef __ANDROID__
void OBSBasic::logUploadFinished(const std::string &text, const std::string &error, LogUploadType uploadType)
{
	OBSApp *app = App();

	if (text.empty()) {
		emit app->logUploadFailed(uploadType, QString::fromStdString(error));
	} else {
		nlohmann::json parsed = nlohmann::json::parse(text);
		std::string logURL = parsed["url"];

		emit app->logUploadFinished(uploadType, QString::fromStdString(logURL));
	}
}
#endif

void OBSBasic::on_actionHelpPortal_triggered()
{
	QUrl url = QUrl("https://obsproject.com/help", QUrl::TolerantMode);
	QDesktopServices::openUrl(url);
}

void OBSBasic::on_actionWebsite_triggered()
{
	QUrl url = QUrl("https://obsproject.com", QUrl::TolerantMode);
	QDesktopServices::openUrl(url);
}

void OBSBasic::on_actionDiscord_triggered()
{
	QUrl url = QUrl("https://obsproject.com/discord", QUrl::TolerantMode);
	QDesktopServices::openUrl(url);
}

void OBSBasic::on_actionShowWhatsNew_triggered()
{
#ifdef WHATSNEW_ENABLED
	if (introCheckThread && introCheckThread->isRunning()) {
		return;
	}
	if (!cef) {
		return;
	}

	config_set_int(App()->GetAppConfig(), "General", "InfoIncrement", -1);

	WhatsNewInfoThread *wnit = new WhatsNewInfoThread();
	connect(wnit, &WhatsNewInfoThread::Result, this, &OBSBasic::ReceivedIntroJson, Qt::QueuedConnection);

	introCheckThread.reset(wnit);
	introCheckThread->start();
#endif
}

void OBSBasic::on_actionReleaseNotes_triggered()
{
	QString addr("https://github.com/obsproject/obs-studio/releases");
	QUrl url(QString("%1/%2").arg(addr, obs_get_version_string()), QUrl::TolerantMode);
	QDesktopServices::openUrl(url);
}

void OBSBasic::on_actionShowSettingsFolder_triggered()
{
	const std::string userConfigPath = App()->userConfigLocation.u8string() + "/obs-studio";
	const QString userConfigLocation = QString::fromStdString(userConfigPath);

#ifdef __ANDROID__
	obsAndroidShowLocalPath(this, QTStr("Android.OpenSettingsFolder"), userConfigLocation);
#else
	QDesktopServices::openUrl(QUrl::fromLocalFile(userConfigLocation));
#endif
}

void OBSBasic::on_actionShowProfileFolder_triggered()
{
	try {
		const OBSProfile &currentProfile = GetCurrentProfile();
		QString currentProfileLocation = QString::fromStdString(currentProfile.path.u8string());

#ifdef __ANDROID__
		obsAndroidShowLocalPath(this, QTStr("Android.OpenProfileFolder"), currentProfileLocation);
#else
		QDesktopServices::openUrl(QUrl::fromLocalFile(currentProfileLocation));
#endif
	} catch (const std::invalid_argument &error) {
		blog(LOG_ERROR, "%s", error.what());
	}
}

void OBSBasic::on_actionAlwaysOnTop_triggered()
{
#ifndef _WIN32
	/* Make sure all dialogs are safely and successfully closed before
	 * switching the always on top mode due to the fact that windows all
	 * have to be recreated, so queue the actual toggle to happen after
	 * all events related to closing the dialogs have finished */
	CloseDialogs();
#endif

	QMetaObject::invokeMethod(this, &OBSBasic::ToggleAlwaysOnTop, Qt::QueuedConnection);
}

void OBSBasic::ToggleAlwaysOnTop()
{
	bool isAlwaysOnTop = IsAlwaysOnTop(this);

	ui->actionAlwaysOnTop->setChecked(!isAlwaysOnTop);
	SetAlwaysOnTop(this, !isAlwaysOnTop);

	show();
}

void OBSBasic::CreateEditTransformWindow(obs_sceneitem_t *item)
{
	if (transformWindow) {
		transformWindow->close();
	}
	transformWindow = new OBSBasicTransform(item, this);
	connect(ui->scenes, &QListWidget::currentItemChanged, transformWindow, &OBSBasicTransform::onSceneChanged);
	transformWindow->show();
	transformWindow->setAttribute(Qt::WA_DeleteOnClose, true);
}

void OBSBasic::on_actionFullscreenInterface_triggered()
{
	if (!isFullScreen()) {
		showFullScreen();
	} else {
		showNormal();
	}
}

void OBSBasic::on_resetUI_triggered()
{
	on_resetDocks_triggered();
	setPreviewScalingWindow();

	ui->toggleListboxToolbars->setChecked(true);
	ui->toggleContextBar->setChecked(
		config_get_default_bool(App()->GetUserConfig(), "BasicWindow", "ShowContextToolbars"));
	ui->toggleSourceIcons->setChecked(true);
	ui->toggleStatusBar->setChecked(true);
	ui->scenes->SetGridMode(false);
	ui->actionSceneListMode->setChecked(true);

	config_set_bool(App()->GetUserConfig(), "BasicWindow", "gridMode", false);
}

void OBSBasic::on_toggleListboxToolbars_toggled(bool visible)
{
	ui->sourcesToolbar->setVisible(visible);
	ui->scenesToolbar->setVisible(visible);

	config_set_bool(App()->GetUserConfig(), "BasicWindow", "ShowListboxToolbars", visible);
	emit userSettingChanged("BasicWindow", "ShowListboxToolbars");
}

void OBSBasic::on_toggleStatusBar_toggled(bool visible)
{
	ui->statusbar->setVisible(visible);

	config_set_bool(App()->GetUserConfig(), "BasicWindow", "ShowStatusBar", visible);
}

void OBSBasic::SetShowing(bool showing)
{
	if (!showing && isVisible()) {
		config_set_string(App()->GetUserConfig(), "BasicWindow", "geometry",
				  saveGeometry().toBase64().constData());

		/* hide all visible child dialogs */
		visDlgPositions.clear();
		if (!visDialogs.isEmpty()) {
			for (QDialog *dlg : visDialogs) {
				visDlgPositions.append(dlg->pos());
				dlg->hide();
			}
		}

		if (showHide) {
			showHide->setText(QTStr("Basic.SystemTray.Show"));
		}
		QTimer::singleShot(0, this, &OBSBasic::hide);

		if (previewEnabled) {
			EnablePreviewDisplay(false);
		}

#ifdef __APPLE__
		EnableOSXDockIcon(false);
#endif

	} else if (showing && !isVisible()) {
		if (showHide) {
			showHide->setText(QTStr("Basic.SystemTray.Hide"));
		}
		QTimer::singleShot(0, this, &OBSBasic::show);

		if (previewEnabled) {
			EnablePreviewDisplay(true);
		}

#ifdef __APPLE__
		EnableOSXDockIcon(true);
#endif

		/* raise and activate window to ensure it is on top */
		raise();
		activateWindow();

		/* show all child dialogs that was visible earlier */
		if (!visDialogs.isEmpty()) {
			for (int i = 0; i < visDialogs.size(); ++i) {
				QDialog *dlg = visDialogs[i];
				dlg->move(visDlgPositions[i]);
				dlg->show();
			}
		}

		/* Unminimize window if it was hidden to tray instead of task
		 * bar. */
		if (sysTrayMinimizeToTray()) {
			Qt::WindowStates state;
			state = windowState() & ~Qt::WindowMinimized;
			state |= Qt::WindowActive;
			setWindowState(state);
		}
	}
}

void OBSBasic::ToggleShowHide()
{
	bool showing = isVisible();
	if (showing) {
		/* check for modal dialogs */
		EnumDialogs();
		if (!modalDialogs.isEmpty() || !visMsgBoxes.isEmpty()) {
			return;
		}
	}
	SetShowing(!showing);
}

void OBSBasic::on_actionMainUndo_triggered()
{
	undo_s.undo();
}

void OBSBasic::on_actionMainRedo_triggered()
{
	undo_s.redo();
}

void OBSBasic::on_autoConfigure_triggered()
{
	AutoConfig test(this);
	test.setModal(true);
	test.show();
	test.exec();
}

void OBSBasic::on_stats_triggered()
{
	if (!stats.isNull()) {
		stats->show();
		stats->raise();
#ifdef __ANDROID__
		if (androidStatsMenuAction) {
			QSignalBlocker block(androidStatsMenuAction);
			androidStatsMenuAction->setChecked(true);
		}
#endif
		return;
	}

	OBSBasicStats *statsDlg;
	statsDlg = new OBSBasicStats(nullptr);
#ifdef __ANDROID__
	if (androidStatsMenuAction) {
		QSignalBlocker block(androidStatsMenuAction);
		androidStatsMenuAction->setChecked(true);
	}
	connect(statsDlg, &QObject::destroyed, this, [this]() {
		if (androidStatsMenuAction) {
			QSignalBlocker block(androidStatsMenuAction);
			androidStatsMenuAction->setChecked(false);
		}
	});
#endif
	statsDlg->show();
	stats = statsDlg;
}

void OBSBasic::on_idianPlayground_triggered()
{
#ifdef ENABLE_IDIAN_PLAYGROUND
	if (!playground) {
		playground = new OBSIdianPlayground(this);
		playground->setAttribute(Qt::WA_DeleteOnClose);
		playground->show();
	}
#endif
}

void OBSBasic::on_actionShowAbout_triggered()
{
	if (about) {
		about->close();
	}

	about = new OBSAbout(this);
	about->show();

	about->setAttribute(Qt::WA_DeleteOnClose, true);
}

void OBSBasic::on_OBSBasic_customContextMenuRequested(const QPoint &pos)
{
	QWidget *widget = childAt(pos);
	const char *className = nullptr;
	QString objName;
	if (widget != nullptr) {
		className = widget->metaObject()->className();
		objName = widget->objectName();
	}

	QPoint globalPos = mapToGlobal(pos);
	if (className && strstr(className, "Dock") != nullptr && !objName.isEmpty()) {
		if (objName.compare("scenesDock") == 0) {
			ui->scenes->customContextMenuRequested(globalPos);
		} else if (objName.compare("sourcesDock") == 0) {
			ui->sources->customContextMenuRequested(globalPos);
		}
	} else if (!className) {
		ui->menuDocks->exec(globalPos);
	}
}
