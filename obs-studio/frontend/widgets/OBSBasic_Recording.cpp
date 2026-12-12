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

#include <components/UIValidation.hpp>
#include <dialogs/OBSRemux.hpp>

#include <qt-wrappers.hpp>

#include <QDesktopServices>
#include <QFileInfo>

#ifdef __ANDROID__
#include "OBSAndroidPath.hpp"
#endif

void OBSBasic::on_actionShow_Recordings_triggered()
{
	const char *mode = config_get_string(activeConfiguration, "Output", "Mode");
	const char *type = config_get_string(activeConfiguration, "AdvOut", "RecType");
	const char *adv_path = strcmp(type, "Standard")
				       ? config_get_string(activeConfiguration, "AdvOut", "FFFilePath")
				       : config_get_string(activeConfiguration, "AdvOut", "RecFilePath");
	const char *path = strcmp(mode, "Advanced") ? config_get_string(activeConfiguration, "SimpleOutput", "FilePath")
						    : adv_path;
#ifdef __ANDROID__
	obsAndroidShowLocalPath(this, QTStr("Android.ShowRecordings"), QString::fromUtf8(path));
#else
	QDesktopServices::openUrl(QUrl::fromLocalFile(path));
#endif
}

#define RECORDING_START "==== Recording Start ==============================================="
#define RECORDING_STOP "==== Recording Stop ================================================"

extern volatile bool replaybuf_active;

void OBSBasic::AutoRemux(QString input, bool no_show)
{
	auto config = Config();

	bool autoRemux = config_get_bool(config, "Video", "AutoRemux");

	if (!autoRemux) {
		return;
	}

	bool isSimpleMode = false;

	const char *mode = config_get_string(config, "Output", "Mode");
	if (!mode) {
		isSimpleMode = true;
	} else {
		isSimpleMode = strcmp(mode, "Simple") == 0;
	}

	if (!isSimpleMode) {
		const char *recType = config_get_string(config, "AdvOut", "RecType");

		bool ffmpegOutput = astrcmpi(recType, "FFmpeg") == 0;

		if (ffmpegOutput) {
			return;
		}
	}

	if (input.isEmpty()) {
		return;
	}

	const char *format = config_get_string(config, isSimpleMode ? "SimpleOutput" : "AdvOut", "RecFormat2");
	if (!format) {
		return;
	}

	const obs_encoder_t *videoEncoder =
		outputHandler->fileOutput ? obs_output_get_video_encoder(outputHandler->fileOutput) : nullptr;
	if (!videoEncoder && outputHandler->replayBuffer) {
		videoEncoder = obs_output_get_video_encoder(outputHandler->replayBuffer);
	}
	const char *vCodecName = videoEncoder ? obs_encoder_get_codec(videoEncoder) : nullptr;

#ifdef __ANDROID__
	if (input.startsWith(QStringLiteral("content://"))) {
		if (strcmp(format, "hls") == 0 || strcmp(format, "hybrid_mp4") == 0 ||
		    strcmp(format, "hybrid_mov") == 0)
			return;
		const QString directory = QString::fromUtf8(GetCurrentOutputPath());
		if (!obsAndroidStorageManaged(directory))
			return;
		QString docDisplayName;
		QString docMimeType;
		obsAndroidStorageDocumentInfo(input, &docDisplayName, &docMimeType);
		const QFileInfo inputInfo(docDisplayName.isEmpty() ? input : docDisplayName);
		const QString actualSuffix = inputInfo.suffix();
		if (actualSuffix.compare(QStringLiteral("avi"), Qt::CaseInsensitive) == 0)
			return;
		const bool isFragmented = strncmp(format, "fragmented", 10) == 0;
		QString targetExt;
		if (isFragmented) {
			const QString baseExt = actualSuffix.isEmpty()
							? (strcmp(format, "fragmented_mov") == 0
								   ? QStringLiteral("mov")
								   : QStringLiteral("mp4"))
							: actualSuffix;
			targetExt = QStringLiteral("remuxed.") + baseExt;
		} else if (vCodecName && strcmp(vCodecName, "prores") == 0) {
			targetExt = QStringLiteral("mov");
		} else {
			targetExt = QStringLiteral("mp4");
		}
		bool alreadyTargetContainer = false;
		if (!isFragmented) {
			if (!actualSuffix.isEmpty()) {
				alreadyTargetContainer = (actualSuffix.compare(targetExt, Qt::CaseInsensitive) == 0);
			} else if (!docMimeType.isEmpty()) {
				alreadyTargetContainer =
					(targetExt == QStringLiteral("mp4") &&
					 docMimeType.compare(QStringLiteral("video/mp4"), Qt::CaseInsensitive) == 0) ||
					(targetExt == QStringLiteral("mov") &&
					 docMimeType.compare(QStringLiteral("video/quicktime"), Qt::CaseInsensitive) ==
						 0);
			}
		}
		if (alreadyTargetContainer)
			return;
		const QString name = inputInfo.completeBaseName();
		if (name.isEmpty())
			return;
		OBSRemux *remux = new OBSRemux(nullptr, this, true);
		if (!no_show)
			remux->show();
		remux->AutoRemux(input, directory, name + QLatin1Char('.') + targetExt);
		return;
	}
	if (strcmp(format, "hls") == 0)
		return;
#endif

	QFileInfo fi(input);
	QString suffix = fi.suffix();

	/* do not remux if lossless */
	if (suffix.compare("avi", Qt::CaseInsensitive) == 0) {
		return;
	}

	const bool isFragmented = strncmp(format, "fragmented", 10) == 0;
	QString targetSuffix;
	/* Retain original container for fMP4/fMOV */
	if (isFragmented) {
		targetSuffix = QStringLiteral("remuxed.") + suffix;
	} else if (vCodecName && strcmp(vCodecName, "prores") == 0) {
		targetSuffix = QStringLiteral("mov");
	} else {
		targetSuffix = QStringLiteral("mp4");
	}

	/* Skip if the replay/recording is already in the target container. */
	if (!isFragmented && suffix.compare(targetSuffix, Qt::CaseInsensitive) == 0) {
		return;
	}

	QString path = fi.path();
	QString base = input;
	if (!suffix.isEmpty())
		base.resize(base.size() - suffix.size() - 1);

	QString output = base + QLatin1Char('.') + targetSuffix;
	if (QFileInfo::exists(output)) {
		bool foundFree = false;
		for (int idx = 1; idx <= 9999; ++idx) {
			QString candidate = QStringLiteral("%1 (%2).%3").arg(base).arg(idx).arg(targetSuffix);
			if (!QFileInfo::exists(candidate)) {
				output = candidate;
				foundFree = true;
				break;
			}
		}
		if (!foundFree) {
			return;
		}
	}

	OBSRemux *remux = new OBSRemux(QT_TO_UTF8(path), this, true);
	if (!no_show) {
		remux->show();
	}
	remux->AutoRemux(input, output);
}

