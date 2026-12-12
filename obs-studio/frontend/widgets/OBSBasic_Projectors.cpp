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
#include "OBSProjector.hpp"
#ifdef __ANDROID__
#include "OBSAndroidDisplay.hpp"
#endif

obs_data_array_t *OBSBasic::SaveProjectors()
{
	obs_data_array_t *savedProjectors = obs_data_array_create();

	auto saveProjector = [savedProjectors](OBSProjector *projector) {
		if (!projector) {
			return;
		}

		OBSDataAutoRelease data = obs_data_create();
		ProjectorType type = projector->GetProjectorType();

		switch (type) {
		case ProjectorType::Scene:
		case ProjectorType::Source: {
			OBSSource source = projector->GetSource();
			const char *name = obs_source_get_name(source);
			obs_data_set_string(data, "name", name);
			break;
		}
		default:
			break;
		}

		obs_data_set_int(data, "monitor", projector->GetMonitor());
#ifdef __ANDROID__
		if (projector->GetAndroidDisplayId() >= 0) {
			obs_data_set_int(data, "androidDisplayId", projector->GetAndroidDisplayId());
			obs_data_set_string(data, "androidDisplayName",
					    projector->GetAndroidDisplayName().toUtf8().constData());
		}
#endif
		obs_data_set_int(data, "type", static_cast<int>(type));
		obs_data_set_string(data, "geometry", projector->saveGeometry().toBase64().constData());

		if (projector->IsAlwaysOnTopOverridden()) {
			obs_data_set_bool(data, "alwaysOnTop", projector->IsAlwaysOnTop());
		}

		obs_data_set_bool(data, "alwaysOnTopOverridden", projector->IsAlwaysOnTopOverridden());

		obs_data_array_push_back(savedProjectors, data);
	};

	for (size_t i = 0; i < projectors.size(); i++) {
		saveProjector(static_cast<OBSProjector *>(projectors[i]));
	}

	return savedProjectors;
}

void OBSBasic::LoadSavedProjectors(obs_data_array_t *array)
{
	size_t num = obs_data_array_count(array);

	for (size_t i = 0; i < num; i++) {
		OBSDataAutoRelease data = obs_data_array_item(array, i);
		SavedProjectorInfo info = {};

		info.monitor = obs_data_get_int(data, "monitor");
#ifdef __ANDROID__
		info.androidDisplayId = obs_data_has_user_value(data, "androidDisplayId")
						? static_cast<int>(obs_data_get_int(data, "androidDisplayId"))
						: -1;
		info.androidDisplayName = std::string(obs_data_get_string(data, "androidDisplayName"));
		info.restoredFromSaved = true;
#endif
		info.type = static_cast<ProjectorType>(obs_data_get_int(data, "type"));
		info.geometry = std::string(obs_data_get_string(data, "geometry"));
		info.name = std::string(obs_data_get_string(data, "name"));
		info.alwaysOnTop = obs_data_get_bool(data, "alwaysOnTop");
		info.alwaysOnTopOverridden = obs_data_get_bool(data, "alwaysOnTopOverridden");

		OpenSavedProjector(&info);
	}
}

void OBSBasic::updateMultiviewProjectorMenu()
{
	ui->multiviewProjectorMenu->clear();
	AddProjectorMenuMonitors(ui->multiviewProjectorMenu, this, &OBSBasic::OpenMultiviewProjector);
	ui->multiviewProjectorMenu->addSeparator();
	ui->multiviewProjectorMenu->addAction(QTStr("Projector.Window"), this, &OBSBasic::openMultiviewWindow);
}

void OBSBasic::ClearProjectors()
{
	for (size_t i = 0; i < projectors.size(); i++) {
		if (projectors[i]) {
			delete projectors[i];
		}
	}

	projectors.clear();
}

