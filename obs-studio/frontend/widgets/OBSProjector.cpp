#include "OBSProjector.hpp"
#ifdef __ANDROID__
#include "OBSAndroidDisplay.hpp"
#include <QJniObject>
#include <utility/android-window-fit.hpp>
#endif

#include <OBSApp.hpp>
#include <components/Multiview.hpp>
#include <utility/display-helpers.hpp>
#include <utility/platform.hpp>
#include <widgets/OBSBasic.hpp>

#include <qt-wrappers.hpp>

#include <QApplication>
#include <QContextMenuEvent>
#include <QMouseEvent>
#include <QScreen>
#include <QWindow>
#include <algorithm>
#include <cmath>

#include "moc_OBSProjector.cpp"

static QList<OBSProjector *> multiviewProjectors;

static bool updatingMultiview = false, mouseSwitching, transitionOnDoubleClick;

/* 新窗口投影仪的默认尺寸。
 *
 * 480x270 是 dp 的设计值（16:9），任何设备上物理尺寸都一致 —— **不要**改成按
 * 屏宽比例，否则平板上会变成大半个屏。Android 上唯一需要处理的是矮屏：
 * 270 加标题栏可能超出可用区，所以只在装不下时等比缩小。 */
static QSize defaultProjectorSize(const QWidget *w)
{
	QSize s(480, 270);
#ifdef __ANDROID__
	const QScreen *scr = w ? w->screen() : nullptr;
	if (!scr)
		return s;
	const QRect avail = scr->availableGeometry();
	const int maxW = avail.width() * 90 / 100;
	const int maxH = avail.height() * 90 / 100;
	if (s.width() > maxW)
		s = QSize(maxW, maxW * 9 / 16);
	if (s.height() > maxH)
		s = QSize(maxH * 16 / 9, maxH);
#else
	Q_UNUSED(w);
#endif
	return s;
}

#ifdef __ANDROID__
static void attachAndroidRawTouchTracker(const QWidget *w)
{
	if (!w)
		return;
	if (QWindow *wh = w->windowHandle(); wh && wh->handle()) {
		QJniObject::callStaticMethod<void>("com/obsproject/studio/ObsDisplayHost", "attachRawTouchTracker",
						   "(Landroid/view/View;)V", reinterpret_cast<jobject>(wh->winId()));
	}
}

static QPoint androidTrueGlobalPos(const QWidget *w, const QMouseEvent *event)
{
	if (w) {
		const jfloat rx = QJniObject::callStaticMethod<jfloat>("com/obsproject/studio/ObsDisplayHost",
								       "getLastRawX");
		const jfloat ry = QJniObject::callStaticMethod<jfloat>("com/obsproject/studio/ObsDisplayHost",
								       "getLastRawY");
		if (!std::isnan(rx) && !std::isnan(ry)) {
			const qreal dpr = std::max(w->devicePixelRatioF(), 1.0);
			return QPoint(static_cast<int>(std::lround(rx / dpr)),
				      static_cast<int>(std::lround(ry / dpr)));
		}
	}
	return event->globalPosition().toPoint();
}
#endif

