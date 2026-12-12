/* SPDX-License-Identifier: GPL-2.0-or-later */
#pragma once

#ifdef __ANDROID__

#include <QMargins>
#include <QRect>
#include <QSize>
#include "android-layout-policy.hpp"

class QScreen;
class QWidget;
class QWindow;

QMargins obsAndroidWindowSafeMargins(const QWindow *wh, const QScreen *fallbackScreen = nullptr);
QMargins obsAndroidWindowSafeMargins(const QWidget *w);

QRect androidAvailableWindowRect(const QWidget *w);
QRect androidAvailablePopupRect(const QWidget *popup, const QWidget *anchor = nullptr, int paddingPx = 0);

/* 把顶层窗口缩进屏幕可用区并居中。
 *
 * 两个调用时机，逻辑同一份：
 *
 *   1. **show_sys() 之前**（OBSAndroidInput 在全局 QEvent::Polish 阶段统一调用）——
 *      窗口第一次出现就是最终尺寸，避免按 .ui 设计尺寸先大后小闪一下。
 *
 *   2. **show() 之后**（OBSAndroidInput 在 QEvent::Show 后的 singleShot(0) 兜底）——
 *      尺寸已经合适时直接早退（resized=false），不产生任何可见动作；若控件树在
 *      显示过程中动态撑大，则兜底压缩并记下日志。
 *
 * 返回是否真的动过，以及期望/实际尺寸，供调用方打日志用。 */
struct AndroidFitResult {
	bool resized = false;
	QRect avail; /* 屏幕可用区（已扣掉状态栏等 inset） */
	QSize before;
	QSize target; /* 期望尺寸 */
	QSize actual; /* 实际尺寸：被最小尺寸挡住时会不等于 target */
};

AndroidFitResult androidFitTopLevelToScreen(QWidget *w);

/* 紧凑窗口的内嵌预览按可用高取 1/5，夹在 [60, 120]；宽大窗口保留 150。
 *
 * 不能写死 80 —— 那是按 393 高的手机挑的：在 800 高的平板上只占 10%，
 * 白白浪费；在 288 高的矮屏上又占 28%，属性区就没地方了。
 * 拿不到屏幕信息时退回 80（原来的经验值）。 */
int androidPreviewMinHeight(const QWidget *w);

#endif