QList<QString> OBSBasic::GetProjectorMenuMonitorsFormatted()
{
	QList<QString> projectorsFormatted;
	QList<QScreen *> screens = QGuiApplication::screens();
	for (int i = 0; i < screens.size(); i++) {
		QScreen *screen = screens[i];
		QRect screenGeometry = screen->geometry();
		qreal screenPixelRatio = screen->devicePixelRatio();
		QString name = "";
#if defined(__APPLE__) || defined(_WIN32)
		name = screen->name();
#else
		name = screen->model().simplified();

		if (name.length() > 1 && name.endsWith("-")) {
			name.chop(1);
		}
#endif
		name = name.simplified();

		if (name.length() == 0) {
			name = QString("%1 %2").arg(QTStr("Display")).arg(QString::number(i + 1));
		}

		int screenPixelWidth = std::round((screenGeometry.width() * screenPixelRatio) * 0.5f) * 2;
		int screenPixelHeight = std::round((screenGeometry.height() * screenPixelRatio) * 0.5f) * 2;

		QString str = QString("%1: %2x%3 @ %4,%5")
				      .arg(name, QString::number(screenPixelWidth), QString::number(screenPixelHeight),
					   QString::number(screenGeometry.x()), QString::number(screenGeometry.y()));
		projectorsFormatted.push_back(str);
	}
	return projectorsFormatted;
}

void OBSBasic::DeleteProjector(OBSProjector *projector)
{
	for (size_t i = 0; i < projectors.size(); i++) {
		if (projectors[i] == projector) {
#ifdef __ANDROID__
			/* 先藏再删。投影仪是**带着可见状态**被析构的，~QWidget 收尾会 QWindow::close()
			 * → QPlatformWindow::setVisible(false) → flushWindowSystemEvents，把还在途的那次
			 * ESCAPE 按键投给一个正在析构的接收者 → SIGSEGV（58 版实测 18:40:23.968，
			 * fault addr 0x8 / rdi=0）。对话框不崩，是因为 QDialog::done() 本来就 hide 在前。 */
			projectors[i]->hide();
#endif
			projectors[i]->deleteLater();
			projectors.erase(projectors.begin() + i);
			break;
		}
	}
}

#ifdef __ANDROID__
QList<std::pair<QString, int>> OBSBasic::GetProjectorMenuMonitorsAndroid()
{
	QList<std::pair<QString, int>> out;
	QScreen *primary = QGuiApplication::primaryScreen();
	if (primary) {
		QRect screenGeometry = primary->geometry();
		qreal screenPixelRatio = primary->devicePixelRatio();
		QString name = primary->model().simplified();
		if (name.length() > 1 && name.endsWith("-"))
			name.chop(1);
		name = name.simplified();
		if (name.isEmpty())
			name = QString("%1 1").arg(QTStr("Display"));
		int screenPixelWidth = std::round((screenGeometry.width() * screenPixelRatio) * 0.5f) * 2;
		int screenPixelHeight = std::round((screenGeometry.height() * screenPixelRatio) * 0.5f) * 2;
		QString str = QString("%1: %2x%3 @ %4,%5")
				      .arg(name, QString::number(screenPixelWidth), QString::number(screenPixelHeight),
					   QString::number(screenGeometry.x()), QString::number(screenGeometry.y()));
		out.push_back(std::make_pair(str, -1));
	}
	const QList<ObsAndroidExternalDisplay> extDisplays = obsAndroidExternalDisplays();
	for (const auto &ext : extDisplays) {
		QString str = QString("%1 (HDMI/DP): %2x%3")
				      .arg(ext.name, QString::number(ext.width), QString::number(ext.height));
		out.push_back(std::make_pair(str, ext.displayId));
	}
	return out;
}

int OBSBasic::ExtractAndroidProjectorDisplayId(QObject *actionSender)
{
	if (!actionSender)
		return -1;
	const QVariant dispProp = actionSender->property("androidDisplayId");
	return dispProp.isValid() ? dispProp.toInt() : -1;
}
#endif