OBSProjector::OBSProjector(QWidget *widget, obs_source_t *source_, int monitor, ProjectorType type_,
			   int androidDisplayId)
	: OBSQTDisplay(widget, Qt::Window),
	  weakSource(OBSGetWeakRef(source_))
{
	OBSSource source = GetSource();
	if (source) {
		sigs.emplace_back(obs_source_get_signal_handler(source), "rename", OBSSourceRenamed, this);
		sigs.emplace_back(obs_source_get_signal_handler(source), "destroy", OBSSourceDestroyed, this);
	}

	isAlwaysOnTop = config_get_bool(App()->GetUserConfig(), "BasicWindow", "ProjectorAlwaysOnTop");

	if (isAlwaysOnTop) {
		setWindowFlags(Qt::WindowStaysOnTopHint);
	}

	// Mark the window as a projector so SetDisplayAffinity
	// can skip it
	windowHandle()->setProperty("isOBSProjectorWindow", true);
#ifdef __ANDROID__
	if (monitor == -1 && androidDisplayId < 0) {
		if (OBSBasic *main = OBSBasic::Get(); main && main->windowHandle() && windowHandle())
			windowHandle()->setTransientParent(main->windowHandle());
	}
#endif

#if defined(__linux__) || defined(__FreeBSD__) || defined(__DragonFly__)
	// Prevents resizing of projector windows
	setAttribute(Qt::WA_PaintOnScreen, false);
#endif

	type = type_;
#ifndef __APPLE__
	setWindowIcon(QIcon::fromTheme("obs", QIcon(":/res/images/obs.png")));
#endif

	if (source) {
		UpdateProjectorTitle(QT_UTF8(obs_source_get_name(source)));
	} else {
		UpdateProjectorTitle(QString());
	}

	QAction *action = new QAction(this);
	action->setShortcut(Qt::Key_Escape);
	addAction(action);
	connect(action, &QAction::triggered, this, &OBSProjector::EscapeTriggered);

	setAttribute(Qt::WA_DeleteOnClose, true);

	//disable application quit when last window closed
	setAttribute(Qt::WA_QuitOnClose, false);

	installEventFilter(CreateShortcutFilter());

	auto addDrawCallback = [this]() {
		bool isMultiview = type == ProjectorType::Multiview;
		obs_display_add_draw_callback(GetDisplay(), isMultiview ? OBSRenderMultiview : OBSRender, this);
		obs_display_set_background_color(GetDisplay(), 0x000000);
	};

	connect(this, &OBSQTDisplay::DisplayCreated, this, addDrawCallback);
	connect(App(), &QGuiApplication::screenRemoved, this, &OBSProjector::ScreenRemoved);

	if (type == ProjectorType::Multiview) {
		multiview = new Multiview();

		UpdateMultiview();

		multiviewProjectors.push_back(this);
	}

	App()->IncrementSleepInhibition();

	if (source) {
		obs_source_inc_showing(source);
	}

	ready = true;

	if (monitor == -1 && androidDisplayId < 0) {
		resize(defaultProjectorSize(this));
	} else {
		SetMonitor(monitor, androidDisplayId);
	}

#ifdef __ANDROID__
	if (IsAndroidExternalDisplay())
		return;
#endif

	show();

#ifdef __ANDROID__
	/* "新窗口"投影仪的几何要在 show() 之后补一次才生效：构造函数里的初次 resize() 是在
	 * show 之前跑的，Android 平台插件会把它丢掉 —— 实测（2026-09-06 19:34，dumpsys activity top 的
	 * View Hierarchy）那个窗拿到的是 0,0-1600,1000 整屏，且 isMaximized() 为真（投影仪菜单因此
	 * 少掉"调整窗口以适配内容"那一行）。同一个尺寸在 show 之后设就生效：OpenWindowedProjector()
	 * 走的是后一条路，实测窗变 0,0-720,405（=480x270 逻辑 × dpr 1.5）、共享面重挂成 720x405。 */
	if (monitor == -1 && androidDisplayId < 0) {
		resize(defaultProjectorSize(this));
		CenterAndroidWindowedProjector();
	}
	attachAndroidRawTouchTracker(this);
	SyncAndroidChromeState();
#endif

	// We need it here to allow keyboard input in X11 to listen to Escape
	activateWindow();
}

OBSProjector::~OBSProjector()
{
	sigs.clear();

	bool isMultiview = type == ProjectorType::Multiview;
	obs_display_remove_draw_callback(GetDisplay(), isMultiview ? OBSRenderMultiview : OBSRender, this);

	OBSSource source = GetSource();
	if (source) {
		obs_source_dec_showing(source);
	}

	if (isMultiview) {
		delete multiview;
		multiviewProjectors.removeAll(this);
	}

	App()->DecrementSleepInhibition();
}

