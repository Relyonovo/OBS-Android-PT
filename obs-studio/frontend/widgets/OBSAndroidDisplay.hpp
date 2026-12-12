/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef __ANDROID__
#include <QJniObject>
#include <QList>
#include <QSize>
#include <QString>
#include <QtGlobal>

#include <functional>

class QObject;
class QWindow;

struct ObsAndroidExternalDisplay {
	int displayId = -1;
	QString name;
	int width = 0;
	int height = 0;
};

QList<ObsAndroidExternalDisplay> obsAndroidExternalDisplays();

// Hosts one OBS display inside the native view of its Qt widget, or on an external Presentation display.
class OBSAndroidDisplay {
public:
	OBSAndroidDisplay(QObject *context, std::function<void()> changed);
	~OBSAndroidDisplay();

	bool attach(QWindow *window);
	bool attachExternalDisplay(int displayId, std::function<void()> onDismissed);
	void *acquireWindow() const;
	QSize surfaceSize() const { return externalSize; }
	bool isExternalDisplay() const { return externalMode; }
	void surfaceChanged(const QJniObject &surface, int generation, QSize size = {});
	void dismissed();

private:
	qint64 id;
	std::function<void()> changed;
	std::function<void()> dismissedCallback;
	QJniObject host;
	QJniObject parent;
	QJniObject surface;
	QSize externalSize;
	bool externalMode = false;
};

void obsAndroidDisplayLog(const char *fmt, ...);
#endif
