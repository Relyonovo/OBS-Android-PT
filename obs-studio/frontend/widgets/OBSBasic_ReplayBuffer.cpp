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
#ifdef __ANDROID__
#include "OBSAndroidPath.hpp"
#endif

#include <components/UIValidation.hpp>

#include <qt-wrappers.hpp>

#include <QCheckBox>

#define REPLAY_BUFFER_START "==== Replay Buffer Start ==========================================="
#define REPLAY_BUFFER_STOP "==== Replay Buffer Stop ============================================"

void OBSBasic::ReplayBufferActionTriggered()
{
	if (ReplayBufferActive()) {
		StopReplayBuffer();
	} else {
		StartReplayBuffer();
	}
};

void OBSBasic::ShowReplayBufferPauseWarning()
{
	auto msgBox = []() {
#ifdef __ANDROID__
		if (QGuiApplication::applicationState() != Qt::ApplicationActive) {
			OBSMessageBox::information(App()->GetMainWindow(),
						   QTStr("Output.ReplayBuffer.PauseWarning.Title"),
						   QTStr("Output.ReplayBuffer.PauseWarning.Text"));
			return;
		}
#endif
		QMessageBox msgbox(App()->GetMainWindow());
		msgbox.setWindowTitle(QTStr("Output.ReplayBuffer."
					    "PauseWarning.Title"));
		msgbox.setText(QTStr("Output.ReplayBuffer."
				     "PauseWarning.Text"));
		msgbox.setIcon(QMessageBox::Icon::Information);
		msgbox.addButton(QMessageBox::Ok);

		QCheckBox *cb = new QCheckBox(QTStr("DoNotShowAgain"));
		msgbox.setCheckBox(cb);

		msgbox.exec();

		if (cb->isChecked()) {
			config_set_bool(App()->GetUserConfig(), "General", "WarnedAboutReplayBufferPausing", true);
			config_save_safe(App()->GetUserConfig(), "tmp", nullptr);
		}
	};

	bool warned = config_get_bool(App()->GetUserConfig(), "General", "WarnedAboutReplayBufferPausing");
	if (!warned) {
		QMetaObject::invokeMethod(App(), &OBSApp::Exec, Qt::QueuedConnection, msgBox);
	}
}

void OBSBasic::StartReplayBuffer()
{
	if (!outputHandler || !outputHandler->replayBuffer) {
		return;
	}
	if (outputHandler->ReplayBufferActive()) {
		return;
	}
	if (disableOutputsRef) {
		return;
	}

	if (!UIValidation::NoSourcesConfirmation(this)) {
		return;
	}

	if (!OutputPathValid()) {
		OutputPathInvalidMessage();
		return;
	}

	if (LowDiskSpace()) {
		DiskSpaceMessage();
		return;
	}

#ifdef __ANDROID__
	if (obsAndroidStorageManaged(QString::fromUtf8(GetCurrentOutputPath()))) {
		const bool advanced = strcmp(config_get_string(Config(), "Output", "Mode"), "Advanced") == 0;
		const char *section = advanced ? "AdvOut" : "SimpleOutput";
		const char *format = config_get_string(Config(), section, "RecFormat2");
		if (!obsAndroidRecFormatSupported(format)) {
			OBSMessageBox::warning(
				this, QTStr("Output.StartReplayFailed"),
				QStringLiteral("当前录像格式不支持写入 Android 共享目录。"
					       "请选择常规单文件录像格式（如混合 MP4/MOV、MKV、MP4、MOV、FLV 或 TS）。"));
			return;
		}
	}
#endif
	OnEvent(OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTING);

	SaveProject();

	if (outputHandler->StartReplayBuffer()) {
#ifdef __ANDROID__
		NotifyAndroidSoftwareEncoderFallback(false, true);
#endif
		if (os_atomic_load_bool(&recording_paused))
			ShowReplayBufferPauseWarning();
	}
}

void OBSBasic::ReplayBufferStopping()
{
	if (!outputHandler || !outputHandler->replayBuffer) {
		return;
	}

	emit ReplayBufStopping();

	if (sysTrayReplayBuffer) {
		sysTrayReplayBuffer->setText(QTStr("Basic.Main.StoppingReplayBuffer"));
	}

	replayBufferStopping = true;
	OnEvent(OBS_FRONTEND_EVENT_REPLAY_BUFFER_STOPPING);
}