void OBSBasic::StartRecording()
{
	if (outputHandler->RecordingActive()) {
		return;
	}
	if (disableOutputsRef) {
		return;
	}

	if (!OutputPathValid()) {
		OutputPathInvalidMessage();
		return;
	}

	if (!IsFFmpegOutputToURL() && LowDiskSpace()) {
		DiskSpaceMessage();
		return;
	}

#ifdef __ANDROID__
	if (obsAndroidStorageManaged(QString::fromUtf8(GetCurrentOutputPath()))) {
		const bool advanced = strcmp(config_get_string(Config(), "Output", "Mode"), "Advanced") == 0;
		const bool customFFmpeg = advanced && strcmp(config_get_string(Config(), "AdvOut", "RecType"), "FFmpeg") == 0;
		if (!customFFmpeg) {
			const char *section = advanced ? "AdvOut" : "SimpleOutput";
			const char *format = config_get_string(Config(), section, "RecFormat2");
			const bool supportedFormat = obsAndroidRecFormatSupported(format);
			const bool lossless = !advanced &&
					      strcmp(config_get_string(Config(), "SimpleOutput", "RecQuality"), "Lossless") == 0;
			if (!supportedFormat || lossless) {
				OBSMessageBox::warning(this, QTStr("Output.StartRecordingFailed"),
					QStringLiteral("当前录像格式不支持写入 Android 共享目录。"
						       "请选择常规单文件录像格式（如混合 MP4/MOV、MKV、MP4、MOV、FLV 或 TS）。"));
				return;
			}
		}
	}
#endif

	OnEvent(OBS_FRONTEND_EVENT_RECORDING_STARTING);

	SaveProject();

#ifdef __ANDROID__
	++outputHandler->recordingSession;
#endif
	if (outputHandler->StartRecording()) {
#ifdef __ANDROID__
		NotifyAndroidSoftwareEncoderFallback(false, true);
#endif
	}
}