void OBSProjector::SetMonitor(int monitor, int androidDisplayId)
{
	savedMonitor = monitor;
#ifdef __ANDROID__
	if (androidDisplayId >= 0) {
		const QList<ObsAndroidExternalDisplay> extDisplays = obsAndroidExternalDisplays();
		for (const auto &ext : extDisplays) {
			if (ext.displayId == androidDisplayId) {
				savedAndroidDisplayId = ext.displayId;
				savedAndroidDisplayName = ext.name;
				androidShowChrome.store(false, std::memory_order_relaxed);
				hide();
				SetAndroidExternalDisplay(ext.displayId, QSize(ext.width, ext.height),
							  [this]() { OBSBasic::Get()->DeleteProjector(this); });
				return;
			}
		}
		return;
	}
	if (monitor >= 1) {
		const QList<ObsAndroidExternalDisplay> extDisplays = obsAndroidExternalDisplays();
		const int extIdx = monitor - 1;
		if (extIdx >= 0 && extIdx < extDisplays.size()) {
			const auto &ext = extDisplays[extIdx];
			savedAndroidDisplayId = ext.displayId;
			savedAndroidDisplayName = ext.name;
			androidShowChrome.store(false, std::memory_order_relaxed);
			hide();
			SetAndroidExternalDisplay(ext.displayId, QSize(ext.width, ext.height),
						  [this]() { OBSBasic::Get()->DeleteProjector(this); });
			return;
		}
		return;
	}
	savedAndroidDisplayId = -1;
	savedAndroidDisplayName.clear();
	if (IsAndroidExternalDisplay()) {
		SetAndroidExternalDisplay(-1, {}, {});
	}
	QScreen *screen = QGuiApplication::primaryScreen();
	setGeometry(screen->geometry());
	if (ready && !isVisible()) {
		show();
	}
	SyncAndroidChromeState();
#else
	Q_UNUSED(androidDisplayId);
	setGeometry(QGuiApplication::screens()[monitor]->geometry());
	showFullScreen();
#endif
	SetHideCursor();
}

void OBSProjector::SetHideCursor()
{
	if (savedMonitor == -1) {
		return;
	}

	bool hideCursor = config_get_bool(App()->GetUserConfig(), "BasicWindow", "HideProjectorCursor");

	if (hideCursor && type != ProjectorType::Multiview) {
		setCursor(Qt::BlankCursor);
	} else {
		setCursor(Qt::ArrowCursor);
	}
}

void OBSProjector::OBSRenderMultiview(void *data, uint32_t cx, uint32_t cy)
{
	OBSProjector *window = (OBSProjector *)data;

	if (updatingMultiview || !window->ready) {
		return;
	}

	window->multiview->Render(cx, cy);
#ifdef __ANDROID__
	if (window->androidShowChrome.load(std::memory_order_relaxed)) {
		DrawAndroidWindowChrome(cx, cy, window->androidChromeDpr.load(std::memory_order_relaxed));
	}
#endif
}

void OBSProjector::OBSRender(void *data, uint32_t cx, uint32_t cy)
{
	OBSProjector *window = static_cast<OBSProjector *>(data);

	if (!window->ready) {
		return;
	}

	OBSBasic *main = OBSBasic::Get();
	OBSSource source = window->GetSource();

	uint32_t targetCX;
	uint32_t targetCY;
	int x, y;
	int newCX, newCY;
	float scale;

	if (source) {
		targetCX = std::max(obs_source_get_width(source), 1u);
		targetCY = std::max(obs_source_get_height(source), 1u);
	} else {
		struct obs_video_info ovi;
		obs_get_video_info(&ovi);
		targetCX = ovi.base_width;
		targetCY = ovi.base_height;
	}

	GetScaleAndCenterPos(targetCX, targetCY, cx, cy, x, y, scale);

	newCX = int(scale * float(targetCX));
	newCY = int(scale * float(targetCY));

	startRegion(x, y, newCX, newCY, 0.0f, float(targetCX), 0.0f, float(targetCY));

	if (window->type == ProjectorType::Preview && main->IsPreviewProgramMode()) {
		OBSSource curSource = main->GetCurrentSceneSource();

		if (source != curSource) {
			obs_source_dec_showing(source);
			obs_source_inc_showing(curSource);
			source = curSource;
			window->weakSource = OBSGetWeakRef(source);
		}
	} else if (window->type == ProjectorType::Preview && !main->IsPreviewProgramMode()) {
		window->weakSource = nullptr;
	}

	if (source) {
		obs_source_video_render(source);
	} else {
		obs_render_main_texture();
	}

	endRegion();
#ifdef __ANDROID__
	if (window->androidShowChrome.load(std::memory_order_relaxed)) {
		DrawAndroidWindowChrome(cx, cy, window->androidChromeDpr.load(std::memory_order_relaxed));
	}
#endif
}

