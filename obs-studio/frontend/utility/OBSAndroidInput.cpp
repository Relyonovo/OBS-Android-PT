/* SPDX-License-Identifier: GPL-2.0-or-later */

#include "OBSAndroidInput.hpp"

#include <OBSApp.hpp>
#include <utility/android-window-fit.hpp>
#include <widgets/OBSAndroidDisplay.hpp>
#include <util/base.h>

#include <QAbstractItemView>
#include <QAbstractScrollArea>
#include <QAbstractSlider>
#include <QAbstractSpinBox>
#include <QApplication>
#include <QComboBox>
#include <QContextMenuEvent>
#include <QCoreApplication>
#include <QCursor>
#include <QDialog>
#include <QDialogButtonBox>
#include <QElapsedTimer>
#include <QFormLayout>
#include <QGestureEvent>
#include <QGridLayout>
#include <QGuiApplication>
#include <QInputMethod>
#include <QKeyEvent>
#include <QLayout>
#include <QLineEdit>
#include <QMenu>
#include <QMouseEvent>
#include <QPlainTextEdit>
#include <QPointer>
#include <QScreen>
#include <QScrollArea>
#include <QScopedValueRollback>
#include <QScrollBar>
#include <QScroller>
#include <QScrollerProperties>
#include <QSizeGrip>
#include <QSlider>
#include <QStyle>
#include <QTextEdit>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>
#include <QWindow>

#include <algorithm>
#include <cmath>
#include <memory>
/* Android 上把长按转换成 Qt 上下文菜单事件，把独立窗口的返回键转换成 Escape。 */
/* 把顶层窗口压进屏幕可用区（全局兜底）。
 *
 * OBS 的对话框尺寸按桌面设计，手机横屏可用区更小，底部按钮和右侧内容会落在屏外、点不到。
 * 这里改成全局兜底：任何顶层窗口显示后，只要比可用区大就压到可用区并居中。
 * 覆盖全部对话框，以后新增的也自动受益。
 *
 * 两个注意点：
 * 1) 用 singleShot(0) 延迟一拍，不在 Show 里同步 resize —— Show 那一刻布局还没跑完，
 *    此时 size() 还是 .ui 里的设计尺寸，改完会被随后的布局覆盖。
 * 2) resize() 受控件最小尺寸约束（minimumSize / 布局的 minimumSizeHint）。
 *    压不下去时"实际"会大于"目标"——日志里两个数都打出来，一眼能看出是不是被挡住了。
 *    那种情况需要单独处理（内部套 QScrollArea，或放宽布局约束）。 */
static QScroller *flickScrollerForArea(QAbstractScrollArea *area);

static QSize layoutlessDialogContentSize(const QDialog *dlg)
{
	if (!dlg)
		return {};
	const QList<QWidget *> children = dlg->findChildren<QWidget *>(Qt::FindDirectChildrenOnly);
	if (children.isEmpty())
		return {};
	QRect bounds;
	for (const QWidget *cw : children) {
		if (!cw || cw->isWindow())
			continue;
		const QRect g = cw->geometry();
		if (g.isValid())
			bounds = bounds.isEmpty() ? g : bounds.united(g);
	}
	if (bounds.isEmpty())
		return dlg->size();
	const int padX = qMax(0, bounds.left());
	const int padY = qMax(0, bounds.top());
	return QSize(qMax(dlg->width(), bounds.right() + padX + 1),
		     qMax(dlg->height(), bounds.bottom() + padY + 1));
}

