/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "auto-scene-switcher.hpp"

#include <QGuiApplication>

void GetWindowList(std::vector<std::string> &windows)
{
	windows.clear();
	windows.emplace_back("OBS Studio");
}

void GetCurrentWindowTitle(std::string &title)
{
	if (QGuiApplication::applicationState() == Qt::ApplicationActive) {
		title = "OBS Studio";
	} else {
		title.clear();
	}
}

void CleanupSceneSwitcher() {}
