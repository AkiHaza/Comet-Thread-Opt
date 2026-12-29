# Comet-Thread-Opt

基于 [AkiAppOpt](https://github.com/AkiHaza/AkiAppOpt) 的 Android 应用线程 CPU 亲和性配置模块。

模块版本为 `9.1`，版本码为 `91`；AkiAppOpt 程序已同步至 `Aki-1.3.0(211-1cf2030)`。

## 自动适配

仓库已将原 `Common` 与 `8G3` 两个模块合并为 `module/`：

- 安装时读取 `ro.soc.model`、`ro.board.platform` 和 `ro.hardware`。
- 检测到 `SM8650` 或 `pineapple`，且 `/sys/devices/system/cpu/present` 确认是 CPU 0–7 的八核版本时，在 `confige.txt` 写入 `8G3=on`。
- 七核等其他核心版本、其他 SoC 或无法确认核数时使用 Common 语义核心规则；不按当前在线核心数判断。
- 音量上选择 App 模式，音量下选择 App+Game 的 Mix 模式。
- 随后再次按下并松开音量键选择配置下载方式：音量上开启 GH-Proxy，音量下关闭；写入 `confige.txt` 的 `ghproxy=on/off`。
- 安装后点击 Magisk 模块操作按钮会重新核对 SoC 和核心列表，再按设备类型和模式更新规则，下载内容原样写入 `applist.conf`；旧配置中的 `8G3=on` 不会绕过检测。

模块 ID 为 `AppOpt`，安装目录为 `/data/adb/modules/AppOpt`；运行时 cpuset 目录保持 `/dev/cpuset/AkiAppOpt`。设备配置 `confige.txt` 由安装脚本自动生成。首次从旧版升级时完整保留现有规则；已有默认规则基线后，后续升级使用三方合并更新默认规则，同时保留用户的新增、修改和删除。

Action 在 `ghproxy=on` 时通过 `https://gh-proxy.org/` 前缀下载 App/Game 规则；`off`、缺失或无效值均使用 GitHub 直连。更新日志 API 保持直连。开启加速后不自动切换为直连，下载失败、空响应或检测到 HTML 错误页时保留原有规则。可修改安装目录下的 `confige.txt` 切换开关，下次 Action 即生效。

## 目录

```text
module/                    统一 Magisk 模块
module/AppOpt.c             同步的 AkiAppOpt 源码
module/AppOpt_*.h           运行、设置、Web 与规则编辑源码
module/bin/arm64-v8a/       ARM64 成品
module/bin/armeabi-v7a/     ARM32 成品
module/bin/x86_64/          x86-64 成品
module/bin/SHA256SUMS       成品 SHA256 校验清单
module/config_merge.awk     升级时的规则三方合并
module/soc_profile.sh       安装与 Action 共用的 SoC/核数识别
module/vendor/              cJSON 源码及许可证
module/web/                 本地 Web 管理面板
update/                    在线更新元数据
.github/workflows/         校验成品、检查脚本并打包模块
```

## 源码与成品

- 源码同步自 `AkiHaza/AkiAppOpt` 的 `Dev` 分支提交 `1cf20306ad901eb0757f5b99a9b647594eece6c5`，保留 `module/AppOpt.c`、配套头文件及 cJSON 源码供源码追溯。
- 运行程序使用上游官方 Actions 运行 `48976798133` 的 `AppOpt-Aki-1.3.0(211-1cf2030)-211.zip` 成品，版本码为 `211`；下载时已核验 GitHub 提供的产物 SHA256。Web 页面与成品来自同一提交。
- 压缩包中的 ARM32 目录 `armabi-v7a` 映射到本仓库既有的 `armeabi-v7a` 目录，程序内容保持不变。模块仍沿用 `AppOpt` 标识。
- CI 使用 `module/bin/SHA256SUMS` 校验三种架构的成品，并对模块脚本执行 `sh -n` 语法检查；校验通过后按原目录结构打包，不重新编译程序。C 源码及头文件仅保留在仓库中，不进入安装包；Web 页面与 cJSON 许可证随包分发。
- 启动脚本同步上游 watchdog、服务锁和有界日志支持，包含 KernelSU late-load 的实例清理与恢复。PID、锁及日志统一放入权限为 `0700` 的 `run/` 目录，启动时兼容迁移旧版运行文件；日志路径为 `/data/adb/modules/AppOpt/run/AppOpt.log`。

## 运行设置与 Web 面板

首次安装或从没有 `AppOpt.json` 的版本升级时，安装脚本会创建该文件并默认启用 Web 面板。程序首次启动时会补全扫描间隔、cpuset 名称和规则路径。升级时若已存在 `AppOpt.json`，则保留原有设置并备份为 `AppOpt.json.previous`。安装模式及下载加速仍由 `confige.txt` 控制。

刷入并重启后，在本机浏览器访问 `http://127.0.0.1:8889`，即可查看状态、编辑规则和调整运行设置。如需关闭面板，将 `/data/adb/modules/AppOpt/AppOpt.json` 中的 `web_enable` 改为 `false` 后重启；改回 `true` 并重启即可重新开启。Action 按钮继续更新模块根目录的 `applist.conf`。

## 下载与刷入

GitHub Actions 的 Artifacts 直接提供可刷入的 `9.1.zip`，不再将模块 ZIP 再压缩一层。下载后无需解压，直接在 Magisk/KernelSU 的模块安装页面选择该 ZIP；压缩包根目录包含 `module.prop`、`customize.sh` 和 `META-INF/`。在线更新元数据指向 `9.1.0` Release 下的 `9.1.zip`，正式在线更新前需将同一文件发布到该 Release。

## 规则类型

- App：日常应用线程规则。
- Game：游戏线程规则，仅在 Mix 模式下追加。
- 8G3：仅针对 CPU 编号为 0–7 的八核 Snapdragon 8 Gen 3 的固定核心编号规则。
- Common：通用规则会从远端原样写入配置文件，理论上支持多种 SoC。

规则文件修改后由 AkiAppOpt 热加载，无需重启。

模块自带的 `applist.conf` 模板和从 `main` 分支下载的 App、Game 规则采用 [GNU GPLv2](module/LICENSE.config)（`GPL-2.0-only`）许可。模块程序采用 [GNU GPLv3](LICENSE)，cJSON 采用其[原有许可](module/vendor/LICENSE.cJSON)。

## 其他事项

- [SutoLiu 酷安主页](http://www.coolapk.com/u/1842370)
- [作者酷安主页](http://www.coolapk.com/u/27195819)
- [Telegram](https://t.me/RealSimokio)

提交适配时请附上应用或游戏包名、实时线程信息及帧率记录。
