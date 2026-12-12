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

#include <components/ApplicationAudioCaptureToolbar.hpp>
#include <components/AudioCaptureToolbar.hpp>
#include <components/BrowserToolbar.hpp>
#include <components/ColorSourceToolbar.hpp>
#include <components/DeviceCaptureToolbar.hpp>
#include <components/DisplayCaptureToolbar.hpp>
#include <components/GameCaptureToolbar.hpp>
#include <components/ImageSourceToolbar.hpp>
#include <components/MediaControls.hpp>
#include <components/TextSourceToolbar.hpp>
#include <components/WindowCaptureToolbar.hpp>

#include <qt-wrappers.hpp>

void OBSBasic::copyActionsDynamicProperties()
{
	// Themes need the QAction dynamic properties
	for (QAction *x : ui->scenesToolbar->actions()) {
		QWidget *temp = ui->scenesToolbar->widgetForAction(x);

		if (!temp) {
			continue;
		}

		for (QByteArray &y : x->dynamicPropertyNames()) {
			temp->setProperty(y.constData(), x->property(y.constData()));
		}
	}

	for (QAction *x : ui->sourcesToolbar->actions()) {
		QWidget *temp = ui->sourcesToolbar->widgetForAction(x);

		if (!temp) {
			continue;
		}

		for (QByteArray &y : x->dynamicPropertyNames()) {
			temp->setProperty(y.constData(), x->property(y.constData()));
		}
	}
}

void OBSBasic::ClearContextBar()
{
	if (QLayoutItem *item = ui->emptySpace->layout()->takeAt(0)) {
		delete item->widget();
		delete item;
	}
}

void OBSBasic::UpdateContextBarVisibility()
{
	int width = ui->centralwidget->size().width();

	ContextBarSize contextBarSizeNew;
	if (width >= 740) {
		contextBarSizeNew = ContextBarSize_Normal;
	} else if (width >= 600) {
		contextBarSizeNew = ContextBarSize_Reduced;
	} else {
		contextBarSizeNew = ContextBarSize_Minimized;
	}

	if (contextBarSize == contextBarSizeNew) {
		return;
	}

	const bool rebuild = contextBarSize == ContextBarSize_Minimized || contextBarSizeNew == ContextBarSize_Minimized;
	contextBarSize = contextBarSizeNew;
	UpdateContextBarDeferred(rebuild);
}

static bool is_network_media_source(obs_source_t *source, const char *id)
{
	if (strcmp(id, "ffmpeg_source") != 0) {
		return false;
	}

	OBSDataAutoRelease s = obs_source_get_settings(source);
	bool is_local_file = obs_data_get_bool(s, "is_local_file");

	return !is_local_file;
}

void OBSBasic::UpdateContextBarDeferred(bool force)
{
	QMetaObject::invokeMethod(this, &OBSBasic::UpdateContextBar, Qt::QueuedConnection, force);
}

void OBSBasic::SourceToolBarActionsSetEnabled()
{
	bool enable = false;
	bool disableProps = false;

	OBSSceneItem item = GetCurrentSceneItem();

	if (item) {
		OBSSource source = obs_sceneitem_get_source(item);
		disableProps = !obs_source_configurable(source);

		enable = true;
	}

	if (disableProps) {
		ui->actionSourceProperties->setEnabled(false);
	} else {
		ui->actionSourceProperties->setEnabled(enable);
	}

	ui->actionRemoveSource->setEnabled(enable);
	ui->actionSourceUp->setEnabled(enable);
	ui->actionSourceDown->setEnabled(enable);

	RefreshToolBarStyling(ui->sourcesToolbar);
}

