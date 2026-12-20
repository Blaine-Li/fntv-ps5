# fntv-ps5 开发与实机验证

## 本地构建

- `app/scripts/build.sh` 构建 PS5 应用，`app/tests/host/` 提供主机测试。先运行覆盖变更的离线测试，再核对编译日志、ZIP、PFS 和 ELF 导入。应用的内核依赖应为 `libkernel.sprx`。
- `scripts/log.sh` 把开发构建发送的 UDP 日志写入 Git 忽略的 `build/console.log`。开发构建可根据 `PS5_HOST` 选择 Mac 的局域网地址，正式构建关闭该日志目的地。
- 每个 issue 或 PR 用描述清晰的独立分支。PR 记录初始状态、复现或验证步骤、预期结果和失败判据。依赖 PS5 的播放改动在取得实机结果前保持草稿状态。
- 凭据、账号、服务器地址和原始捕获只保存在本地。Jellyfin 或 Emby 联网测试只对用户服务器做只读检查，写入测试使用专用测试服务。

## 部署到 PS5

`scripts/deploy.py` 通过 FTP 把构建结果传到 `/data/homebrew/PPSA98463`。首次安装使用暂存目录，更新时在现有目录中原地覆盖文件。当前脚本会提示确认关闭应用，尚无法凭主机状态独立验证应用已关闭，也不比较远端文件和构建结果。

ShadowMount Plus 管理标题注册和进程生命周期。部署前由实机操作者按 PS 键彻底关闭应用并确认。保持现有挂载目录和其中的标题 ID，严禁覆盖正在运行的应用。网络连通、FTP 可用或日志无输出均不足以证明应用已关闭。状态不明、崩溃、系统弹窗或进入系统设置与商店时停止本次实机操作，请操作者核对后再继续。

## 一轮实机验证需要记录什么

1. 固定要测试的构建目录，记录 Git 版本、构建模式、文件校验值和 PS5 固件与加载器版本。
2. 确认应用关闭，记录部署与启动结果。每轮只测一个确定的软件包和一个场景，并为操作设定时间上限。
3. 按测试步骤采集所需的应用日志、加载器或内核日志、截图和观察结果。分享材料前遮蔽凭据、账号及服务器地址。
4. 关闭应用并确认资源释放。将结果记为「通过」「失败」「证据不足」或「未运行」。截图用于验证界面，音频、HDR 输出及系统弹窗由操作者或采集设备确认。

首个试点可用开发构建测试导航：启动应用、进入首页、打开一个媒体库、保存日志和画面、关闭并确认可以再次部署。播放回归另设测试场景，例如长 GOP HEVC 连续快进、HDR10/HLG 输出切换和不同账户的续播结果。

## 后续工具工作

1. **先增强手动部署。** 增加离线校验和 dry run，提前校验标题 ID、必要文件和哈希。上传可先用临时文件，再原地切换并回读验证。把 `eboot.bin` 和 `sce_sys/param.json` 放到最后。主机侧用模拟 FTP 覆盖缺文件、传输中断和部分上传场景。
2. **再验证自动化的生命周期。** 检查 ShadowMount 的标题状态证据，使用本地互斥锁和有上限的等待。把每轮原始材料写入 Git 忽略的 `build/test-runs/<时间戳>/`。在同一台机器上完成两轮可验证的安装、启动、采集和关闭后，再考虑加入日常流程。
3. **最后补输入与画面采集。** `app/src/nuvio_input.c` 有输入注入接口，当前 `app/src/jelly5_bridge.cpp` 的命令入口仍是空实现。若引入开发命令通道，应显式启用，只接受允许的输入及有限时长，优先使用回环地址，并从正式包排除。系统界面仍用人工观察或 HDMI 采集检查。

| 技术参考 | 拟采用的做法 |
| --- | --- |
| [ps5-homebrew-dev-protocol](https://github.com/blackbearreloaded/ps5-homebrew-dev-protocol) | 参考标题生命周期、互斥锁和实机记录格式，先核对当前环境。 |
| [ps5-native-app-boilerplate](https://github.com/blackbearreloaded/ps5-native-app-boilerplate) | 参考上传临时文件、dry run 和权限校验。 |
| [Nuvio-PS5](https://github.com/theghostonline/Nuvio-PS5) | 参考开发命令通道、HDR 画面采集和输入注入。 |
| [ps5-mcp](https://github.com/leolobato/ps5-mcp) | 有 HDMI 采集卡时作为可选验证工具。 |
| [chiaki-ng](https://github.com/streetpea/chiaki-ng) | 条件允许时用 Remote Play 看主机界面，画面传输用于观察 UI。 |
| [ps5-forwarder-manager](https://github.com/heydemoura/ps5-forwarder-manager) | 参考基于应用数据目录的一次性输入脚本。 |

实际采用外部代码时核对许可证，并保留作者与版权声明。