void OBSProjector::OBSSourceRenamed(void *data, calldata_t *params)
{
	OBSProjector *window = static_cast<OBSProjector *>(data);
	QString oldName = QString::fromUtf8(calldata_string(params, "prev_name"));
	QString newName = QString::fromUtf8(calldata_string(params, "new_name"));

	QMetaObject::invokeMethod(window, &OBSProjector::RenameProjector, oldName, newName);
}

void OBSProjector::OBSSourceDestroyed(void *data, calldata_t *)
{
	OBSProjector *window = static_cast<OBSProjector *>(data);
	QMetaObject::invokeMethod(window, &OBSProjector::EscapeTriggered);
}

void OBSProjector::mouseDoubleClickEvent(QMouseEvent *event)
{
	OBSQTDisplay::mouseDoubleClickEvent(event);

	if (!mouseSwitching) {
		return;
	}

	if (!transitionOnDoubleClick) {
		return;
	}

	// Only MultiView projectors handle double click
	if (this->type != ProjectorType::Multiview) {
		return;
	}

	OBSBasic *main = (OBSBasic *)obs_frontend_get_main_window();
	if (!main->IsPreviewProgramMode()) {
		return;
	}

	if (event->button() == Qt::LeftButton) {
		QPoint pos = event->pos();
		OBSSource src = multiview->GetSourceByPosition(pos.x(), pos.y());
		if (!src) {
			return;
		}

		if (main->GetProgramSource() != src) {
			main->TransitionToScene(src);
		}
	}
}

void OBSProjector::ShowProjectorContextMenu(const QPoint &globalPos)
{
	QMenu *projectorMenu = new QMenu(QTStr("Fullscreen"));
	OBSBasic::AddProjectorMenuMonitors(projectorMenu, this, &OBSProjector::OpenFullScreenProjector);

	QMenu popup(this);
	popup.addMenu(projectorMenu);

	if (GetMonitor() > -1) {
		popup.addAction(QTStr("Windowed"), this, &OBSProjector::OpenWindowedProjector);

	} else if (!this->isMaximized()) {
		popup.addAction(QTStr("Projector.ResizeWindowToContent"), this, &OBSProjector::ResizeToContent);
	}

	QAction *alwaysOnTopButton = new QAction(QTStr("Basic.MainMenu.View.AlwaysOnTop"), this);
	alwaysOnTopButton->setCheckable(true);
	alwaysOnTopButton->setChecked(isAlwaysOnTop);

	connect(alwaysOnTopButton, &QAction::toggled, this, &OBSProjector::AlwaysOnTopToggled);

	popup.addAction(alwaysOnTopButton);

	popup.addAction(QTStr("Close"), this, &OBSProjector::EscapeTriggered);
	/* 使用事件自带全局坐标而非 QCursor::pos()：Android 上触摸不更新光标缓存，
	 * 且桌面端鼠标/上下文菜单事件全局坐标与光标一致。 */
	popup.exec(globalPos);
}

void OBSProjector::contextMenuEvent(QContextMenuEvent *event)
{
	ShowProjectorContextMenu(event->globalPos());
	event->accept();
}

void OBSProjector::mousePressEvent(QMouseEvent *event)
{
	OBSQTDisplay::mousePressEvent(event);

	if (event->button() == Qt::LeftButton) {
#ifdef __ANDROID__
		if (IsAndroidWindowedMovable()) {
			androidDragMode = HitTestAndroidDrag(event->pos());
			androidDragActive = false;
			androidDragStartGlobal = androidTrueGlobalPos(this, event);
			androidDragStartPos = event->pos();
			androidDragStartGeo = geometry();
			event->accept();
			return;
		}
#endif
		// Only MultiView projectors handle left click
		if (this->type != ProjectorType::Multiview) {
			return;
		}

		if (!mouseSwitching) {
			return;
		}

		QPoint pos = event->pos();
		OBSSource src = multiview->GetSourceByPosition(pos.x(), pos.y());
		if (!src) {
			return;
		}

		OBSBasic *main = (OBSBasic *)obs_frontend_get_main_window();
		if (main->GetCurrentSceneSource() != src) {
			main->SetCurrentScene(src, false);
		}
	}
}