static bool wrapOversizedDialogInScrollArea(QWidget *w)
{
	auto *dlg = qobject_cast<QDialog *>(w);
	if (!dlg || dlg->property("_obsAndroidScrollWrapped").toBool())
		return false;

	QLayout *oldLayout = dlg->layout();
	const bool dlgVisible = dlg->isVisible();
	QWidget *container = new QWidget();
	QDialogButtonBox *pinnedButtons = nullptr;
	bool resizableContent = true;

	auto reparentPreservingVisibility = [dlgVisible](QWidget *cw, QWidget *newParent) {
		if (!cw)
			return;
		const bool keepVisible = !cw->isHidden();
		cw->setParent(newParent);
		if (keepVisible && dlgVisible)
			cw->show();
	};
	auto reparentItemPreservingVisibility = [&](auto &&self, QLayoutItem *it, QWidget *newParent) -> void {
		if (!it)
			return;
		if (QWidget *cw = it->widget()) {
			reparentPreservingVisibility(cw, newParent);
		} else if (QLayout *sub = it->layout()) {
			for (int i = 0; i < sub->count(); ++i)
				self(self, sub->itemAt(i), newParent);
		}
	};

	if (!oldLayout) {
		/* 无根布局的绝对定位对话框（例如 obs-websocket 的 ConnectInfo）：
		 * 将所有直接子控件按原坐标迁入固定尺寸容器并套入 QScrollArea，
		 * 避免压小窗口时直接裁切内容或因无滚动区而溢出屏幕不可操作。 */
		const QList<QWidget *> children = dlg->findChildren<QWidget *>(Qt::FindDirectChildrenOnly);
		QList<QWidget *> movable;
		for (QWidget *cw : children) {
			if (cw && !cw->isWindow() && !qobject_cast<QSizeGrip *>(cw))
				movable.push_back(cw);
		}
		if (movable.isEmpty()) {
			delete container;
			return false;
		}
		const QSize contentSize = layoutlessDialogContentSize(dlg);
		container->setFixedSize(contentSize);
		for (QWidget *cw : movable) {
			const QRect geo = cw->geometry();
			reparentPreservingVisibility(cw, container);
			cw->setGeometry(geo);
		}
		resizableContent = false;
	} else if (auto *oldGrid = qobject_cast<QGridLayout *>(oldLayout)) {
		struct GridEntry {
			QLayoutItem *item;
			int r, c, rs, cs;
		};
		QList<GridEntry> entries;
		while (oldGrid->count() > 0) {
			int r = 0, c = 0, rs = 1, cs = 1;
			oldGrid->getItemPosition(0, &r, &c, &rs, &cs);
			QLayoutItem *it = oldGrid->takeAt(0);
			if (!it)
				continue;
			if (!pinnedButtons) {
				if (auto *bb = qobject_cast<QDialogButtonBox *>(it->widget())) {
					pinnedButtons = bb;
					delete it;
					continue;
				}
			}
			entries.push_back({it, r, c, rs, cs});
		}
		auto *newGrid = new QGridLayout(container);
		newGrid->setContentsMargins(oldGrid->contentsMargins());
		newGrid->setHorizontalSpacing(oldGrid->horizontalSpacing());
		newGrid->setVerticalSpacing(oldGrid->verticalSpacing());
		for (const auto &e : entries) {
			reparentItemPreservingVisibility(reparentItemPreservingVisibility, e.item, container);
			if (QLayout *sub = e.item->layout()) {
				sub->setParent(nullptr);
				newGrid->addLayout(sub, e.r, e.c, e.rs, e.cs, e.item->alignment());
			} else {
				newGrid->addItem(e.item, e.r, e.c, e.rs, e.cs, e.item->alignment());
			}
		}
		delete oldLayout;
	} else if (auto *oldForm = qobject_cast<QFormLayout *>(oldLayout)) {
		struct FormRow {
			QLayoutItem *label = nullptr;
			QLayoutItem *field = nullptr;
			QLayoutItem *spanning = nullptr;
		};
		QList<FormRow> rows;
		const int rowCount = oldForm->rowCount();
		rows.reserve(rowCount);
		for (int row = 0; row < rowCount; ++row) {
			QFormLayout::TakeRowResult taken = oldForm->takeRow(0);
			if (!pinnedButtons && taken.labelItem && !taken.fieldItem) {
				if (auto *bb = qobject_cast<QDialogButtonBox *>(taken.labelItem->widget())) {
					pinnedButtons = bb;
					delete taken.labelItem;
					continue;
				}
			}
			if (!pinnedButtons && !taken.labelItem && taken.fieldItem) {
				if (auto *bb = qobject_cast<QDialogButtonBox *>(taken.fieldItem->widget())) {
					pinnedButtons = bb;
					delete taken.fieldItem;
					continue;
				}
			}
			FormRow fr;
			if (taken.labelItem && !taken.fieldItem)
				fr.spanning = taken.labelItem;
			else {
				fr.label = taken.labelItem;
				fr.field = taken.fieldItem;
			}
			rows.push_back(fr);
		}
		auto *newForm = new QFormLayout(container);
		newForm->setContentsMargins(oldForm->contentsMargins());
		newForm->setHorizontalSpacing(oldForm->horizontalSpacing());
		newForm->setVerticalSpacing(oldForm->verticalSpacing());
		newForm->setRowWrapPolicy(oldForm->rowWrapPolicy());
		newForm->setFieldGrowthPolicy(oldForm->fieldGrowthPolicy());
		newForm->setFormAlignment(oldForm->formAlignment());
		newForm->setLabelAlignment(oldForm->labelAlignment());
		auto addFormItem = [&](int row, QFormLayout::ItemRole role, QLayoutItem *it) {
			if (!it)
				return;
			reparentItemPreservingVisibility(reparentItemPreservingVisibility, it, container);
			if (QLayout *sub = it->layout()) {
				sub->setParent(nullptr);
				newForm->setLayout(row, role, sub);
			} else {
				newForm->setItem(row, role, it);
			}
		};
		for (int r = 0; r < rows.size(); ++r) {
			if (rows[r].spanning) {
				addFormItem(r, QFormLayout::SpanningRole, rows[r].spanning);
			} else {
				addFormItem(r, QFormLayout::LabelRole, rows[r].label);
				addFormItem(r, QFormLayout::FieldRole, rows[r].field);
			}
		}
		delete oldLayout;
	} else {
		auto *oldBox = qobject_cast<QBoxLayout *>(oldLayout);
		auto *newBox = new QBoxLayout(oldBox ? oldBox->direction() : QBoxLayout::TopToBottom, container);
		newBox->setContentsMargins(oldLayout->contentsMargins());
		newBox->setSpacing(oldLayout->spacing());
		while (oldLayout->count() > 0) {
			const int stretch = oldBox ? oldBox->stretch(0) : 0;
			QLayoutItem *it = oldLayout->takeAt(0);
			if (!it)
				continue;
			if (!pinnedButtons) {
				if (auto *bb = qobject_cast<QDialogButtonBox *>(it->widget())) {
					pinnedButtons = bb;
					delete it;
					continue;
				}
			}
			reparentItemPreservingVisibility(reparentItemPreservingVisibility, it, container);
			if (QLayout *sub = it->layout()) {
				sub->setParent(nullptr);
				newBox->addLayout(sub, stretch);
			} else {
				newBox->addItem(it);
				if (stretch > 0)
					newBox->setStretch(newBox->count() - 1, stretch);
			}
		}
		delete oldLayout;
	}

	dlg->setProperty("_obsAndroidScrollWrapped", true);

	QScrollArea *scroll = new QScrollArea(dlg);
	scroll->setWidgetResizable(resizableContent);
	scroll->setFrameShape(QFrame::NoFrame);
	if (!resizableContent)
		scroll->setAlignment(Qt::AlignHCenter | Qt::AlignTop);
	scroll->setWidget(container);
	flickScrollerForArea(scroll);

	QVBoxLayout *root = new QVBoxLayout(dlg);
	root->setContentsMargins(0, 0, 0, 0);
	root->setSpacing(0);
	root->addWidget(scroll, 1);
	if (pinnedButtons) {
		reparentPreservingVisibility(pinnedButtons, dlg);
		QVBoxLayout *btnWrap = new QVBoxLayout();
		btnWrap->setContentsMargins(8, 4, 8, 8);
		btnWrap->addWidget(pinnedButtons);
		root->addLayout(btnWrap);
	}
	if (dlgVisible) {
		container->show();
		scroll->show();
	}
	dlg->setMinimumSize(0, 0);
	dlg->setMaximumSize(QWIDGETSIZE_MAX, QWIDGETSIZE_MAX);
	if (!resizableContent) {
		const int sbExtent = dlg->style() ? dlg->style()->pixelMetric(QStyle::PM_ScrollBarExtent, nullptr, scroll)
						  : 16;
		const int pad = qMax(sbExtent + 4, 16);
		if (dlg->width() < container->width() + pad)
			dlg->resize(container->width() + pad, dlg->height());
	}
	return true;
}