/* Ported from OBS-PT (Sakyvo/OBS-PT): hardware encoder teardown may never
 * drain its queue, leaving the frontend stuck in the "stopping" state with no
 * way back except killing the app. Force the output closed once the stop
 * handshake exceeds this budget. */
static constexpr int RECORDING_STOP_WATCHDOG_MS = 30000;

void OBSBasic::RecordStopping()
{
	emit RecordingStopping();

	if (sysTrayRecord) {
		sysTrayRecord->setText(QTStr("Basic.Main.StoppingRecording"));
	}

	recordingStopping = true;

	if (!recordingStopTimer) {
		recordingStopTimer = new QTimer(this);
		recordingStopTimer->setSingleShot(true);
		connect(recordingStopTimer, &QTimer::timeout, this, [this]() {
			if (!recordingStopping || !outputHandler || !outputHandler->RecordingActive())
				return;

			blog(LOG_WARNING, "[OBS] recording stop exceeded %d ms; forcing stop",
			     (int)RECORDING_STOP_WATCHDOG_MS);
			outputHandler->StopRecording(true);
		});
	}
	recordingStopTimer->start(RECORDING_STOP_WATCHDOG_MS);

	OnEvent(OBS_FRONTEND_EVENT_RECORDING_STOPPING);
}

void OBSBasic::StopRecording()
{
	SaveProject();

	if (RecordingActive()) {
		outputHandler->StopRecording(recordingStopping);
	}

	OnDeactivate();
}

#ifdef __ANDROID__
void OBSBasic::RecordingStartWithPath(uint64_t handlerId, uint64_t session, QString resolvedPath)
{
	if (!outputHandler || outputHandler->handlerId != handlerId || outputHandler->recordingSession != session)
		return;
	if (outputHandler->lastRecordingPath.empty() && !resolvedPath.isEmpty())
		outputHandler->lastRecordingPath = resolvedPath.toStdString();
	RecordingStart();
}

void OBSBasic::RecordingStopForSession(uint64_t handlerId, uint64_t session, int code, QString lastError)
{
	if (outputHandler && outputHandler->handlerId == handlerId && outputHandler->recordingSession == session)
		RecordingStop(code, lastError);
}

void OBSBasic::RecordingFileChangedForSession(uint64_t handlerId, uint64_t session, QString lastFile, QString nextFile)
{
	if (!outputHandler || outputHandler->handlerId != handlerId || outputHandler->recordingSession != session ||
	    nextFile.isEmpty())
		return;
	if (lastFile.isEmpty())
		lastFile = QString::fromStdString(outputHandler->lastRecordingPath);
	outputHandler->lastRecordingPath = nextFile.toStdString();
	if (!lastFile.isEmpty())
		RecordingFileChanged(lastFile);
}
#endif

void OBSBasic::RecordingStart()
{
	ui->statusbar->RecordingStarted(outputHandler->fileOutput);
#ifdef __ANDROID__
	if (outputHandler && outputHandler->androidRecordingSoftwareFallback)
		ShowStatusBarMessage(QTStr(
			outputHandler->androidRecordingFallbackReason ==
					OBSAndroidSoftwareFallbackReason::FullRangeHardwareUnavailable
				? "Output.AndroidFullRangeSoftwareFallback.Status"
				: "Output.AndroidHevcSoftwareFallback.Status"));
#endif
	emit RecordingStarted(isRecordingPausable);

	if (sysTrayRecord) {
		sysTrayRecord->setText(QTStr("Basic.Main.StopRecording"));
	}

	recordingStopping = false;
	OnEvent(OBS_FRONTEND_EVENT_RECORDING_STARTED);

	if (!diskFullTimer->isActive()) {
		diskFullTimer->start(1000);
	}

	OnActivate();

	blog(LOG_INFO, RECORDING_START);
}

