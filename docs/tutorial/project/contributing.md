# 参与贡献

欢迎通过 Issue 或 Pull Request 为 **OBS for Android** 贡献代码、文档或兼容设备测试报告（支持中文或英文交流）。

## 1. 提交问题反馈（Issues）

提交 Bug 时请提供以下信息（**强烈建议附上日志**）：

1. **设备与版本**：机型、Android 版本、APK 版本号（可在「关于」查看）。
2. **复现步骤与现象**：触发方式与异常表现（可附截图或录屏）。
3. **OBS 日志（强烈建议）**：通过 **`☰` → 帮助(H) → 日志文件** 导出当前或上一次日志（闪退重启后选「上一次日志」）；上传前请移除含密钥的 URL、Token 或私密路径。

## 2. 提交代码（Pull Requests）

* **基线分支**：所有 PR 请基于 `main` 分支提出，保持每次改动聚焦且模块化。
* **开源合规**：所有新增代码必须遵循 **GPL-2.0-or-later** 许可证，完整保留上游版权与许可声明，不得引入与 GPLv2 不兼容的闭源或冲突协议依赖。
* **构建验证**：修改代码或打包脚本后，请参考 [BUILDING.md](https://github.com/Keee7/OBS-for-Android/blob/main/BUILDING.md) 构建 APK 并完成校验。
* **保持仓库干净**：请勿将编译产物（`.apk`、中间 `.so` 库、构建缓存目录）或私人签名密钥（`.jks` / `.keystore`）提交到 Git。

更多细节请参阅仓库根目录的 [CONTRIBUTING.md](https://github.com/Keee7/OBS-for-Android/blob/main/CONTRIBUTING.md)。
