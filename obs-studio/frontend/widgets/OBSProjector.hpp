#pragma once

#include "OBSQTDisplay.hpp"
#include <atomic>

class Multiview;

enum class ProjectorType {
	Source,
	Scene,
	Preview,
	StudioProgram,
	Multiview,
};

class OBSProjector : public OBSQTDisplay {
	Q_OBJECT

private:
	OBSWeakSourceAutoRelease weakSource;
	std::vector<OBSSignal> sigs;

	static void OBSRenderMultiview(void *data, uint32_t cx, uint32_t cy);
	static void OBSRender(void *data, uint32_t cx, uint32_t cy);
	static void OBSSourceRenamed(void *data, calldata_t *params);
	static void OBSSourceDestroyed(void *data, calldata_t *params);

	void mousePressEvent(QMouseEvent *event) override;
	void mouseDoubleClickEvent(QMouseEvent *event) override;
	void contextMenuEvent(QContextMenuEvent *event) override;
#ifdef __ANDROID__
	void mouseMoveEvent(QMouseEvent *event) override;
	void mouseReleaseEvent(QMouseEvent *event) override;
#endif
	void closeEvent(QCloseEvent *event) override;
	void ShowProjectorContextMenu(const QPoint &globalPos);

	bool isAlwaysOnTop;
	bool isAlwaysOnTopOverridden = false;
	int savedMonitor = -1;
#ifdef __ANDROID__
	int savedAndroidDisplayId = -1;
	QString savedAndroidDisplayName;
	enum AndroidDragMask {
		AndroidDragNone = 0,
		AndroidDragLeft = 1 << 0,
		AndroidDragRight = 1 << 1,
		AndroidDragTop = 1 << 2,
		AndroidDragBottom = 1 << 3,
		AndroidDragMove = 1 << 4,
	};
	int androidDragMode = AndroidDragNone;
	bool androidDragActive = false;
	QPoint androidDragStartGlobal;
	QPoint androidDragStartPos;
	QRect androidDragStartGeo;
	std::atomic<bool> androidShowChrome{false};
	std::atomic<float> androidChromeDpr{1.0f};
	bool IsAndroidWindowedMovable() const;
	void SyncAndroidChromeState();
	int HitTestAndroidDrag(const QPoint &pos) const;
	void CenterAndroidWindowedProjector();
	static void DrawAndroidWindowChrome(uint32_t cx, uint32_t cy, float dpr);
#endif
	ProjectorType type = ProjectorType::Source;

	Multiview *multiview = nullptr;

	bool ready = false;

	void UpdateMultiview();
	void UpdateProjectorTitle(QString name);

	QRect prevGeometry;
	void SetMonitor(int monitor, int androidDisplayId = -1);

private slots:
	void EscapeTriggered();
	void OpenFullScreenProjector();
	void ResizeToContent();
	void OpenWindowedProjector();
	void AlwaysOnTopToggled(bool alwaysOnTop);
	void ScreenRemoved(QScreen *screen);
	void RenameProjector(QString oldName, QString newName);

public:
	OBSProjector(QWidget *widget, obs_source_t *source_, int monitor, ProjectorType type_, int androidDisplayId = -1);
	~OBSProjector();

	OBSSource GetSource();
	ProjectorType GetProjectorType();
	int GetMonitor();
#ifdef __ANDROID__
	int GetAndroidDisplayId() const { return savedAndroidDisplayId; }
	QString GetAndroidDisplayName() const { return savedAndroidDisplayName; }
#endif
	static void UpdateMultiviewProjectors();
	void SetHideCursor();

	bool IsAlwaysOnTop() const;
	bool IsAlwaysOnTopOverridden() const;
	void SetIsAlwaysOnTop(bool isAlwaysOnTop, bool isOverridden);
};