static void clampTopLevelToScreen(QWidget *w)
{
	if (!w || w->property("_obsAndroidClamping").toBool())
		return;
	w->setProperty("_obsAndroidClamping", true);
	struct ClampReset {
		QPointer<QWidget> target;
		~ClampReset()
		{
			if (target)
				target->setProperty("_obsAndroidClamping", false);
		}
	} guard{w};

	/* 无根布局的绝对定位 QDialog（如 obs-websocket ConnectInfo）：
	 * 若子控件总尺寸超出屏幕可用区，先套 QScrollArea 再压尺寸，防止直接裁切。 */
	if (auto *dlg = qobject_cast<QDialog *>(w);
	    dlg && !dlg->layout() && !dlg->property("_obsAndroidScrollWrapped").toBool()) {
		const QRect avail = androidAvailableWindowRect(dlg);
		if (!avail.isEmpty()) {
			const int margin = 8;
			const QSize maxSize(OBSAndroidLayout::fitLimit(avail.width(), margin),
					    OBSAndroidLayout::fitLimit(avail.height(), margin));
			const QSize content = layoutlessDialogContentSize(dlg);
			if (content.width() > maxSize.width() || content.height() > maxSize.height())
				wrapOversizedDialogInScrollArea(dlg);
		}
	}

	AndroidFitResult r = androidFitTopLevelToScreen(w);
	if (!r.resized)
		return; /* 尺寸已经合适（或本来就不该压），不产生任何可见动作 */

	if (r.actual != r.target && wrapOversizedDialogInScrollArea(w)) {
		r = androidFitTopLevelToScreen(w);
		obsAndroidDisplayLog("CLAMP-SCROLL-WRAPPED %s -> 目标 %dx%d 实际 %dx%d（可用 %dx%d）",
				     w->metaObject()->className(), r.target.width(), r.target.height(),
				     r.actual.width(), r.actual.height(), r.avail.width(), r.avail.height());
		return;
	}

	/* resize 被挡住，说明这个对话框还带着"桌面尺寸假设"（.ui 里写死的 minimumSize
	 * 或某个子控件的 minimumHeight），需要在它的构造函数里放宽 —— 见
	 * OBSBasicSourceSelect / OBSBasicSettings 的 #ifdef __ANDROID__ 块。
	 *
	 * 常见三类来源：
	 *   ① .ui 里写死 minimumHeight；
	 *   ② 布局首次 show 时把窗口自己的 minimumSize 设成布局最小尺寸
	 *      （QLayout 默认 SetDefaultConstraint），QWidget::resize() 被它夹住；
	 *   ③ QLayout 算最小尺寸走 qSmartMinSize()（qlayoutengine.cpp:321-333）：
	 *      sizePolicy 没有 ShrinkFlag 时取 max(sizeHint, minimumSizeHint)。
	 * ②③ 都能用"在源码里放宽最小尺寸"绕开，不需要去碰这些机制。 */
	if (r.actual != r.target) {
		/* 诊断：找出最占高度的那个子控件，够定位了（不再排前 5 名）。 */
		QString worst;
		int worstH = 0;
		for (QWidget *c : w->findChildren<QWidget *>()) {
			const int h = c->minimumSizeHint().height();
			if (h > worstH) {
				worstH = h;
				worst = QStringLiteral("%1/%2 minH=%3 sizeHint=%4")
						.arg(QString::fromLatin1(c->metaObject()->className()),
						     c->objectName())
						.arg(c->minimumHeight())
						.arg(c->sizeHint().height());
			}
		}

		/* 这里**故意不再硬压**。用 setMinimumSize(0,0)+SetNoConstraint 把窗口
		 * 强行缩到目标尺寸，会造出"窗口比内容小"的不一致状态：布局仍按原来的最小
		 * 尺寸摆放子控件，控件被裁在窗口外，列表的滚动和命中判定都会出错。
		 *
		 * 正确做法是在对话框自己的构造函数里放宽最小尺寸，参考
		 * OBSBasicSourceSelect / OBSBasicSettings 里的 #ifdef __ANDROID__ 块。
		 * 下面这行就是待办清单：出现了就说明该对话框还没做源码级修复。 */
		obsAndroidDisplayLog(
			"CLAMP-BLOCKED %s：目标 %dx%d 实际 %dx%d；最占高度=%s —— 该对话框需要在源码里放宽最小尺寸",
			w->metaObject()->className(), r.target.width(), r.target.height(), r.actual.width(),
			r.actual.height(), worst.toUtf8().constData());
	}

	obsAndroidDisplayLog("CLAMP %s %dx%d -> 目标 %dx%d 实际 %dx%d（可用 %dx%d）", w->metaObject()->className(),
			     r.before.width(), r.before.height(), r.target.width(), r.target.height(),
			     r.actual.width(), r.actual.height(), r.avail.width(), r.avail.height());
}

/* 为滚动区启用单指触摸滑动（QScroller + AndroidTouchScrollGuard）。
 *
 * 不直接挂 QScroller::grabGesture(LeftMouseButtonGesture) + MousePressEventDelay：
 *   Qt 6 内置单例 PressDelayHandler::sendingEvent 在派发单击触发的模态循环
 *   （例如点控制按钮里的“设置”进入 OBSBasicSettings::exec()）期间全程保持 true，
 *   会导致弹窗内的所有 QScroller 被全局 shouldEventBeIgnored() 吞掉而无法滑动。
 *   改为仅配置 QScroller 实例，统一由 AndroidTouchScrollGuard 负责 150ms 延迟按下、
 *   拖拽防误触、以及 QSlider 垂直/水平方向分流；同时关闭越界回弹移位。 */
static bool canScrollAxis(const QScrollBar *bar)
{
	return bar && bar->maximum() > bar->minimum();
}

static bool canScrollAreaAnyDirection(const QAbstractScrollArea *area)
{
	return area && (canScrollAxis(area->horizontalScrollBar()) || canScrollAxis(area->verticalScrollBar()));
}

static const QComboBox *comboBoxForPopup(const QWidget *popup)
{
	if (!popup || popup->windowType() != Qt::Popup)
		return nullptr;
	const auto *combo = qobject_cast<const QComboBox *>(popup->parentWidget());
	return combo && combo->view()->window() == popup ? combo : nullptr;
}