std::optional<QWidget *> OBSBasic::createContextBarWidget(obs_source_t *source)
{
	uint32_t flags = obs_source_get_output_flags(source);
	const char *id = obs_source_get_unversioned_id(source);

#ifdef __ANDROID__
	const bool compactMedia = contextBarSize == ContextBarSize_Minimized && (flags & OBS_SOURCE_CONTROLLABLE_MEDIA);
#else
	constexpr bool compactMedia = false;
#endif
	if (contextBarSize == ContextBarSize_Minimized && !compactMedia)
		return std::nullopt;

	if (obs_source_load_state(id) != OBS_MODULE_ENABLED) {
		return std::nullopt;
	}

	if (flags & OBS_SOURCE_CONTROLLABLE_MEDIA) {
		if (!is_network_media_source(source, id)) {
			MediaControls *contextBarWidget = new MediaControls(ui->emptySpace, compactMedia);
			contextBarWidget->SetSource(source);
			return contextBarWidget;
		}
	} else if (strcmp(id, "browser_source") == 0) {
		BrowserToolbar *contextBarWidget = new BrowserToolbar(ui->emptySpace, source);
		return contextBarWidget;

	} else if (strcmp(id, "wasapi_input_capture") == 0 || strcmp(id, "wasapi_output_capture") == 0 ||
		   strcmp(id, "coreaudio_input_capture") == 0 || strcmp(id, "coreaudio_output_capture") == 0 ||
		   strcmp(id, "pulse_input_capture") == 0 || strcmp(id, "pulse_output_capture") == 0 ||
		   strcmp(id, "alsa_input_capture") == 0) {
		AudioCaptureToolbar *contextBarWidget = new AudioCaptureToolbar(ui->emptySpace, source);
		contextBarWidget->Init();
		return contextBarWidget;

	} else if (strcmp(id, "wasapi_process_output_capture") == 0) {
		ApplicationAudioCaptureToolbar *contextBarWidget =
			new ApplicationAudioCaptureToolbar(ui->emptySpace, source);
		contextBarWidget->Init();
		return contextBarWidget;

	} else if (strcmp(id, "window_capture") == 0 || strcmp(id, "xcomposite_input") == 0) {
		WindowCaptureToolbar *contextBarWidget = new WindowCaptureToolbar(ui->emptySpace, source);
		contextBarWidget->Init();
		return contextBarWidget;

	} else if (strcmp(id, "monitor_capture") == 0 || strcmp(id, "display_capture") == 0 ||
		   strcmp(id, "xshm_input") == 0) {
		DisplayCaptureToolbar *contextBarWidget = new DisplayCaptureToolbar(ui->emptySpace, source);
		contextBarWidget->Init();
		return contextBarWidget;

	} else if (strcmp(id, "dshow_input") == 0) {
		DeviceCaptureToolbar *contextBarWidget = new DeviceCaptureToolbar(ui->emptySpace, source);
		return contextBarWidget;

	} else if (strcmp(id, "game_capture") == 0) {
		GameCaptureToolbar *contextBarWidget = new GameCaptureToolbar(ui->emptySpace, source);
		return contextBarWidget;

	} else if (strcmp(id, "image_source") == 0) {
		ImageSourceToolbar *contextBarWidget = new ImageSourceToolbar(ui->emptySpace, source);
		return contextBarWidget;

	} else if (strcmp(id, "color_source") == 0) {
		ColorSourceToolbar *contextBarWidget = new ColorSourceToolbar(ui->emptySpace, source);
		return contextBarWidget;

	} else if (strcmp(id, "text_ft2_source") == 0 || strcmp(id, "text_gdiplus") == 0) {
		TextSourceToolbar *contextBarWidget = new TextSourceToolbar(ui->emptySpace, source);
		return contextBarWidget;
	}
	return std::nullopt;
}

