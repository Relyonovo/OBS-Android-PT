/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef __ANDROID__
#include <QString>

class QMenu;
class QWidget;

void obsAndroidNdiInitOutputMenu(QWidget *parent, QMenu *toolsMenu);
void obsAndroidNdiShutdownOutput();
#endif