static bool isAndroidScrollTargetAllowed(const QWidget *area)
{
	if (!area)
		return false;
	if (const auto *itemView = qobject_cast<const QAbstractItemView *>(area)) {
		// Preserve single-finger drag-and-drop reordering in lists like Scenes and Sources.
		if (itemView->dragEnabled() && itemView->dragDropMode() != QAbstractItemView::NoDragDrop)
			return false;
	}
	const QWidget *win = area->window();
	if (!win)
		return true;
	if (win->windowType() == Qt::ToolTip || win->inherits("QDockWidgetGroupWindow"))
		return false;
	if (win->windowType() == Qt::Popup)
		return comboBoxForPopup(win) != nullptr;
	return true;
}

static QScroller *flickScrollerForArea(QAbstractScrollArea *area)
{
	if (!isAndroidScrollTargetAllowed(area))
		return nullptr;

	QWidget *vp = area->viewport();
	if (!vp)
		return nullptr;
	if (QScroller::hasScroller(vp))
		return QScroller::scroller(vp);

	if (auto *itemView = qobject_cast<QAbstractItemView *>(area)) {
		itemView->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
		itemView->setHorizontalScrollMode(QAbstractItemView::ScrollPerPixel);
	}

	QScroller *scroller = QScroller::scroller(vp);
	if (!scroller)
		return nullptr;
	QScrollerProperties props = scroller->scrollerProperties();
	props.setScrollMetric(QScrollerProperties::DragStartDistance, 0.002);
	props.setScrollMetric(QScrollerProperties::MousePressEventDelay, 0.0);
	props.setScrollMetric(QScrollerProperties::HorizontalOvershootPolicy, QScrollerProperties::OvershootAlwaysOff);
	props.setScrollMetric(QScrollerProperties::VerticalOvershootPolicy, QScrollerProperties::OvershootAlwaysOff);
	scroller->setScrollerProperties(props);
	return scroller;
}

static void fitPopupToSafeArea(QWidget *popup, const QWidget *anchor, int paddingPx, bool clampSize)
{
	if (!popup || !popup->isVisible())
		return;
	const QRect available = androidAvailablePopupRect(popup, anchor, paddingPx);
	if (available.isEmpty())
		return;

	QRect geometry = popup->geometry();
	if (clampSize)
		geometry.setSize(geometry.size().boundedTo(available.size()));
	if (geometry.width() <= available.width()) {
		geometry.moveLeft(qBound(available.left(), geometry.left(), available.right() - geometry.width() + 1));
	} else {
		geometry.moveLeft(available.left());
	}
	if (geometry.height() <= available.height()) {
		geometry.moveTop(qBound(available.top(), geometry.top(), available.bottom() - geometry.height() + 1));
	} else {
		geometry.moveTop(available.top());
	}
	if (geometry != popup->geometry())
		popup->setGeometry(geometry);
}

static void fitComboBoxPopup(QWidget *popup, const QComboBox *combo)
{
	fitPopupToSafeArea(popup, combo, 8, true);

	QAbstractItemView *view = combo->view();
	flickScrollerForArea(view);
	view->scrollTo(view->currentIndex());
}

static void fitAndroidPopup(QWidget *pw)
{
	if (!pw || !pw->isVisible())
		return;
	if (const auto *combo = comboBoxForPopup(pw)) {
		fitComboBoxPopup(pw, combo);
	} else if (qobject_cast<QMenu *>(pw)) {
		fitPopupToSafeArea(pw, pw->parentWidget(), 0, false);
	}
}

class AndroidTouchScrollGuard : public QObject {
public:
	static AndroidTouchScrollGuard *&globalSlot()
	{
		static AndroidTouchScrollGuard *guard = nullptr;
		return guard;
	}

	static AndroidTouchScrollGuard *current() { return globalSlot(); }

	bool isCancelRelease(const QEvent *e) const
	{
		return cancelingScroll && e && e->type() == QEvent::MouseButtonRelease;
	}

	explicit AndroidTouchScrollGuard(QObject *parent) : QObject(parent)
	{
		monotonicClock.start();
		holdTimer.setSingleShot(true);
		connect(&holdTimer, &QTimer::timeout, this, [this] {
			if (pendingTarget && qApp)
				promotePendingToWidget(static_cast<QApplication *>(qApp));
		});
	}

	~AndroidTouchScrollGuard() override
	{
		if (globalSlot() == this)
			globalSlot() = nullptr;
	}

	bool beforeNotify(QApplication *app, QObject *receiver, QEvent *e, bool &outResult)
	{
		if (replayingEvent == e)
			return false;

		const QEvent::Type type = e->type();
		if (type == QEvent::ApplicationStateChange) {
			if (QGuiApplication::applicationState() != Qt::ApplicationActive)
				reset();
			return false;
		}
		if (type == QEvent::WindowDeactivate || type == QEvent::Hide) {
			QWidget *trackedWin = activeWindow();
			if (trackedWin && receiver == trackedWin)
				reset();
			return false;
		}
		if (type != QEvent::MouseButtonPress && type != QEvent::MouseButtonDblClick &&
		    type != QEvent::MouseMove && type != QEvent::MouseButtonRelease)
			return false;

		auto *me = static_cast<QMouseEvent *>(e);

		if (type == QEvent::MouseButtonPress || type == QEvent::MouseButtonDblClick)
			return handlePress(me, receiver, outResult);
		if (type == QEvent::MouseMove)
			return handleMove(app, me, outResult);
		return handleRelease(app, receiver, me, outResult);
	}

	void afterNotify(QEvent *e)
	{
		if (replayingEvent == e)
			return;
		if (e->type() == QEvent::MouseButtonRelease) {
			activeHoldTarget.clear();
			postHoldTarget.clear();
			postHoldArea.clear();
			postHoldViewport.clear();
		}
	}

private:
	static constexpr int HOLD_DELAY_MS = 150;
	static constexpr int AXIS_SLOP_LOGICAL_PX = 10;
	static constexpr int POST_HOLD_SLOP_LOGICAL_PX = 18;

	template<typename T> struct ScopedAssign {
		T &slot;
		T prev;
		explicit ScopedAssign(T &s, T v) : slot(s), prev(s) { slot = v; }
		~ScopedAssign() { slot = prev; }
	};