#ifdef __ANDROID__
bool OBSProjector::IsAndroidWindowedMovable() const
{
	return savedMonitor == -1 && !IsAndroidExternalDisplay() && !isFullScreen();
}

void OBSProjector::SyncAndroidChromeState()
{
	androidChromeDpr.store(static_cast<float>(std::max(devicePixelRatioF(), 1.0)), std::memory_order_relaxed);
	androidShowChrome.store(IsAndroidWindowedMovable(), std::memory_order_relaxed);
}

int OBSProjector::HitTestAndroidDrag(const QPoint &pos) const
{
	const int w = width();
	const int h = height();
	const int edge = std::clamp(std::min(w, h) / 6, 16, 28);
	const int cornerBonus = std::clamp(std::min(w, h) / 4, 24, 38);

	if (pos.x() >= w - cornerBonus && pos.y() >= h - cornerBonus) {
		return AndroidDragRight | AndroidDragBottom;
	}

	int mask = AndroidDragNone;
	if (pos.x() <= edge)
		mask |= AndroidDragLeft;
	else if (pos.x() >= w - edge)
		mask |= AndroidDragRight;

	if (pos.y() <= edge)
		mask |= AndroidDragTop;
	else if (pos.y() >= h - edge)
		mask |= AndroidDragBottom;

	return mask != AndroidDragNone ? mask : AndroidDragMove;
}

void OBSProjector::CenterAndroidWindowedProjector()
{
	QRect avail = androidAvailableWindowRect(this);
	if (avail.isEmpty()) {
		if (const QScreen *scr = screen())
			avail = scr->availableGeometry();
	}
	if (avail.isEmpty())
		return;

	static int cascadeStep = 0;
	const int offset = (cascadeStep++ % 4) * 20;
	int x = avail.center().x() - width() / 2 + offset;
	int y = avail.center().y() - height() / 2 + offset;
	x = std::clamp(x, avail.left(), std::max(avail.left(), avail.right() - width() + 1));
	y = std::clamp(y, avail.top(), std::max(avail.top(), avail.bottom() - height() + 1));
	move(x, y);
}

