/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifdef __ANDROID__

#include "android-window-fit.hpp"
#include "AndroidJniContext.hpp"

#include <QApplication>
#include <QGuiApplication>
#include <QJniEnvironment>
#include <QJniObject>
#include <QMainWindow>
#include <QPoint>
#include <QScreen>
#include <QWidget>
#include <QWindow>
#include <QtGlobal>
#include <QtMath>

namespace {

bool queryJniSafeMargins(const QWindow *wh, qreal dpr, QMargins &outMargins)
{
	const QJniObject activity = obsAndroidActivity();
	if (!activity.isValid())
		return false;

	jobject viewObj = (wh && wh->handle()) ? reinterpret_cast<jobject>(wh->winId()) : nullptr;
	const QJniObject result = QJniObject::callStaticObjectMethod(
		"com/obsproject/studio/ObsWindowInsetsHost", "getSafeInsetsPx",
		"(Landroid/app/Activity;Landroid/view/View;)[I", activity.object(), viewObj);
	if (!result.isValid())
		return false;

	QJniEnvironment env;
	const auto arr = result.object<jintArray>();
	if (!arr || env->GetArrayLength(arr) < 4)
		return false;

	jint px[4] = {0, 0, 0, 0};
	env->GetIntArrayRegion(arr, 0, 4, px);
	const auto toLogical = [dpr](jint val) -> int {
		return val > 0 ? static_cast<int>(qCeil(val / dpr)) : 0;
	};
	outMargins = QMargins(toLogical(px[0]), toLogical(px[1]), toLogical(px[2]), toLogical(px[3]));
	return true;
}

QMargins mergeMaxMargins(const QMargins &a, const QMargins &b)
{
	return QMargins(qMax(a.left(), b.left()), qMax(a.top(), b.top()),
			qMax(a.right(), b.right()), qMax(a.bottom(), b.bottom()));
}

QRect applySafeRect(const QRect &screenAvail, const QRect &hostRect, const QMargins &safe,
		    bool intersectHostMargins, int paddingPx = 0)
{
	QRect available = screenAvail;
	if (intersectHostMargins) {
		if (!hostRect.isEmpty())
			available = available.intersected(hostRect.marginsRemoved(safe));
		else
			available = available.marginsRemoved(safe);
	} else {
		if (!hostRect.isEmpty()) {
			const QRect intersection = available.intersected(hostRect);
			if (!intersection.isEmpty())
				available = intersection;
		}
		if (!safe.isNull()) {
			const QRect safeRect = available.marginsRemoved(safe);
			if (!safeRect.isEmpty())
				available = safeRect;
		}
	}
	if (paddingPx > 0)
		available = available.marginsRemoved(QMargins(paddingPx, paddingPx, paddingPx, paddingPx));
	return available;
}

} // namespace

QMargins obsAndroidWindowSafeMargins(const QWindow *wh, const QScreen *fallbackScreen)
{
	const QMargins qtMargins = wh ? wh->safeAreaMargins() : QMargins();
	const qreal dpr = wh ? wh->devicePixelRatio()
			     : (fallbackScreen ? fallbackScreen->devicePixelRatio() : 1.0);
	if (dpr <= 0.0)
		return qtMargins;

	QMargins jniMargins;
	if (!queryJniSafeMargins(wh, dpr, jniMargins))
		return qtMargins;

	return mergeMaxMargins(qtMargins, jniMargins);
}

QMargins obsAndroidWindowSafeMargins(const QWidget *w)
{
	const QWidget *top = w ? w->window() : nullptr;
	return obsAndroidWindowSafeMargins(top ? top->windowHandle() : nullptr,
					   top ? top->screen() : nullptr);
}

QRect androidAvailableWindowRect(const QWidget *w)
{
	const QScreen *scr = w ? w->screen() : nullptr;
	if (!scr)
		return {};
	// Dialogs must also fit the current app window in Android multi-window
	// mode. QScreen alone may still describe the complete tablet display.
	const QWidget *parent = w->parentWidget();
	const QWidget *host = parent ? parent->window() : nullptr;
	if (!host || host == w) {
		if (QWidget *active = QApplication::activeWindow(); active && active != w) {
			host = active->window();
		} else {
			for (QWidget *top : QApplication::topLevelWidgets()) {
				if (top && top != w && top->isVisible() && qobject_cast<QMainWindow *>(top)) {
					host = top;
					break;
				}
			}
		}
	}
	const QRect hostRect = (host && host->isVisible()) ? QRect(host->mapToGlobal(QPoint()), host->size()) : QRect();
	const QMargins safe = host ? obsAndroidWindowSafeMargins(host)
				   : obsAndroidWindowSafeMargins(nullptr, scr);
	return applySafeRect(scr->availableGeometry(), hostRect, safe, false);
}