	QWidget *activeWindow() const
	{
		QWidget *w = pendingTarget
				     ? pendingTarget.data()
				     : (postHoldTarget ? postHoldTarget.data()
						       : (activeHoldTarget ? activeHoldTarget.data()
									   : scrollerTarget.data()));
		return w ? w->window() : nullptr;
	}

	static QWidget *findScrollTarget(QWidget *leaf, QAbstractScrollArea **outArea)
	{
		if (outArea)
			*outArea = nullptr;
		if (!leaf)
			return nullptr;
		if (QWidget *pop = QApplication::activePopupWidget(); pop && !pop->isAncestorOf(leaf) && pop != leaf)
			return nullptr;
		for (QWidget *cur = leaf; cur; cur = cur->isWindow() ? nullptr : cur->parentWidget()) {
			auto *area = qobject_cast<QAbstractScrollArea *>(cur->parentWidget());
			if (!area || area->viewport() != cur)
				continue;
			if (!isAndroidScrollTargetAllowed(area))
				return nullptr;
			if (canScrollAreaAnyDirection(area)) {
				if (outArea)
					*outArea = area;
				return cur;
			}
		}
		return nullptr;
	}

	static bool canHoldTransitionToScroll(const QWidget *target, const QAbstractScrollArea *area)
	{
		if (!target || qobject_cast<const QAbstractItemView *>(area))
			return false;
		return !qobject_cast<const QSlider *>(target) && !qobject_cast<const QComboBox *>(target) &&
		       !qobject_cast<const QAbstractSpinBox *>(target) && !qobject_cast<const QLineEdit *>(target) &&
		       !qobject_cast<const QTextEdit *>(target) && !qobject_cast<const QPlainTextEdit *>(target);
	}

	static std::unique_ptr<QMouseEvent> cloneMouseEvent(const QMouseEvent *me)
	{
		return std::unique_ptr<QMouseEvent>(static_cast<QMouseEvent *>(me->clone()));
	}

	void dispatchReplayedEvent(QApplication *app, QWidget *target, QEvent *ev)
	{
		ScopedAssign<QEvent *> scope(replayingEvent, ev);
		app->QApplication::notify(target, ev);
	}

	void clearPending()
	{
		holdTimer.stop();
		heldPress.reset();
		pendingTarget.clear();
		pendingSlider.clear();
		pendingArea.clear();
		pendingViewport.clear();
	}

	bool handlePress(const QMouseEvent *me, QObject *receiver, bool &outResult)
	{
		if (me->button() != Qt::LeftButton)
			return false;
		reset();

		auto *widget = qobject_cast<QWidget *>(receiver);
		if (!widget)
			return false;

		QAbstractScrollArea *area = nullptr;
		QWidget *vp = findScrollTarget(widget, &area);
		if (!area || !vp)
			return false;

		QScroller *scroller = QScroller::hasScroller(vp) ? QScroller::scroller(vp) : nullptr;
		if (scroller && scroller->state() != QScroller::Inactive) {
			const bool consumed = scroller->handleInput(QScroller::InputPress,
								    vp->mapFromGlobal(me->globalPosition()),
								    monotonicClock.elapsed());
			if (consumed && scroller->state() != QScroller::Inactive) {
				scrollerTarget = vp;
				outResult = true;
				return true;
			}
			if (scroller->state() != QScroller::Inactive)
				scroller->stop();
		}

		if (auto *slider = qobject_cast<QSlider *>(widget); slider && slider->isEnabled()) {
			const bool canScrollPerp =
				(slider->orientation() == Qt::Horizontal)
					? canScrollAxis(area->verticalScrollBar())
					: canScrollAxis(area->horizontalScrollBar());
			if (!canScrollPerp) {
				activeHoldTarget = slider;
				return false;
			}
			pendingSlider = slider;
		}

		pendingTarget = widget;
		pendingArea = area;
		pendingViewport = vp;
		pressGlobal = me->globalPosition().toPoint();
		pressGlobalF = me->globalPosition();
		pressElapsedMs = monotonicClock.elapsed();
		heldPress = cloneMouseEvent(me);
		// Keep the press pending in dropdowns so a slow drag cannot start item selection.
		if (!comboBoxForPopup(area->window()))
			holdTimer.start(HOLD_DELAY_MS);
		outResult = true;
		return true;
	}

	bool handleMove(QApplication *app, const QMouseEvent *me, bool &outResult)
	{
		if (activeHoldTarget)
			return false;
		if (scrollerTarget) {
			QScroller::scroller(scrollerTarget)
				->handleInput(QScroller::InputMove,
					      scrollerTarget->mapFromGlobal(me->globalPosition()),
					      monotonicClock.elapsed());
			outResult = true;
			return true;
		}
		if (pendingTarget) {
			if (!pendingViewport || !heldPress) {
				reset();
				return false;
			}
			const QPoint delta = me->globalPosition().toPoint() - pressGlobal;
			const int dx = qAbs(delta.x());
			const int dy = qAbs(delta.y());
			if (dx + dy < AXIS_SLOP_LOGICAL_PX) {
				outResult = true;
				return true;
			}
			if (pendingSlider && pendingSlider->isEnabled()) {
				const bool alongSlider =
					(pendingSlider->orientation() == Qt::Horizontal) ? (dx >= dy) : (dy >= dx);
				if (alongSlider) {
					promotePendingToWidget(app);
					return false;
				}
			}
			if (!promotePendingToScroller(me)) {
				promotePendingToWidget(app);
				return false;
			}
			outResult = true;
			return true;
		}
		if (postHoldTarget) {
			if (!postHoldViewport || !postHoldArea || QApplication::activePopupWidget()) {
				postHoldTarget.clear();
				postHoldArea.clear();
				postHoldViewport.clear();
				return false;
			}
			const QPoint delta = me->globalPosition().toPoint() - pressGlobal;
			if (qAbs(delta.x()) + qAbs(delta.y()) < POST_HOLD_SLOP_LOGICAL_PX)
				return false;
			if (promotePostHoldToScroller(app, me)) {
				outResult = true;
				return true;
			}
			return false;
		}
		return false;
	}

