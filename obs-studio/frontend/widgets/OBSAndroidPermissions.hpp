/* SPDX-License-Identifier: GPL-2.0-or-later */
// 3-5（plan.md §五）：一期运行时权限的申请口。Java 侧 = ObsPermissionHost.java。
// 只负责"把系统弹窗弹出来 + 现读状态"，不接 onRequestPermissionsResult（那个回调归 Qt 自己的
// QtActivityDelegate，插不进去），所以要查结果就在下一次事件里再读一次。
#pragma once

#include <QString>
#include <functional>

class QWidget;

// 起一次申请（缺的几个并成一个系统框）。detail 带 Java describe() 的原文，供 blog/冒烟。
// 返回 false 只代表"没拿到 Activity"，不代表用户拒绝。
bool obsAndroidPermissionsRequestStartup(QString *detail = nullptr);

// 一行状态快照（各权限授予态 + 请求次数 + 最后一次动作/错误）。
QString obsAndroidPermissionsStatus();

// P-17：把相机总线的三条腿注册进 libobs 的 obs_android_* —— 查权限 / 申请权限 / "此刻该不该占着相机"
// （第三条由 Qt 的 applicationStateChanged 喂，见 .cpp 里 kCameraHost 那段）。
// 不调这一句的话，采集插件里 obs_android_camera_ready() 恒 false —— 它能编能跑，
// 但属性页分不清"这台没相机"和"没给权限"，而退后台时也不会交还设备。注册是幂等的，App 启动时调一次即可。
void obsAndroidPermissionsRegisterCameraBus();

// 注册屏幕采集的授权弹窗和开发者选项入口。采集插件直接查询并控制投影会话。
void obsAndroidPermissionsRegisterScreenBus();

// 监听主窗口首次暴露（QtSurface 就绪）后统一放行启动期延后的系统授权弹窗（运行时权限 / 录屏 / USB）。
void obsAndroidPermissionsAttachMainWindowReadyGate(QWidget *mainWindow);

// 若主窗口尚未就绪则将 task 按 dedupKey 去重入队并返回 true；已就绪则返回 false（由调用方立即执行）。
bool obsAndroidPermissionsDeferUntilMainWindowReady(const char *dedupKey, std::function<void()> task);
