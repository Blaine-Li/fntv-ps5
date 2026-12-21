<p align="center">
  <img src="docs/media/icon.png" alt="飞牛影视" width="160">
</p>

# 飞牛影视 · fntv for PS5

`fntv-ps5` 是基于 [Jelly5](https://github.com/02dnot/Jelly5) 的开源 PS5 媒体客户端。支持飞牛影视（fnOS）、Jellyfin 和 Emby，在电视上浏览自己的媒体库，用手柄控制播放。界面由 GPU 原生绘制，播放使用 EVO/Nuvio 引擎。

## 功能

- **媒体库**：首页推荐、继续观看、下一集、最近添加、电影与剧集详情、分类、筛选、字母跳转和全库搜索。
- **多账号**：保存多台服务器和多个账号，可在个人资料页切换。界面可跟随 PS5 系统语言，也可手动切换。
- **播放**：支持多版本、音轨和字幕切换、章节、进度预览、跳过片头、自动连播、倍速、音频延时和夜间模式。在线字幕、自动对时、进度预览和跳过标记取决于片源与服务器支持。
- **音乐与直播**：音乐支持后台播放、队列、随机、循环和歌词。直播支持电子节目单、换台以及服务器允许的录制功能。
- **PS5 控制**：支持 DualSense、PlayStation 媒体遥控器和电视 HDMI-CEC；兼容屏幕可使用 120 Hz。
- **PS VR2**：支持虚拟影院、部分 3D 和 180°/360° 视频，以及随转头定位的虚拟扬声器。
- **Seerr**：可选的影片发现、搜索、请求和进度跟踪。需要独立的 Seerr 服务。

## 安装与更新

需要一台已具备自制应用运行环境的 PS5、ShadowMount+、文件上传工具，以及一台 PS5 能访问的媒体服务器。可使用 [ps5upload](https://github.com/phantomptr/ps5upload) 或现有 FTP 客户端传文件。

1. 下载 [Releases](../../releases) 中的 `fntv-ps5-<版本号>.zip` 并解压。
2. 把 `PPSA98463` 文件夹上传到 `/data/homebrew/`。安装后应能看到 `/data/homebrew/PPSA98463/eboot.bin`。
3. 等 ShadowMount+ 注册标题，在 PS5 的「媒体」区打开应用。中文系统显示「飞牛影视」，英文系统显示「fntv for PS5」。
4. 从发现列表选服务器，或手动输入媒体服务地址并登录。以飞牛为例，可填 `http://<飞牛地址>:8005`，端口以你的飞牛设置为准。

ZIP 内同时提供 `PPSA98463.ffpfsc`，供支持 PFS 镜像的加载器使用。文件夹方式和镜像方式择一安装。

**更新时，先按 PS 键彻底关闭应用。** 等应用关闭后，把新版文件覆盖到现有 `/data/homebrew/PPSA98463/`。保留目录本身及其挂载关系，每个标题 ID 在 `/data/homebrew/` 下只留一份。新标题 `PPSA98463` 与上游 Jelly5 的 `PPSA99505` 分开注册。

卸载时，关闭应用后删除 `/data/homebrew/PPSA98463`。本地设置、账号和图片缓存存放在应用的数据目录 `/download0/jelly5`。

## 连接服务器

| 服务 | 连接方式与差异 |
| --- | --- |
| 飞牛影视（fnOS） | 使用飞牛影视媒体服务的地址，通过用户名和密码登录。发现列表和设置显示「飞牛影视」，兼容接口返回的 Jellyfin 版本号会省略。 |
| Jellyfin | 支持用户名和密码，服务器启用 Quick Connect 时可扫码授权。服务器支持时可使用 SyncPlay、媒体分段和首页栏目定制。 |
| Emby | 使用用户名和密码。应用会尝试反向代理常用的 `/emby` 路径。进度预览依赖服务器生成缩略图，部分直播、转码和片头标记功能取决于 Emby Premiere。 |

如果局域网发现列表没有服务器，可手动输入地址。Jellyfin 网络发现使用 UDP 7359，Docker 部署时应按服务器配置开放该端口。影片或剧集有多个版本时，可在详情页或播放器中选择。

## 常用操作

| 按键 | 浏览界面 | 播放器 |
| --- | --- | --- |
| ✕ | 确认 | 播放、暂停、确认 |
| ○ | 返回 | 先隐藏控制层，再退出播放 |
| 方向键 | 移动焦点 | 显示控制层，左右跳转约 10 秒 |
| L1 / R1 | 切换标签 | 切换章节，直播时换台 |
| L2 / R2 | 字母跳转，节目单按日切换 | 快退、快进 |
| △ | 搜索 | 剧集、章节或直播频道 |
| □ | 排序、筛选或收藏频道 | 音轨与字幕 |
| Options | 打开条目菜单，长按打开库筛选 | 显示控制层 |
| L3 | — | 播放信息，PS VR2 中打开格式面板 |
| R3 | 长按切换 PS VR2，短按重新对正 | 同左 |

启用 PS5 的 HDMI 装置连结和电视端的 CEC 后，也可以用电视遥控器导航。

## 播放兼容与平台限制

- **视频**：H.264、HEVC 和支持的 VP9 片源可使用硬件解码。AV1 使用 CPU 解码，4K AV1 当前限 30 fps。超出本机能力的片源是否可播放，取决于媒体服务器的转码能力。
- **HDR**：支持 HDR10 和 HLG。Dolby Vision Profile 5 在 GPU 上重建为 HDR10，其他支持的 Dolby Vision 流使用兼容基底层。没有原生 24 Hz 输出，画面在 60 Hz 或 120 Hz 下呈现。
- **音频**：支持 AAC、FLAC、Opus、AC-3、E-AC-3、TrueHD 和 DTS 等格式。开启 HDMI 直通后，接收设备支持的 48 kHz Dolby Digital、Dolby Digital Plus 和 DTS Core 可走直通。TrueHD 和 DTS-HD MA 解码为多声道 PCM。
- **字幕和容器**：支持内封及外挂字幕，包括 SRT、ASS/SSA、PGS 和 WebVTT。常见容器包括 MKV、MP4 和 TS/M2TS。支持程度以实际片源为准，蓝光目录和 ISO 不作为原盘导航播放。
- **直播**：支持服务器提供的 MPEG-TS 或 HLS。换台、节目单、录制和频道权限取决于所连服务器。

## 构建与验证

支持 macOS 和 Linux。仓库的脚本会准备 PS5 Payload SDK、pacbrew 和 AV1 构建依赖。macOS 使用 Homebrew 安装的 Bash 5、LLVM、LLD、Coreutils、NASM、Meson、Ninja 和 pkgconf；Linux 依赖及版本检查见 `scripts/setup-toolchain.sh`。

在仓库根目录准备工具链，然后从 `app/` 构建。

```sh
bash scripts/setup-toolchain.sh
cd app
eval "$(../scripts/setup-toolchain.sh --env)"
bash scripts/build.sh --release
```

macOS 可用 `"$(brew --prefix)/bin/bash" scripts/build.sh --release` 确保使用 Homebrew Bash。构建结果在 `app/build/app/`。应用开启「检查更新」后会查询 [Blaine-Li/fntv-ps5 的 Releases](https://github.com/Blaine-Li/fntv-ps5/releases)。其他 fork 可在构建时设置 `FNTV_GITHUB_REPOSITORY=账号名/fntv-ps5`，设为空值可取消该功能。

无需媒体服务器即可运行 `app/tests/host/routes.sh`、`letters.sh`、`home_sections.sh`、`input.sh` 和 `subsymbols.sh`。提交问题时，请附 PS5 固件、加载器、媒体服务器版本及复现步骤。播放问题可加上 L3 面板里的编码、分辨率和播放方式。实机工作流见 [开发与实机验证](docs/DEVELOPMENT.md)。

## 数据与网络

应用将账号会话、设置和缓存保存在本地。它连接你指定的媒体服务器及已启用的 Seerr。使用图片直连 TMDB 或开启检查更新时，才会访问对应的服务。正式构建关闭开发 UDP 日志。

## TODO

- 长期终极方案：等将来具备 `amdllpc` 编译环境后，把 EWA + 方向滤波做成片元着色器，零 CPU 耗时、零 4K 纹理膨胀。
- 着色器内动态色彩矩阵 / 色域切换（BT.601 / BT.709 / BT.2020）：需具备 `amdllpc` 环境并取回或重写 `video_yuv_nv12*` / `video_yuv_p010*` 的 `.pipe` 源码。
- GPU 运动自适应反交错（替代当前 8-bit 原地混合 `blend_fields()`，并支持 10-bit 隔行）：需具备 `amdllpc` 环境并重建视频 `.pipe` 着色器。
- 高卡片液态玻璃与圆角统一由 `liquid_glass.pipe` / `liquid_glass_pq_out.pipe` 着色器绘制（替代当前的 9-slice 贴图方案）：需具备 `amdllpc` 环境重编 `.pipe.h`。
- HDR10 静态元数据（Mastering Display / MaxCLL / MaxFALL）透传：取决于 PS5 显示输出接口（`sceVideoOut`）支持情况。
- HDR10+（ST 2094-40）动态元数据：需解析 SEI 动态元数据并配合 PS5 端透传，或在 GPU 上改用新的 HDR `.pipe` 着色器做逐帧色调映射。
- Dolby Vision Profile 7 增强层（EL / NAL 63）与动态 RPU（NAL 62）合成（当前硬解仅播 HDR10 基底层）：需增强层解码与 HDR 视频 `.pipe` 着色器合成。

## 致谢与许可

本项目源自 [Jelly5](https://github.com/02dnot/Jelly5)，并沿用 [Nuvio PS5](https://github.com/theghostonline/Nuvio-PS5)、[EVO Player](https://github.com/sainsaji/EVO-PLAYER-PS5) 和 [PS5 Payload SDK](https://github.com/ps5-payload-dev/sdk) 等项目的成果。其他贡献、依赖与原始版权声明见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

源码采用 [GPL-3.0-or-later](LICENSE) 发布。本项目由社区维护，媒体来自用户配置的服务器。软件按许可条款提供，实机环境和片源的兼容性以实际测试为准。
