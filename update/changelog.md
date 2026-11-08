## 9.0

- 同步 AkiAppOpt `Aki-1.2.0(209-477f008)` 三架构成品、对应源码及启动脚本，不重新编译程序。
- PID、锁及日志迁入模块 `run/` 私有目录，兼容迁移旧版运行文件，并同步上游路径和权限检查。
- GitHub Actions 直接上传可刷入的 `9.0.zip`，不再额外套一层 ZIP；生成后检查压缩包完整性。
- 限定八核 8G3 专用规则，安装与 Action 共用实时 SoC/核心列表检测。
- 安装时通过独立音量键选项启用或关闭 GH-Proxy，并在 Action 中按配置下载规则。
- 音量键选择等待按下与松开，避免一次按键误选两项；规则下载增加 curl 总超时及 HTML 错误页拦截，失败保留旧配置。
- 模块版本更新为 `9.0`，版本码为 `90`，同步统一及旧版兼容更新元数据。

## 8.0

- 合并 Common 与 8G3 为单一自动适配模块。
- 安装时识别 SM8650/pineapple，并在 `confige.txt` 写入 `8G3=on/off`。
- Action 根据 SoC 标记下载 8G3 或 Common 配置，并保留 App/Mix 模式。
- Common 规则下载后原样写入 `applist.conf`，不再执行核心编号转换。
- 同步 AkiAppOpt `Aki-1.2.0(207-73620e2)` 三架构成品。
- 同步实例锁、崩溃退避重启和有界日志，保留 KernelSU late-load、显式配置路径和配置热加载支持。
- 模块 ID 和安装目录保持 `AppOpt`，cpuset 目录使用 `/dev/cpuset/AkiAppOpt`。
- 首次升级时完整保留现有 `applist.conf`；建立默认规则基线后，三方合并保留用户增删改。