	bool handleRelease(QApplication *app, QObject *receiver, const QMouseEvent *me, bool &outResult)
	{
		if (scrollerTarget) {
			QPointer<QWidget> vp = scrollerTarget;
			scrollerTarget.clear();
			if (vp) {
				QScroller::scroller(vp)->handleInput(QScroller::InputRelease,
								     vp->mapFromGlobal(me->globalPosition()),
								     monotonicClock.elapsed());
			}
			outResult = true;
			return true;
		}
		if (pendingTarget) {
			QPointer<QWidget> target = pendingTarget;
			QPointer<QObject> recGuard(receiver);
			auto press = std::move(heldPress);
			clearPending();
			if (target && press)
				dispatchReplayedEvent(app, target, press.get());
			if (!recGuard) {
				outResult = true;
				return true;
			}
			return false;
		}
		return false;
	}

	void promotePendingToWidget(QApplication *app)
	{
		QPointer<QWidget> target = pendingTarget;
		QPointer<QAbstractScrollArea> area = pendingArea;
		QPointer<QWidget> vp = pendingViewport;
		auto press = std::move(heldPress);
		clearPending();
		if (!target)
			return;
		if (canHoldTransitionToScroll(target, area) && vp) {
			postHoldTarget = target;
			postHoldArea = area;
			postHoldViewport = vp;
		} else {
			activeHoldTarget = target;
		}
		if (press)
			dispatchReplayedEvent(app, target, press.get());
	}

	bool startScrollerDrag(QWidget *vp, QAbstractSlider *slider, const QPointF &moveGlobalPos)
	{
		if (!vp)
			return false;
		// Hidden pages and untouched controls do not need a scroller.
		auto *scroller = flickScrollerForArea(qobject_cast<QAbstractScrollArea *>(vp->parentWidget()));
		if (!scroller)
			return false;
		if (!slider) {
			if (QWidget *child = vp->childAt(vp->mapFromGlobal(pressGlobalF.toPoint()))) {
				if (!qobject_cast<QScrollBar *>(child))
					slider = qobject_cast<QAbstractSlider *>(child);
			}
		}
		QPointer<QAbstractSlider> sliderGuard(slider);
		const bool wasTransparent = slider && slider->testAttribute(Qt::WA_TransparentForMouseEvents);
		// QAbstractScrollAreaPrivate::canStartScrollingAt rejects ScrollPrepare over a QAbstractSlider.
		if (slider && !wasTransparent)
			slider->setAttribute(Qt::WA_TransparentForMouseEvents, true);
		scroller->handleInput(QScroller::InputPress, vp->mapFromGlobal(pressGlobalF), pressElapsedMs);
		if (sliderGuard && !wasTransparent)
			sliderGuard->setAttribute(Qt::WA_TransparentForMouseEvents, false);
		if (scroller->state() == QScroller::Inactive)
			return false;
		scrollerTarget = vp;
		scroller->handleInput(QScroller::InputMove, vp->mapFromGlobal(moveGlobalPos),
				      monotonicClock.elapsed());
		return true;
	}

	bool promotePendingToScroller(const QMouseEvent *moveEvent)
	{
		if (!startScrollerDrag(pendingViewport, pendingSlider, moveEvent->globalPosition()))
			return false;
		clearPending();
		return true;
	}

	bool promotePostHoldToScroller(QApplication *app, const QMouseEvent *moveEvent)
	{
		QPointer<QWidget> target = postHoldTarget;
		QPointer<QWidget> vp = postHoldViewport;
		postHoldTarget.clear();
		postHoldArea.clear();
		postHoldViewport.clear();
		if (target) {
			// Cancel button highlight and long-press timer without triggering clicked() or context menus.
			const QPointF farAway(-1e6, -1e6);
			QMouseEvent cancelRelease(QEvent::MouseButtonRelease, farAway, farAway, farAway, Qt::LeftButton,
						  Qt::NoButton, moveEvent->modifiers(), moveEvent->source(),
						  moveEvent->pointingDevice());
			cancelRelease.setTimestamp(moveEvent->timestamp());
			ScopedAssign<bool> cancelScope(cancelingScroll, true);
			dispatchReplayedEvent(app, target, &cancelRelease);
		}
		return startScrollerDrag(vp, nullptr, moveEvent->globalPosition());
	}

	void reset()
	{
		clearPending();
		activeHoldTarget.clear();
		postHoldTarget.clear();
		postHoldArea.clear();
		postHoldViewport.clear();
		if (scrollerTarget) {
			QScroller *scroller = QScroller::scroller(scrollerTarget);
			if (scroller && scroller->state() == QScroller::Dragging)
				scroller->stop();
		}
		scrollerTarget.clear();
	}

	QTimer holdTimer;
	QElapsedTimer monotonicClock;
	QPointer<QWidget> pendingTarget;
	QPointer<QSlider> pendingSlider;
	QPointer<QAbstractScrollArea> pendingArea;
	QPointer<QWidget> pendingViewport;
	QPointer<QWidget> activeHoldTarget;
	QPointer<QWidget> postHoldTarget;
	QPointer<QAbstractScrollArea> postHoldArea;
	QPointer<QWidget> postHoldViewport;
	QPointer<QWidget> scrollerTarget;
	QPoint pressGlobal;
	QPointF pressGlobalF;
	qint64 pressElapsedMs = 0;
	std::unique_ptr<QMouseEvent> heldPress;
	QEvent *replayingEvent = nullptr;
	bool cancelingScroll = false;
};