void OBSBasic::RecordingStop(int code, QString last_error)
{
	if (recordingStopTimer)
		recordingStopTimer->stop();

	ui->statusbar->RecordingStopped();
	emit RecordingStopped();

	if (sysTrayRecord) {
		sysTrayRecord->setText(QTStr("Basic.Main.StartRecording"));
	}

	blog(LOG_INFO, RECORDING_STOP);

	if (code == OBS_OUTPUT_UNSUPPORTED && isVisible()) {
		OBSMessageBox::critical(this, QTStr("Output.RecordFail.Title"), QTStr("Output.RecordFail.Unsupported"));

	} else if (code == OBS_OUTPUT_ENCODE_ERROR && isVisible()) {
		QString msg = last_error.isEmpty()
				      ? QTStr("Output.RecordError.EncodeErrorMsg")
				      : QTStr("Output.RecordError.EncodeErrorMsg.LastError").arg(last_error);
		OBSMessageBox::warning(this, QTStr("Output.RecordError.Title"), msg);

	} else if (code == OBS_OUTPUT_NO_SPACE && isVisible()) {
		OBSMessageBox::warning(this, QTStr("Output.RecordNoSpace.Title"), QTStr("Output.RecordNoSpace.Msg"));

	} else if (code != OBS_OUTPUT_SUCCESS && isVisible()) {

		const char *errorDescription;
		DStr errorMessage;
		bool use_last_error = true;

		errorDescription = Str("Output.RecordError.Msg");

		if (use_last_error && !last_error.isEmpty()) {
			dstr_printf(errorMessage, "%s<br><br>%s", errorDescription, QT_TO_UTF8(last_error));
		} else {
			dstr_copy(errorMessage, errorDescription);
		}

		OBSMessageBox::critical(this, QTStr("Output.RecordError.Title"), QT_UTF8(errorMessage));

	} else if (code == OBS_OUTPUT_UNSUPPORTED && !isVisible()) {
		SysTrayNotify(QTStr("Output.RecordFail.Unsupported"), QSystemTrayIcon::Warning);

	} else if (code == OBS_OUTPUT_NO_SPACE && !isVisible()) {
		SysTrayNotify(QTStr("Output.RecordNoSpace.Msg"), QSystemTrayIcon::Warning);

	} else if (code != OBS_OUTPUT_SUCCESS && !isVisible()) {
		SysTrayNotify(QTStr("Output.RecordError.Msg"), QSystemTrayIcon::Warning);
	} else if (code == OBS_OUTPUT_SUCCESS) {
		if (outputHandler) {
			std::string path = outputHandler->lastRecordingPath;
			QString str = QTStr("Basic.StatusBar.RecordingSavedTo");
			ShowStatusBarMessage(str.arg(QT_UTF8(path.c_str())));
		}
	}

	OnEvent(OBS_FRONTEND_EVENT_RECORDING_STOPPED);

	if (diskFullTimer->isActive()) {
		diskFullTimer->stop();
	}

	if (code == OBS_OUTPUT_SUCCESS)
		AutoRemux(outputHandler->lastRecordingPath.c_str());

	OnDeactivate();
}

void OBSBasic::RecordingFileChanged(QString lastRecordingPath)
{
	QString str = QTStr("Basic.StatusBar.RecordingSavedTo");
	ShowStatusBarMessage(str.arg(lastRecordingPath));

	AutoRemux(lastRecordingPath, true);
}

void OBSBasic::RecordActionTriggered()
{
	if (RecordingActive()) {
		bool confirm = config_get_bool(App()->GetUserConfig(), "BasicWindow", "WarnBeforeStoppingRecord");

		if (confirm && isVisible()) {
			QMessageBox::StandardButton button = OBSMessageBox::question(
				this, QTStr("ConfirmStopRecord.Title"), QTStr("ConfirmStopRecord.Text"),
				QMessageBox::Yes | QMessageBox::No, QMessageBox::No);

			if (button == QMessageBox::No) {
				return;
			}
		}
		StopRecording();
	} else {
		if (!UIValidation::NoSourcesConfirmation(this)) {
			return;
		}

		StartRecording();
	}
}

bool OBSBasic::RecordingActive()
{
	if (!outputHandler) {
		return false;
	}
	return outputHandler->RecordingActive();
}