void OBSProjector::DrawAndroidWindowChrome(uint32_t cx, uint32_t cy, float dpr)
{
	if (cx < 32 || cy < 32)
		return;
	gs_effect_t *solid = obs_get_base_effect(OBS_EFFECT_SOLID);
	if (!solid)
		return;
	gs_eparam_t *colorParam = gs_effect_get_param_by_name(solid, "color");
	if (!colorParam)
		return;

	const float scale = std::max(dpr, 1.0f);
	const uint32_t border = static_cast<uint32_t>(std::max(2, static_cast<int>(std::lround(1.5f * scale))));

	gs_viewport_push();
	gs_projection_push();
	gs_matrix_push();
	gs_blend_state_push();

	gs_set_viewport(0, 0, static_cast<int>(cx), static_cast<int>(cy));
	gs_ortho(0.0f, static_cast<float>(cx), 0.0f, static_cast<float>(cy), -100.0f, 100.0f);
	gs_enable_blending(true);
	gs_blend_function(GS_BLEND_SRCALPHA, GS_BLEND_INVSRCALPHA);

	auto drawRect = [&](float x, float y, uint32_t w, uint32_t h, float r, float g, float b, float a) {
		if (w == 0 || h == 0)
			return;
		vec4 c;
		vec4_set(&c, r, g, b, a);
		gs_effect_set_vec4(colorParam, &c);
		gs_matrix_push();
		gs_matrix_translate3f(x, y, 0.0f);
		while (gs_effect_loop(solid, "Solid"))
			gs_draw_sprite(nullptr, 0, w, h);
		gs_matrix_pop();
	};

	/* Subtle translucent frame border */
	drawRect(0.0f, 0.0f, cx, border, 1.0f, 1.0f, 1.0f, 0.42f);
	drawRect(0.0f, static_cast<float>(cy - border), cx, border, 1.0f, 1.0f, 1.0f, 0.42f);
	drawRect(0.0f, static_cast<float>(border), border, cy - border * 2, 1.0f, 1.0f, 1.0f, 0.42f);
	drawRect(static_cast<float>(cx - border), static_cast<float>(border), border, cy - border * 2, 1.0f, 1.0f, 1.0f,
		 0.42f);

	/* Top-center drag pill */
	const uint32_t pillW = std::min(cx / 3, static_cast<uint32_t>(std::lround(44.0f * scale)));
	const uint32_t pillH = static_cast<uint32_t>(std::max(3, static_cast<int>(std::lround(3.5f * scale))));
	const float pillX = static_cast<float>((cx - pillW) / 2);
	const float pillY = static_cast<float>(border + static_cast<uint32_t>(std::lround(4.0f * scale)));
	drawRect(pillX, pillY, pillW, pillH, 1.0f, 1.0f, 1.0f, 0.68f);

	/* Bottom-right resize corner L-grip */
	const uint32_t arm = std::min(std::min(cx, cy) / 4, static_cast<uint32_t>(std::lround(18.0f * scale)));
	const uint32_t thick = static_cast<uint32_t>(std::max(3, static_cast<int>(std::lround(3.0f * scale))));
	const uint32_t inset = static_cast<uint32_t>(std::lround(4.0f * scale));
	if (cx > arm + inset && cy > arm + inset) {
		drawRect(static_cast<float>(cx - inset - arm), static_cast<float>(cy - inset - thick), arm, thick, 1.0f,
			 1.0f, 1.0f, 0.85f);
		drawRect(static_cast<float>(cx - inset - thick), static_cast<float>(cy - inset - arm), thick, arm, 1.0f,
			 1.0f, 1.0f, 0.85f);
	}

	gs_blend_state_pop();
	gs_matrix_pop();
	gs_projection_pop();
	gs_viewport_pop();
}

void OBSProjector::mouseMoveEvent(QMouseEvent *event)
{
	if (!IsAndroidWindowedMovable() || androidDragMode == AndroidDragNone ||
	    !(event->buttons() & Qt::LeftButton)) {
		OBSQTDisplay::mouseMoveEvent(event);
		return;
	}

	const QPoint delta = androidTrueGlobalPos(this, event) - androidDragStartGlobal;
	if (!androidDragActive) {
		const int threshold = (androidDragMode == AndroidDragMove)
					      ? std::max(10, QApplication::startDragDistance())
					      : 4;
		if (delta.manhattanLength() < threshold)
			return;
		androidDragActive = true;
	}

	QRect avail = androidAvailableWindowRect(this);
	if (avail.isEmpty()) {
		if (const QScreen *scr = screen())
			avail = scr->availableGeometry();
	}

	if (androidDragMode == AndroidDragMove) {
		QPoint target = androidDragStartGeo.topLeft() + delta;
		if (!avail.isEmpty()) {
			const int keepVisibleX = std::min(64, width() / 2);
			const int keepVisibleY = std::min(48, height() / 2);
			target.setX(std::clamp(target.x(), avail.left() - width() + keepVisibleX,
					       avail.right() - keepVisibleX));
			target.setY(std::clamp(target.y(), avail.top(), avail.bottom() - keepVisibleY));
		}
		if (target != pos())
			move(target);
		event->accept();
		return;
	}

	const int minW = 160;
	const int minH = 90;
	const int maxW = !avail.isEmpty() ? std::max(minW, avail.width()) : 4096;
	const int maxH = !avail.isEmpty() ? std::max(minH, avail.height()) : 4096;

	QRect r = androidDragStartGeo;
	if (androidDragMode & AndroidDragLeft) {
		int newLeft = androidDragStartGeo.left() + delta.x();
		const int maxLeft = androidDragStartGeo.right() - minW + 1;
		const int minLeft = !avail.isEmpty() ? std::max(avail.left(), androidDragStartGeo.right() - maxW + 1)
						     : androidDragStartGeo.right() - maxW + 1;
		r.setLeft(std::clamp(newLeft, minLeft, maxLeft));
	}
	if (androidDragMode & AndroidDragRight) {
		int newRight = androidDragStartGeo.right() + delta.x();
		const int minRight = androidDragStartGeo.left() + minW - 1;
		const int maxRight = !avail.isEmpty() ? std::min(avail.right(), androidDragStartGeo.left() + maxW - 1)
						      : androidDragStartGeo.left() + maxW - 1;
		r.setRight(std::clamp(newRight, minRight, maxRight));
	}
	if (androidDragMode & AndroidDragTop) {
		int newTop = androidDragStartGeo.top() + delta.y();
		const int maxTop = androidDragStartGeo.bottom() - minH + 1;
		const int minTop = !avail.isEmpty() ? std::max(avail.top(), androidDragStartGeo.bottom() - maxH + 1)
						    : androidDragStartGeo.bottom() - maxH + 1;
		r.setTop(std::clamp(newTop, minTop, maxTop));
	}
	if (androidDragMode & AndroidDragBottom) {
		int newBottom = androidDragStartGeo.bottom() + delta.y();
		const int minBottom = androidDragStartGeo.top() + minH - 1;
		const int maxBottom = !avail.isEmpty() ? std::min(avail.bottom(), androidDragStartGeo.top() + maxH - 1)
						       : androidDragStartGeo.top() + maxH - 1;
		r.setBottom(std::clamp(newBottom, minBottom, maxBottom));
	}

	if (r != geometry()) {
		setGeometry(r);
	}
	event->accept();
}