class AndroidInputFilter : public QObject {
public:
	explicit AndroidInputFilter(QObject *parent = nullptr) : QObject(parent)
	{
		timer.setSingleShot(true);
		/* 到点只是"长按到位"，不当场弹菜单 —— OBS 的上下文菜单结尾是阻塞的 popup.exec()，
		 * 手指还按着的时候弹出去，会被随后那发 touch 当成"点在菜单外"立刻 dismiss。
		 * 真正的弹出发放延到松手那一刻。 */
		connect(&timer, &QTimer::timeout, this, [this] { armed = true; });
	}

protected:
	bool eventFilter(QObject *watched, QEvent *ev) override
	{
		if (!watched->isWidgetType())
			return false;

		switch (ev->type()) {
		/* Android 的返回键 = Escape。BACK 以 QEvent::KeyPress、key=Qt::Key_Back 正常进来，
		 * 沿焦点链一路传播到底没人接，而前端全树对 Qt::Key_Back 零处理 ⇒ 缺的只有"翻译"这一环。
		 * 为什么换成 Escape 而不是直接 close()/reject()：投影仪的关闭链是
		 * EscapeTriggered → OBSBasic::DeleteProjector（键盘 :65 与触摸菜单 :310 两条路都走它），
		 * 自己 close() 会绕过它；而根界面上浮动 dock 之类也是顶层窗，close() 会把它直接收掉。
		 * 送 Escape 就等于把"桌面上按 Escape 会发生什么"原样搬过来：QDialog 靠 app_event_filter:266
		 * 放行 + 它自己的 keyPressEvent reject，投影仪/Multiview 靠那条快捷键。 */
		case QEvent::KeyPress: {
			QKeyEvent *ke = static_cast<QKeyEvent *>(ev);
			if (ke->key() != Qt::Key_Back)
				break;
			/* 菜单/popup 立着时 Qt 自己就把它撤了，不抢。 */
			if (QApplication::activePopupWidget())
				break;
			QWidget *top = static_cast<QWidget *>(watched)->window();
/* 焦点还在根界面上 ⇒ BACK 留给 Android；"退回后台"是另一笔账，不混进这一条里改。 */
			if (top == static_cast<OBSApp *>(qApp)->GetMainWindow())
				break;
			backEaten = true;
			QKeyEvent esc(QEvent::KeyPress, Qt::Key_Escape, Qt::NoModifier);
			QApplication::sendEvent(top, &esc);
			blog(LOG_DEBUG, "AndroidInputFilter: Back 键转换为 Escape 发送至 %s（modal=%d，accepted=%d）",
			     top->metaObject()->className(), (int)top->isModal(), (int)esc.isAccepted());
			return true;
		}
		case QEvent::KeyRelease:
			/* 按下那拍已经当成 Escape 用掉了；留着这次松手只会再走一遍"BACK 没人处理"。 */
			if (backEaten && static_cast<QKeyEvent *>(ev)->key() == Qt::Key_Back) {
				backEaten = false;
				return true;
			}
			break;
		case QEvent::Polish: {
			auto *pw = qobject_cast<QWidget *>(watched);
			if (pw && pw->isWindow() && pw != static_cast<OBSApp *>(qApp)->GetMainWindow())
				clampTopLevelToScreen(pw);
			break;
		}
		case QEvent::Show:
		case QEvent::Hide:
		case QEvent::Close:
		case QEvent::Expose: {
			QWidget *pw = static_cast<QWidget *>(watched);
			if (longPressMenuShown && ev->type() == QEvent::Show && qobject_cast<QMenu *>(pw))
				*longPressMenuShown = true;
			if (!pw->isWindow() || pw == static_cast<OBSApp *>(qApp)->GetMainWindow())
				break;
			const Qt::WindowFlags flags = pw->windowFlags();
			const QRect geo = pw->geometry();
			const char *kind = ev->type() == QEvent::Show
						   ? "SHOW"
						   : ev->type() == QEvent::Hide
							     ? "HIDE"
							     : ev->type() == QEvent::Close ? "CLOSE" : "EXPOSE";
			obsAndroidDisplayLog(
				"P8-W %s cls=%s obj=%s geo=%dx%d+%d+%d popup=%d tool=%d dialog=%d vis=%d act=%d", kind,
				pw->metaObject()->className(), pw->objectName().toUtf8().constData(), geo.x(), geo.y(),
				geo.width(), geo.height(), int(flags.testFlag(Qt::Popup)), int(flags.testFlag(Qt::Tool)),
				int(flags.testFlag(Qt::Dialog)), int(pw->isVisible()),
				int(qApp->activePopupWidget() == pw));

			/* 等 Qt 完成布局后，约束下拉框、上下文菜单和普通对话框的位置。 */
			if (ev->type() == QEvent::Show) {
				if (pw->windowType() == Qt::Popup)
					fitAndroidPopup(pw);
				QPointer<QWidget> safePw(pw);
				QTimer::singleShot(0, pw, [safePw] {
					if (!safePw)
						return;
					if (safePw->windowType() == Qt::Popup) {
						fitAndroidPopup(safePw);
						return;
					}
					clampTopLevelToScreen(safePw);
				});
			}
			break;
		}
		case QEvent::Resize: {
			auto *pw = qobject_cast<QWidget *>(watched);
			if (pw && pw->isWindow() && pw->isVisible() && pw->inherits("QDialog") &&
			    pw != static_cast<OBSApp *>(qApp)->GetMainWindow() &&
			    !pw->property("_obsAndroidClamping").toBool() &&
			    !pw->property("_obsAndroidClampScheduled").toBool()) {
				const QRect avail = androidAvailableWindowRect(pw);
				if (!avail.isEmpty() &&
				    (pw->width() > avail.width() || pw->height() > avail.height() ||
				     !avail.contains(pw->frameGeometry()))) {
					pw->setProperty("_obsAndroidClampScheduled", true);
					QPointer<QWidget> safePw(pw);
					QTimer::singleShot(0, pw, [safePw] {
						if (!safePw)
							return;
						safePw->setProperty("_obsAndroidClampScheduled", false);
						if (safePw->isVisible())
							clampTopLevelToScreen(safePw);
					});
				}
			}
			break;
		}
		case QEvent::Gesture: {
			QGestureEvent *ge = static_cast<QGestureEvent *>(ev);
			if (QGesture *g = ge->gesture(Qt::TapAndHoldGesture))
				obsAndroidDisplayLog("P8-G tapandhold state=%d recv=%s accepted=%d", (int)g->state(),
						       watched->metaObject()->className(), int(ev->isAccepted()));
			break;
		}
		case QEvent::MouseButtonPress: {
			QWidget *pw = static_cast<QWidget *>(watched);
			const QRect geo = pw->geometry();
			obsAndroidDisplayLog("P8-PRESS cls=%s obj=%s geo=%dx%d+%d+%d combo=%d win=%s",
					     pw->metaObject()->className(), pw->objectName().toUtf8().constData(), geo.x(),
					     geo.y(), geo.width(), geo.height(),
					     int(qobject_cast<QComboBox *>(pw) != nullptr),
					     pw->window() ? pw->window()->metaObject()->className() : "?");
			QMouseEvent *me = static_cast<QMouseEvent *>(ev);
			if (me->button() != Qt::LeftButton)
				break;
			/* 组合框弹层：Qt 会在按下时自己建弹层，但这发松手送到的是主窗的 widget，不是刚建出来的
			 * 弹层，`QComboBoxPrivateContainer::eventFilter` 对落在弹层外的 MouseButtonRelease
			 * 一律 hidePopup ⇒ 弹层"开在松手之前的 1 ms 里、又被这发松手关掉"。
			 * ⇒ 最小干预：**不替 Qt 弹**，只记下"这发按下落在组合框上"，
			 *   到松手那一刻再看弹层立没立着（见下面 release 分支）。
			 * 判定必须放到松手时：按下时读 `activePopupWidget()` 恒为 null
			 *   （Qt 登记活动弹层要到下一轮事件循环）。
			 * 弹层已经立着时不记：那一下该由 Qt 的"点外面就关"收尾，不抢。
			 * 长按那套（armed/timer）这里一并跳过：弹层刚立起来，再补一发合成右键只会把它按死。 */
			if (QComboBox *cb = qobject_cast<QComboBox *>(pw)) {
				if (!qApp->activePopupWidget())
					comboPress = cb;
				break;
			}
			if (comboBoxForPopup(pw->window())) {
				timer.stop();
				armed = false;
				target.clear();
				break;
			}
			target = static_cast<QWidget *>(watched);
			pressGlobal = me->globalPosition().toPoint();
			armed = false;
			timer.start(HOLD_MS);
			break;
		}
		case QEvent::MouseMove: {
			QMouseEvent *me = static_cast<QMouseEvent *>(ev);
			if ((me->globalPosition().toPoint() - pressGlobal).manhattanLength() > MOVE_SLOP) {
				timer.stop(); // 这是拖动/滚动，不是长按
				armed = false;
			}
			break;
		}
		case QEvent::MouseButtonRelease:
		case QEvent::MouseButtonDblClick:
			if (ev->type() == QEvent::MouseButtonRelease) {
				if (auto *guard = AndroidTouchScrollGuard::current();
				    guard && guard->isCancelRelease(ev)) {
					timer.stop();
					armed = false;
					comboPress = nullptr;
					target.clear();
					return false;
				}
				QMouseEvent *re = static_cast<QMouseEvent *>(ev);
				QWidget *rp = static_cast<QWidget *>(watched);
				QWidget *pop = qApp->activePopupWidget();
				blog(LOG_DEBUG, "AndroidInputFilter: mouseRelease cls=%s at=(%d,%d) activePopup=%s consumed=%d",
				     rp->metaObject()->className(), re->globalPosition().toPoint().x(),
				     re->globalPosition().toPoint().y(), pop ? pop->metaObject()->className() : "none",
				     int(comboPress != nullptr));
			}
			/* 这发松手如果正好是"刚落在组合框上的那次按下"的尾巴、
			 * 而此刻弹层确实立着，就把它吃掉 —— Qt 那条"松手落在弹层外 ⇒ hidePopup"收不到事件，弹层留住。
			 * 判定放在这里（而不是按下时）是因为活动弹层要等下一轮事件循环才登记得上，见上面那段。
			 * 指针一进分支就清 ⇒ 最多多吃一发，绝不会波及后面不相干的松手（拖滚动条那类）。 */
			if (comboPress) {
				QWidget *pop = qApp->activePopupWidget();
				comboPress = nullptr;
				if (pop && pop->inherits("QComboBoxPrivateContainer")) {
					obsAndroidDisplayLog("P8-EAT 忽略本次触摸释放，保持下拉框打开：%s", pop->metaObject()->className());
					return true;
				}
			}
			timer.stop();
			if (armed) {
				armed = false;
				/* 只有真的弹起了菜单才吞这发松手。吞的理由（对列表那类成立）：既不给它补一次
				 * "点击"，也不让它以为按键还开着。但**没弹出任何东西的长按**本来就是"一次按得
				 * 久一点的点击" —— 一律吞掉就把只有 `clicked` 一个入口的按钮判了死刑。 */
				return showLongPressMenu();
			}
			break;
		default:
			break;
		}
		return false;
	}

private:
	static constexpr int HOLD_MS = 500;
	static constexpr int MOVE_SLOP = 24;