OBSProjector *OBSBasic::OpenProjector(obs_source_t *source, int monitor, ProjectorType type, int androidDisplayId)
{
	/* seriously?  10 monitors? */
	int totalScreens = static_cast<int>(QGuiApplication::screens().size());
#ifdef __ANDROID__
	int targetAndroidDisplayId = -1;
	const QList<ObsAndroidExternalDisplay> extDisplays = obsAndroidExternalDisplays();
	if (androidDisplayId >= 0) {
		for (const auto &ext : extDisplays) {
			if (ext.displayId == androidDisplayId) {
				targetAndroidDisplayId = ext.displayId;
				break;
			}
		}
		if (targetAndroidDisplayId < 0) {
			return nullptr;
		}
	} else {
		if (monitor < -1) {
			return nullptr;
		}
		totalScreens = 1 + static_cast<int>(extDisplays.size());
		if (monitor > 9 || monitor > totalScreens - 1) {
			return nullptr;
		}
		if (monitor >= 1) {
			targetAndroidDisplayId = extDisplays[monitor - 1].displayId;
		}
	}
#else
	Q_UNUSED(androidDisplayId);
	if (monitor > 9 || monitor > totalScreens - 1) {
		return nullptr;
	}
#endif

	bool closeProjectors = config_get_bool(App()->GetUserConfig(), "BasicWindow", "CloseExistingProjectors");

#ifdef __ANDROID__
	if (closeProjectors && (targetAndroidDisplayId >= 0 || monitor > -1)) {
		for (size_t i = projectors.size(); i > 0; i--) {
			size_t idx = i - 1;
			if (targetAndroidDisplayId >= 0) {
				if (projectors[idx]->GetAndroidDisplayId() == targetAndroidDisplayId) {
					DeleteProjector(projectors[idx]);
				}
			} else if (projectors[idx]->GetAndroidDisplayId() < 0 &&
				   projectors[idx]->GetMonitor() == monitor) {
				DeleteProjector(projectors[idx]);
			}
		}
	}

	OBSProjector *projector = new OBSProjector(nullptr, source, monitor, type, targetAndroidDisplayId);
#else
	if (closeProjectors && monitor > -1) {
		for (size_t i = projectors.size(); i > 0; i--) {
			size_t idx = i - 1;
			if (projectors[idx]->GetMonitor() == monitor) {
				DeleteProjector(projectors[idx]);
			}
		}
	}

	OBSProjector *projector = new OBSProjector(nullptr, source, monitor, type, androidDisplayId);
#endif

	projectors.emplace_back(projector);

	return projector;
}

void OBSBasic::OpenPreviewProjector()
{
	int monitor = sender()->property("monitor").toInt();
#ifdef __ANDROID__
	OpenProjector(nullptr, monitor, ProjectorType::Preview, ExtractAndroidProjectorDisplayId(sender()));
#else
	OpenProjector(nullptr, monitor, ProjectorType::Preview);
#endif
}

void OBSBasic::OpenSourceProjector()
{
	int monitor = sender()->property("monitor").toInt();
	OBSSceneItem item = GetCurrentSceneItem();
	if (!item) {
		return;
	}

#ifdef __ANDROID__
	OpenProjector(obs_sceneitem_get_source(item), monitor, ProjectorType::Source,
		      ExtractAndroidProjectorDisplayId(sender()));
#else
	OpenProjector(obs_sceneitem_get_source(item), monitor, ProjectorType::Source);
#endif
}

void OBSBasic::OpenMultiviewProjector()
{
	int monitor = sender()->property("monitor").toInt();
#ifdef __ANDROID__
	OpenProjector(nullptr, monitor, ProjectorType::Multiview, ExtractAndroidProjectorDisplayId(sender()));
#else
	OpenProjector(nullptr, monitor, ProjectorType::Multiview);
#endif
}