QRect androidAvailablePopupRect(const QWidget *popup, const QWidget *anchor, int paddingPx)
{
	if (!popup)
		return {};
	const QWidget *ref = anchor ? anchor : popup;
	const QScreen *scr = ref->screen() ? ref->screen()
					   : (ref->window() ? ref->window()->screen() : QGuiApplication::primaryScreen());
	if (!scr)
		return {};

	const QWindow *host = nullptr;
	if (anchor && anchor->window())
		host = anchor->window()->windowHandle();
	else if (popup->windowHandle() && popup->windowHandle()->transientParent())
		host = popup->windowHandle()->transientParent();
	else if (QWidget *active = QApplication::activeWindow())
		host = active->windowHandle();

	while (host && host->transientParent())
		host = host->transientParent();

	const QRect hostRect = host ? host->geometry() : QRect();
	const QMargins safe = obsAndroidWindowSafeMargins(host, scr);
	return applySafeRect(scr->availableGeometry(), hostRect, safe, true, paddingPx);
}

AndroidFitResult androidFitTopLevelToScreen(QWidget *w)
{
	AndroidFitResult r;

	if (!w || !w->isWindow())
		return r;

	/* 弹层/工具提示/正在拖动的 dock 不参与：弹层位置由 Qt 相对锚点算，dock 由 QMainWindowLayout 管理。 */
	const Qt::WindowFlags flags = w->windowFlags();
	if (flags.testFlag(Qt::Popup) || flags.testFlag(Qt::ToolTip) || w->inherits("QDockWidget") ||
	    w->inherits("QDockWidgetGroupWindow"))
		return r;

	const QScreen *scr = w->screen();
	if (!scr)
		return r;

	const QRect avail = androidAvailableWindowRect(w);
	if (avail.isEmpty())
		return r;
	const int margin = 8;
	const QSize maxSize(OBSAndroidLayout::fitLimit(avail.width(), margin),
			    OBSAndroidLayout::fitLimit(avail.height(), margin));

	const QSize before = w->size();
	r.avail = avail;
	r.before = before;

	/* 满屏窗口（投影仪 / Multiview / 主窗）不要压：它们本来就该铺满，压到 avail-16
	 * 再居中的话四周会留一圈黑边。但插件 QDialog（如 obs-websocket SettingsDialog、
	 * frontend-tools OutputTimer）在 Android QPA 下若未预先 resize，会被系统拉伸成整屏
	 * 尺寸，必须按 sizeHint 收缩回可用区并居中，不能被此处的整屏豁免放过。 */
	const bool isDialog = w->inherits("QDialog");
	if (w->isFullScreen() || (!isDialog && before == scr->geometry().size()))
		return r;

	const QSize scrSize = scr->geometry().size();
	const QSize qpaStretched(qMin(scrSize.width(), w->maximumWidth()),
				 qMin(scrSize.height(), w->maximumHeight()));
	const bool stretchedByQpa = isDialog && (before == scrSize ||
						 (before == qpaStretched &&
						  (before.width() == scrSize.width() ||
						   before.height() == scrSize.height())));

	QSize target = before;
	if (stretchedByQpa) {
		const QSize hint = w->sizeHint();
		if (hint.isValid())
			target = hint;
	}
	if (target.width() > maxSize.width())
		target.setWidth(maxSize.width());
	if (target.height() > maxSize.height())
		target.setHeight(maxSize.height());

	const bool outOfBounds = isDialog && w->isVisible() && !avail.contains(w->frameGeometry());
	if (target == before && !stretchedByQpa && !outOfBounds)
		return r; /* 本来就装得下且在可用区内，不动 */

	/* 对于有根布局的 QDialog，若 .ui/源码写死了超过屏幕可用区的 minimumSize（如
	 * OAuthLogin 400x400、OBSMissingFiles 700x320、SettingsDialog minW=675），
	 * 先把窗口自身的 minimumSize 压到 maxSize 以内再尝试 resize；若内部控件本身
	 * 仍然撑大，则 after != target，由调用方自动套 QScrollArea。
	 * 无根布局的绝对定位对话框不在此处放宽，由调用方先套 QScrollArea 避免裁切。 */
	if (isDialog && w->layout() != nullptr) {
		const int minW = qMin(w->minimumWidth(), maxSize.width());
		const int minH = qMin(w->minimumHeight(), maxSize.height());
		if (minW != w->minimumWidth() || minH != w->minimumHeight())
			w->setMinimumSize(minW, minH);
	}

	if (target != before)
		w->resize(target);
	const QSize after = w->size();

	/* 装不下时别居中：居中会算出负的 y，标题栏跑出屏外、底部依旧点不到。
	 * 贴左上角至少标题栏和上半部分是可用的。 */
	if (after.width() > avail.width() || after.height() > avail.height())
		w->move(avail.topLeft());
	else
		w->move(avail.center() - QPoint(after.width() / 2, after.height() / 2));

	r.resized = true;
	r.target = target;
	r.actual = after;
	return r;
}

int androidPreviewMinHeight(const QWidget *w)
{
	const QRect available = androidAvailableWindowRect(w);
	const int availH = available.height();
	if (availH <= 0)
		return 80;
	if (!OBSAndroidLayout::compact(available.width(), availH))
		return 150;
	return qBound(60, availH / 5, 120);
}

#endif