void OBSBasic::PauseRecording()
{
	if (!isRecordingPausable || !outputHandler || !outputHandler->fileOutput ||
	    os_atomic_load_bool(&recording_paused)) {
		return;
	}

	obs_output_t *output = outputHandler->fileOutput;

	if (obs_output_pause(output, true)) {
		os_atomic_set_bool(&recording_paused, true);

		emit RecordingPaused();

		ui->statusbar->RecordingPaused();

		TaskbarOverlaySetStatus(TaskbarOverlayStatusPaused);
		if (trayIcon && trayIcon->isVisible()) {
#ifdef __APPLE__
			QIcon trayIconFile = QIcon(":/res/images/obs_paused_macos.svg");
			trayIconFile.setIsMask(true);
#else
			QIcon trayIconFile = QIcon(":/res/images/obs_paused.png");
#endif
			trayIcon->setIcon(QIcon::fromTheme("obs-tray-paused", trayIconFile));
		}

		OnEvent(OBS_FRONTEND_EVENT_RECORDING_PAUSED);

		if (os_atomic_load_bool(&replaybuf_active)) {
			ShowReplayBufferPauseWarning();
		}
	}
}

void OBSBasic::UnpauseRecording()
{
	if (!isRecordingPausable || !outputHandler || !outputHandler->fileOutput ||
	    !os_atomic_load_bool(&recording_paused)) {
		return;
	}

	obs_output_t *output = outputHandler->fileOutput;

	if (obs_output_pause(output, false)) {
		os_atomic_set_bool(&recording_paused, false);

		emit RecordingUnpaused();

		ui->statusbar->RecordingUnpaused();

		TaskbarOverlaySetStatus(TaskbarOverlayStatusActive);
		if (trayIcon && trayIcon->isVisible()) {
#ifdef __APPLE__
			QIcon trayIconFile = QIcon(":/res/images/tray_active_macos.svg");
			trayIconFile.setIsMask(true);
#else
			QIcon trayIconFile = QIcon(":/res/images/tray_active.png");
#endif
			trayIcon->setIcon(QIcon::fromTheme("obs-tray-active", trayIconFile));
		}

		OnEvent(OBS_FRONTEND_EVENT_RECORDING_UNPAUSED);
	}
}

void OBSBasic::RecordPauseToggled()
{
	if (!isRecordingPausable || !outputHandler || !outputHandler->fileOutput) {
		return;
	}

	obs_output_t *output = outputHandler->fileOutput;
	bool enable = !obs_output_paused(output);

	if (enable) {
		PauseRecording();
	} else {
		UnpauseRecording();
	}
}

void OBSBasic::UpdateIsRecordingPausable()
{
	const char *mode = config_get_string(activeConfiguration, "Output", "Mode");
	bool adv = astrcmpi(mode, "Advanced") == 0;
	bool shared = true;

	if (adv) {
		const char *recType = config_get_string(activeConfiguration, "AdvOut", "RecType");

		if (astrcmpi(recType, "FFmpeg") == 0) {
			shared = config_get_bool(activeConfiguration, "AdvOut", "FFOutputToFile");
		} else {
			const char *recordEncoder = config_get_string(activeConfiguration, "AdvOut", "RecEncoder");
			shared = astrcmpi(recordEncoder, "none") == 0;
		}
	} else {
		const char *quality = config_get_string(activeConfiguration, "SimpleOutput", "RecQuality");
		shared = strcmp(quality, "Stream") == 0;
	}

	isRecordingPausable = !shared;
}

#define MBYTE (1024ULL * 1024ULL)
#define MBYTES_LEFT_STOP_REC 50ULL
#define MAX_BYTES_LEFT (MBYTES_LEFT_STOP_REC * MBYTE)

void OBSBasic::DiskSpaceMessage()
{
	blog(LOG_ERROR, "Recording stopped because of low disk space");

	OBSMessageBox::critical(this, QTStr("Output.RecordNoSpace.Title"), QTStr("Output.RecordNoSpace.Msg"));
}

bool OBSBasic::LowDiskSpace()
{
	const char *path;

	path = GetCurrentOutputPath();
	if (!path) {
		return false;
	}

#ifdef __ANDROID__
	// statvfs(content://...) fails, and the old API converts failure to zero.
	// Unknown provider capacity must not be reported as a full disk.
	const qint64 available = obsAndroidStorageSpace(QString::fromUtf8(path));
	if (available < 0)
		return false;
	uint64_t num_bytes = static_cast<uint64_t>(available);
#else
	uint64_t num_bytes = os_get_free_disk_space(path);
#endif

	if (num_bytes < (MAX_BYTES_LEFT)) {
		return true;
	} else {
		return false;
	}
}

void OBSBasic::CheckDiskSpaceRemaining()
{
	if (LowDiskSpace()) {
		StopRecording();
		StopReplayBuffer();

		DiskSpaceMessage();
	}
}