void OBSProjector::mouseReleaseEvent(QMouseEvent *event)
{
	if (IsAndroidWindowedMovable() && event->button() == Qt::LeftButton && androidDragMode != AndroidDragNone) {
		const bool wasTap = !androidDragActive && androidDragMode == AndroidDragMove;
		const QPoint tapPos = androidDragStartPos;
		androidDragMode = AndroidDragNone;
		androidDragActive = false;
		if (wasTap && this->type == ProjectorType::Multiview && mouseSwitching) {
			OBSSource src = multiview->GetSourceByPosition(tapPos.x(), tapPos.y());
			if (src) {
				OBSBasic *main = (OBSBasic *)obs_frontend_get_main_window();
				if (main->GetCurrentSceneSource() != src) {
					main->SetCurrentScene(src, false);
				}
			}
		}
		event->accept();
		return;
	}
	OBSQTDisplay::mouseReleaseEvent(event);
}
#endif

void OBSProjector::EscapeTriggered()
{
	OBSBasic *main = OBSBasic::Get();
	main->DeleteProjector(this);
}

void OBSProjector::UpdateMultiview()
{
	MultiviewLayout multiviewLayout =
		static_cast<MultiviewLayout>(config_get_int(App()->GetUserConfig(), "BasicWindow", "MultiviewLayout"));

	bool drawLabel = config_get_bool(App()->GetUserConfig(), "BasicWindow", "MultiviewDrawNames");

	bool drawSafeArea = config_get_bool(App()->GetUserConfig(), "BasicWindow", "MultiviewDrawAreas");

	mouseSwitching = config_get_bool(App()->GetUserConfig(), "BasicWindow", "MultiviewMouseSwitch");

	transitionOnDoubleClick = config_get_bool(App()->GetUserConfig(), "BasicWindow", "TransitionOnDoubleClick");

	multiview->Update(multiviewLayout, drawLabel, drawSafeArea);
}

void OBSProjector::UpdateProjectorTitle(QString name)
{
	QString title = nullptr;
	switch (type) {
	case ProjectorType::Scene:
		title = QTStr("Projector.Title") + " - " + QTStr("Projector.Title.Scene").arg(name);
		break;
	case ProjectorType::Source:
		title = QTStr("Projector.Title") + " - " + QTStr("Projector.Title.Source").arg(name);
		break;
	case ProjectorType::Preview:
		title = QTStr("Projector.Title") + " - " + QTStr("StudioMode.Preview");
		break;
	case ProjectorType::StudioProgram:
		title = QTStr("Projector.Title") + " - " + QTStr("StudioMode.Program");
		break;
	case ProjectorType::Multiview:
		title = QTStr("Projector.Title") + " - " + QTStr("Projector.Title.Multiview");
		break;
	default:
		title = name;
		break;
	}

	setWindowTitle(title);
}