void OBSBasic::OpenSceneProjector()
{
	int monitor = sender()->property("monitor").toInt();
	OBSScene scene = GetCurrentScene();
	if (!scene) {
		return;
	}

#ifdef __ANDROID__
	OpenProjector(obs_scene_get_source(scene), monitor, ProjectorType::Scene,
		      ExtractAndroidProjectorDisplayId(sender()));
#else
	OpenProjector(obs_scene_get_source(scene), monitor, ProjectorType::Scene);
#endif
}

void OBSBasic::OpenPreviewWindow()
{
	OpenProjector(nullptr, -1, ProjectorType::Preview);
}

void OBSBasic::OpenSourceWindow()
{
	OBSSceneItem item = GetCurrentSceneItem();
	if (!item) {
		return;
	}

	OBSSource source = obs_sceneitem_get_source(item);

	OpenProjector(obs_sceneitem_get_source(item), -1, ProjectorType::Source);
}

void OBSBasic::OpenSceneWindow()
{
	OBSScene scene = GetCurrentScene();
	if (!scene) {
		return;
	}

	OBSSource source = obs_scene_get_source(scene);

	OpenProjector(obs_scene_get_source(scene), -1, ProjectorType::Scene);
}

void OBSBasic::OpenSavedProjector(SavedProjectorInfo *info)
{
	if (info) {
		int resolvedAndroidDisplayId = -1;
#ifdef __ANDROID__
		if (info->restoredFromSaved &&
		    (info->monitor >= 1 || info->androidDisplayId >= 0 || !info->androidDisplayName.empty())) {
			const QList<ObsAndroidExternalDisplay> extDisplays = obsAndroidExternalDisplays();
			const QString savedName = QString::fromUtf8(info->androidDisplayName.c_str());
			if (info->androidDisplayId >= 0) {
				for (const auto &ext : extDisplays) {
					if (ext.displayId == info->androidDisplayId &&
					    (savedName.isEmpty() || ext.name == savedName)) {
						resolvedAndroidDisplayId = ext.displayId;
						break;
					}
				}
			}
			if (resolvedAndroidDisplayId < 0 && !savedName.isEmpty()) {
				int matchedId = -1;
				int matchCount = 0;
				for (const auto &ext : extDisplays) {
					if (ext.name == savedName) {
						matchedId = ext.displayId;
						matchCount++;
					}
				}
				if (matchCount == 1) {
					resolvedAndroidDisplayId = matchedId;
				}
			}
			if (resolvedAndroidDisplayId < 0) {
				/* External display identity unavailable or ambiguous; skip restoring. */
				return;
			}
		} else if (!info->restoredFromSaved && info->androidDisplayId >= 0) {
			resolvedAndroidDisplayId = info->androidDisplayId;
		}
#endif
		OBSProjector *projector = nullptr;
		switch (info->type) {
		case ProjectorType::Source:
		case ProjectorType::Scene: {
			OBSSourceAutoRelease source = obs_get_source_by_name(info->name.c_str());
			if (!source) {
				return;
			}

			projector = OpenProjector(source, info->monitor, info->type, resolvedAndroidDisplayId);
			break;
		}
		default: {
			projector = OpenProjector(nullptr, info->monitor, info->type, resolvedAndroidDisplayId);
			break;
		}
		}

		if (projector && !info->geometry.empty() && info->monitor < 0) {
			QByteArray byteArray = QByteArray::fromBase64(QByteArray(info->geometry.c_str()));
			projector->restoreGeometry(byteArray);

			if (!WindowPositionValid(projector->normalGeometry())) {
				QRect rect = QGuiApplication::primaryScreen()->geometry();
				projector->setGeometry(
					QStyle::alignedRect(Qt::LeftToRight, Qt::AlignCenter, size(), rect));
			}

			if (info->alwaysOnTopOverridden) {
				projector->SetIsAlwaysOnTop(info->alwaysOnTop, true);
			}
		}
	}
}

void OBSBasic::openMultiviewWindow()
{
	OpenProjector(nullptr, -1, ProjectorType::Multiview);
}