void OBSBasic::UpdateContextBar(bool force)
{
	SourceToolBarActionsSetEnabled();
	OBSSceneItem item = GetCurrentSceneItem();

#ifdef __ANDROID__
	/* An empty source toolbar costs a full row of the phone's preview.
	 * Defer showing until child widgets finish updating to avoid an intermediate layout pass. */
	const bool showContextBar = config_get_bool(App()->GetUserConfig(), "BasicWindow", "ShowContextToolbars");
	const bool compact = property("androidCompactLayout").toBool();
	const bool wantAndroidContextBar = showContextBar && (!compact || item != nullptr);
	if (!wantAndroidContextBar) {
		ui->contextContainer->setVisible(false);
		if (compact && !item)
			ClearContextBar();
		if (!force)
			return;
	}
#else
	if (!ui->contextContainer->isVisible() && !force) {
		return;
	}
#endif

	if (item) {
		obs_source_t *source = obs_sceneitem_get_source(item);

		bool updateNeeded = true;
		QLayoutItem *la = ui->emptySpace->layout()->itemAt(0);
		QWidget *currentToolbar = la ? la->widget() : nullptr;
		if (currentToolbar) {
			if (SourceToolbar *toolbar = dynamic_cast<SourceToolbar *>(currentToolbar)) {
				if (toolbar->GetSource() == source) {
					updateNeeded = false;
				}
			} else if (MediaControls *toolbar = dynamic_cast<MediaControls *>(currentToolbar)) {
				if (toolbar->GetSource() == source) {
					updateNeeded = false;
				}
			}
		}

		const char *id = obs_source_get_unversioned_id(source);
		uint32_t flags = obs_source_get_output_flags(source);
		ui->sourceInteractButton->setVisible(flags & OBS_SOURCE_INTERACTION);

		if (updateNeeded || force) {
			ClearContextBar();
			currentToolbar = createContextBarWidget(source).value_or(nullptr);
			if (currentToolbar)
				ui->emptySpace->layout()->addWidget(currentToolbar);
		}

#ifdef __ANDROID__
		// The source list already shows the selected name. Keep the transport buttons in the narrow row.
		const bool compactMedia =
			contextBarSize == ContextBarSize_Minimized && qobject_cast<MediaControls *>(currentToolbar);
		ui->contextSourceLabel->setVisible(!compactMedia);
#endif

		QIcon icon;

		if (strcmp(id, "scene") == 0) {
			icon = GetSceneIcon();
		} else if (strcmp(id, "group") == 0) {
			icon = GetGroupIcon();
		} else {
			icon = GetSourceIcon(id);
		}

		QPixmap pixmap = icon.pixmap(QSize(16, 16));
		ui->contextSourceIcon->setPixmap(pixmap);
		ui->contextSourceIconSpacer->hide();
		ui->contextSourceIcon->show();

		const char *name = obs_source_get_name(source);
		ui->contextSourceLabel->setText(name);

		ui->sourceFiltersButton->setEnabled(true);
		ui->sourcePropertiesButton->setEnabled(obs_source_configurable(source));
	} else {
		ClearContextBar();
		ui->contextSourceIcon->hide();
		ui->contextSourceIconSpacer->show();
#ifdef __ANDROID__
		ui->contextSourceLabel->show();
#endif
		ui->contextSourceLabel->setText(QTStr("ContextBar.NoSelectedSource"));

		ui->sourceFiltersButton->setEnabled(false);
		ui->sourcePropertiesButton->setEnabled(false);
		ui->sourceInteractButton->setVisible(false);
	}

	if (contextBarSize == ContextBarSize_Normal) {
		ui->sourcePropertiesButton->setText(QTStr("Properties"));
		ui->sourceFiltersButton->setText(QTStr("Filters"));
		ui->sourceInteractButton->setText(QTStr("Interact"));
	} else {
		ui->sourcePropertiesButton->setText("");
		ui->sourceFiltersButton->setText("");
		ui->sourceInteractButton->setText("");
	}

#ifdef __ANDROID__
	ui->contextContainer->setVisible(wantAndroidContextBar);
#endif
}

void OBSBasic::ShowContextBar()
{
	on_toggleContextBar_toggled(true);
	ui->toggleContextBar->setChecked(true);
}

void OBSBasic::HideContextBar()
{
	on_toggleContextBar_toggled(false);
	ui->toggleContextBar->setChecked(false);
}

void OBSBasic::on_toggleContextBar_toggled(bool visible)
{
	config_set_bool(App()->GetUserConfig(), "BasicWindow", "ShowContextToolbars", visible);
	this->ui->contextContainer->setVisible(visible);
	UpdateContextBar(true);
}