	bool showLongPressMenu()
	{
		QWidget *receiver = target.data();
		target.clear();
		if (!receiver || !receiver->isVisible() || QApplication::activePopupWidget())
			return false;

		/* Android may deliver a press over the native preview to the main window. */
		if (QWidget *hit = receiver->childAt(receiver->mapFromGlobal(pressGlobal)))
			receiver = hit;

		/* Qt applies the widget policies and routes scroll-area viewport events
		 * through the owner with the viewport position intact. */
		QContextMenuEvent event(QContextMenuEvent::Mouse, receiver->mapFromGlobal(pressGlobal), pressGlobal);
		bool menuShown = false;
		QScopedValueRollback watch(longPressMenuShown, &menuShown);
		QApplication::sendEvent(receiver, &event);
		return menuShown;
	}

	QTimer timer{this};
	QPointer<QWidget> target;
	QPoint pressGlobal;
	bool armed = false;
	bool *longPressMenuShown = nullptr;
	bool backEaten = false;
	QPointer<QComboBox> comboPress; // 这发按下落在组合框上（松手时据此决定吃不吃）
};


void InstallAndroidAppFilters(QApplication *app)
{
	app->installEventFilter(new AndroidInputFilter(app));
	AndroidTouchScrollGuard::globalSlot() = new AndroidTouchScrollGuard(app);
}

bool AndroidBeforeAppNotify(QApplication *app, QObject *receiver, QEvent *e, bool &result)
{
	if (auto *guard = AndroidTouchScrollGuard::current(); guard && !QCoreApplication::closingDown())
		return guard->beforeNotify(app, receiver, e, result);
	return false;
}

void AndroidAfterAppNotify(QEvent *e)
{
	if (auto *guard = AndroidTouchScrollGuard::current(); guard && !QCoreApplication::closingDown())
		guard->afterNotify(e);
}