OBSSource OBSProjector::GetSource()
{
	return OBSGetStrongRef(weakSource);
}

ProjectorType OBSProjector::GetProjectorType()
{
	return type;
}

int OBSProjector::GetMonitor()
{
	return savedMonitor;
}

void OBSProjector::UpdateMultiviewProjectors()
{
	obs_enter_graphics();
	updatingMultiview = true;
	obs_leave_graphics();

	for (auto &projector : multiviewProjectors) {
		projector->UpdateMultiview();
	}

	obs_enter_graphics();
	updatingMultiview = false;
	obs_leave_graphics();
}

void OBSProjector::RenameProjector(QString oldName, QString newName)
{
	if (oldName == newName) {
		return;
	}

	UpdateProjectorTitle(newName);
}

void OBSProjector::OpenFullScreenProjector()
{
	if (!isFullScreen() && savedMonitor == -1) {
		prevGeometry = geometry();
	}

	int monitor = sender()->property("monitor").toInt();
#ifdef __ANDROID__
	const QVariant dispProp = sender()->property("androidDisplayId");
	const int androidDisplayId = dispProp.isValid() ? dispProp.toInt() : -1;
	SetMonitor(monitor, androidDisplayId);
#else
	SetMonitor(monitor);
#endif

	OBSSource source = GetSource();
	UpdateProjectorTitle(QT_UTF8(obs_source_get_name(source)));
}

void OBSProjector::OpenWindowedProjector()
{
#ifdef __ANDROID__
	savedAndroidDisplayId = -1;
	savedAndroidDisplayName.clear();
	if (IsAndroidExternalDisplay()) {
		SetAndroidExternalDisplay(-1, {}, {});
	}
	show();
#else
	showFullScreen();
#endif
	showNormal();
	setCursor(Qt::ArrowCursor);

	if (!prevGeometry.isNull()) {
		setGeometry(prevGeometry);
	} else {
		resize(defaultProjectorSize(this));
#ifdef __ANDROID__
		CenterAndroidWindowedProjector();
#endif
	}

	savedMonitor = -1;
#ifdef __ANDROID__
	attachAndroidRawTouchTracker(this);
	SyncAndroidChromeState();
#endif

	OBSSource source = GetSource();
	UpdateProjectorTitle(QT_UTF8(obs_source_get_name(source)));
}

void OBSProjector::ResizeToContent()
{
	OBSSource source = GetSource();
	uint32_t targetCX;
	uint32_t targetCY;
	int x, y, newX, newY;
	float scale;

	if (source) {
		targetCX = std::max(obs_source_get_width(source), 1u);
		targetCY = std::max(obs_source_get_height(source), 1u);
	} else {
		struct obs_video_info ovi;
		obs_get_video_info(&ovi);
		targetCX = ovi.base_width;
		targetCY = ovi.base_height;
	}

	QSize size = this->size();
	GetScaleAndCenterPos(targetCX, targetCY, size.width(), size.height(), x, y, scale);

	newX = size.width() - (x * 2);
	newY = size.height() - (y * 2);
	resize(newX, newY);
}

void OBSProjector::AlwaysOnTopToggled(bool isAlwaysOnTop)
{
	SetIsAlwaysOnTop(isAlwaysOnTop, true);
}

void OBSProjector::closeEvent(QCloseEvent *event)
{
	EscapeTriggered();
	event->accept();
}

bool OBSProjector::IsAlwaysOnTop() const
{
	return isAlwaysOnTop;
}

bool OBSProjector::IsAlwaysOnTopOverridden() const
{
	return isAlwaysOnTopOverridden;
}

void OBSProjector::SetIsAlwaysOnTop(bool isAlwaysOnTop, bool isOverridden)
{
	this->isAlwaysOnTop = isAlwaysOnTop;
	this->isAlwaysOnTopOverridden = isOverridden;

	SetAlwaysOnTop(this, isAlwaysOnTop);
}

void OBSProjector::ScreenRemoved(QScreen *screen)
{
	if (GetMonitor() < 0) {
		return;
	}

	if (screen == this->screen()) {
		EscapeTriggered();
	}
}