void OBSBasic::StopReplayBuffer()
{
	if (!outputHandler || !outputHandler->replayBuffer) {
		return;
	}

	SaveProject();

	if (outputHandler->ReplayBufferActive()) {
		outputHandler->StopReplayBuffer(replayBufferStopping);
	}

	OnDeactivate();
}

void OBSBasic::ReplayBufferStart()
{
	if (!outputHandler || !outputHandler->replayBuffer) {
		return;
	}

	emit ReplayBufStarted();

	if (sysTrayReplayBuffer) {
		sysTrayReplayBuffer->setText(QTStr("Basic.Main.StopReplayBuffer"));
	}

	replayBufferStopping = false;
	OnEvent(OBS_FRONTEND_EVENT_REPLAY_BUFFER_STARTED);

	OnActivate();

	blog(LOG_INFO, REPLAY_BUFFER_START);
}

void OBSBasic::ReplayBufferSave()
{
	if (!outputHandler || !outputHandler->replayBuffer) {
		return;
	}
	if (!outputHandler->ReplayBufferActive()) {
		return;
	}

	OnEvent(OBS_FRONTEND_EVENT_REPLAY_BUFFER_SAVING);

	calldata_t cd = {0};
	proc_handler_t *ph = obs_output_get_proc_handler(outputHandler->replayBuffer);
	proc_handler_call(ph, "save", &cd);
	calldata_free(&cd);
}

void OBSBasic::ReplayBufferSaved(QString path)
{
	if (path.isEmpty()) {
		if (!outputHandler || !outputHandler->ReplayBufferActive() || !outputHandler->replayBuffer)
			return;
		calldata_t cd = {0};
		proc_handler_t *ph = obs_output_get_proc_handler(outputHandler->replayBuffer);
		proc_handler_call(ph, "get_last_replay", &cd);
		path = QT_UTF8(calldata_string(&cd, "path"));
		calldata_free(&cd);
		if (path.isEmpty())
			return;
	}

	ShowStatusBarMessage(QTStr("Basic.StatusBar.ReplayBufferSavedTo").arg(path));
	lastReplay = path.toUtf8().toStdString();
	OnEvent(OBS_FRONTEND_EVENT_REPLAY_BUFFER_SAVED);

	AutoRemux(path);
}

#ifdef __ANDROID__
void OBSBasic::ReplayBufferSaveFailed()
{
	ShowStatusBarMessage(QTStr("Basic.StatusBar.ReplayBufferSaveFailed"));
}
#endif

void OBSBasic::ReplayBufferStop(int code)
{
	if (!outputHandler || !outputHandler->replayBuffer) {
		return;
	}

	emit ReplayBufStopped();

	if (sysTrayReplayBuffer) {
		sysTrayReplayBuffer->setText(QTStr("Basic.Main.StartReplayBuffer"));
	}

	blog(LOG_INFO, REPLAY_BUFFER_STOP);

	if (code == OBS_OUTPUT_UNSUPPORTED && isVisible()) {
		OBSMessageBox::critical(this, QTStr("Output.RecordFail.Title"), QTStr("Output.RecordFail.Unsupported"));

	} else if (code == OBS_OUTPUT_NO_SPACE && isVisible()) {
		OBSMessageBox::warning(this, QTStr("Output.RecordNoSpace.Title"), QTStr("Output.RecordNoSpace.Msg"));

	} else if (code != OBS_OUTPUT_SUCCESS && isVisible()) {
		OBSMessageBox::critical(this, QTStr("Output.RecordError.Title"), QTStr("Output.RecordError.Msg"));

	} else if (code == OBS_OUTPUT_UNSUPPORTED && !isVisible()) {
		SysTrayNotify(QTStr("Output.RecordFail.Unsupported"), QSystemTrayIcon::Warning);

	} else if (code == OBS_OUTPUT_NO_SPACE && !isVisible()) {
		SysTrayNotify(QTStr("Output.RecordNoSpace.Msg"), QSystemTrayIcon::Warning);

	} else if (code != OBS_OUTPUT_SUCCESS && !isVisible()) {
		SysTrayNotify(QTStr("Output.RecordError.Msg"), QSystemTrayIcon::Warning);
	}

	OnEvent(OBS_FRONTEND_EVENT_REPLAY_BUFFER_STOPPED);

	OnDeactivate();
}

bool OBSBasic::ReplayBufferActive()
{
	if (!outputHandler) {
		return false;
	}
	return outputHandler->ReplayBufferActive();
}
