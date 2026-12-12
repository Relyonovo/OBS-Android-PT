# Contributing / 参与贡献

[English](#english) | [简体中文](#简体中文)

---

<a name="english"></a>
## English

Contributions via Issues and Pull Requests are welcome in both English and Chinese.

### Reporting Issues

When reporting a bug, please include (**attaching logs is strongly recommended**):

1. **Device & version**: Device model, Android version, and APK version (shown in **About**).
2. **Steps & behavior**: How to reproduce and what went wrong (screenshots or recordings help).
3. **OBS log (strongly recommended)**: Export via **`☰` → Help → Log Files** (use **Last Log** after a crash); strip any URLs containing stream keys/tokens or private paths before uploading.

### Code & Contribution Guidelines

* **Base Branch**: Please base pull requests on `main` and keep changes modular and focused.
* **Licensing**: All new code must comply with **GPL-2.0-or-later**. Preserve upstream copyright notices and licenses. Do not introduce dependencies incompatible with GPLv2+.
* Build and verify an APK when changing code or packaging. [Build guide](BUILDING.md)
* **Clean Commits**: Do not commit generated build artifacts (APKs, `.so` binaries, intermediate build caches) or private keystores.

---

<a name="简体中文"></a>
## 简体中文

欢迎通过 Issue 或 Pull Request 为 OBS for Android 做出贡献。我们接受中文或英文交流。

### 问题反馈 (Reporting Issues)

提交 Bug 时请提供以下信息（**强烈建议附上日志**）：

1. **设备与版本**：机型、Android 版本、APK 版本号（可在「关于」查看）。
2. **复现步骤与现象**：触发方式与异常表现（可附截图或录屏）。
3. **OBS 日志（强烈建议）**：通过 **`☰` → 帮助 → 日志文件** 导出当前或上一次日志（闪退重启后选「上一次日志」）；上传前请检查并移除含密钥的 URL、Token 或私密路径。

### 贡献规范 (Code & PR Guidelines)

* **基线与分支**：所有 Pull Request 建议基于 `main` 分支提出，保持提交专注且原子化。
* **开源合规与许可**：新增代码必须遵循 **GPL-2.0-or-later** 许可证，保留原项目与第三方组件的版权声明。不得引入与 GPLv2 不兼容的第三方依赖。
* 修改代码或打包流程后，请构建 APK 并通过成品校验。[构建指南](BUILDING.md)
* **干净提交**：请勿将编译产物（APK、中间依赖库 `.so`、构建缓存）或私人签名证书提交至 Git 仓库。
