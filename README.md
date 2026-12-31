# AnyCloud（Switch 云盘客户端）

基于 NXKit 框架（borealis UI + NanoVG + libmpv + MuPDF + cpr）实现的网盘客户端，
主要面向 Nintendo Switch（同时支持 macOS 桌面调试）。

目前对接夸克网盘、阿里云盘、115 网盘、百度网盘、天翼云盘，以及局域网 SMB 共享（网络邻居）、
WebDAV 与飞牛私有云（fnOS），可在应用内随时切换。

## 功能

- **多网盘**：夸克 / 阿里 / 115 / 百度 / 天翼189 / 网络邻居(smb)、WebDAV、飞牛私有云，顶部栏显示当前网盘，「我的」页一键切换
- **扫码登录**：在 Switch 上直接绘制二维码，用手机 App 扫码；凭据只保存在本机
- **网络邻居**：直接连接局域网 SMB/CIFS 共享（支持账号密码与匿名），浏览、上传、在线播放、看图与看文档都无需先下载到本机；共享配置填一次即记住，退出登录后仍保留，重连时表单自动填充
- **WebDAV**：连接 Nextcloud、群晖、Alist、nginx-dav 等任意 WebDAV 服务（地址 + 账号，或匿名），浏览、上传、新建、重命名、移动、删除与在线播放均直接走 WebDAV，配置一次即记住
- **文件浏览**：最近 / 全部文件 / 收藏 / 传输 / 我的 五个栏目，逐级进入目录，右上角可刷新
- **继续观看**：「最近」页顶部的横滑卡片汇总没看完的视频，显示封面与剩余时长，一键续播
- **文件搜索**：右上角搜索按钮，在当前目录按关键词过滤；网盘走各自搜索接口，SMB 与 WebDAV 本地遍历
- **视图与排序**：列表 / 网格切换，按时间或名称排序
- **文件操作**：新建文件夹、重命名、删除、跨目录移动
- **收藏**：文件和文件夹都可收藏，跨网盘统一列出并标注来源，点进去直达原目录或直接播放
- **上传**：浏览整张 SD 卡选择文件上传到网盘，进度与结果在「传输管理」中查看，失败可重试
- **下载**：队列下载到 SD 卡，多线程分段，完成后可直接播放，支持 zip 解压
- **视频播放**：libmpv 硬件解码（copy-back）；X 播放设置集中倍速 / 画面比例 / 清晰度 / 响度归一 / 均衡器 / 字幕音轨 / 延迟与字号 / 循环 / 睡眠定时；外挂字幕（SRT / ASS / SSA / VTT）与在线字幕搜索，音轨切换，自动记忆播放进度与设置
- **看电视**：「我的」页的入口卡直达。进入即起播上次的台，频道浮层盖在画面上（左栏分组、右栏频道行带台标与当前节目名），L / R 换台、Y 开合浮层；节目单与台标都走本地缓存；手机扫码也能设频道源并推台
- **音乐播放**：深色歌单界面（左侧旋转唱片与唱臂，右侧当前播放列表，白色描边高亮当前曲目），文件名按「歌手 - 曲名」自动拆分，无损格式带标签，进度条与播放状态随手可用
- **设置中心**：「我的」→ 设置，包含操作提示、系统状态栏、启动动画、开源许可、缓存清理与检查更新
- **开机动画与状态栏**：Switch 风格 Joy-Con 开场动画；首页底部使用与系统一致的状态栏（电量 / 网络 / 时间 / B 返回 / A 确认），二者都能在设置里关闭
- **启动公告**：后台可配置公告，同一设备只弹一次，支持 1 / 3 / 7 天稍后提醒
- **睡眠定时与缓存管理**：30 / 60 / 90 分钟后自动暂停退出；缩略图缓存占用可见、可一键清理
- **错误日志**：崩溃与播放错误记录（系统环境、崩溃调用栈、mpv 解码日志）一键上传，自动脱敏 URL 与本地路径，不含账号与文件名
- **文档阅读**：直接打开 PDF（翻页 / 缩放 / 平移）与 EPUB（自动换行、插图、章节跳转）
- **图片查看**：原图加载，L / R 翻页
- **网络日志**：内置请求记录与状态，排查问题无需电脑
- **版本检测**：启动静默检查更新，设置页可手动检查，并按版本列出更新历史（从商店后台拉取）

桌面版额外提供下载目录选择等调试便利。

## 安装

| 渠道 | 说明 |
| --- | --- |
| [GitHub Releases](https://github.com/xbw12138/AnyCloud/releases) | 下载 `cloud.nro`，放到 SD 卡的 `switch/` 目录，用 hbmenu 启动 |
| [Homebrew App Store](https://hb-app.store/) | 已提交审核，通过后可直接在商店内搜索 AnyCloud 安装与更新 |
| 自建商店 [ecfun.cc](https://ecfun.cc) | 应用内「检查更新」也读取这里的最新版本 |

> 需要已破解（Atmosphere）的主机。首次运行需联网并登录网盘账号。

## 构建

### Switch

推荐用容器构建：与 CI 使用同一镜像，工具链版本不会随本机 pacman 漂移
（本机 `switch-ffmpeg` 升到 7.1-5 后协议里没有 https，编出来的包在线视频全部无法播放）。

```sh
brew install --cask orbstack     # 或 Docker Desktop
docker pull --platform linux/amd64 devkitpro/devkita64:20251117

# 一次性：预热镜像，把 mupdf / libwebp 等依赖装进镜像并提交成 anycloud/devkit-a64，
# 之后每次构建都不再联网装包（否则每次都要重装，且 PDF 与夸克封面可能装不上）。
docker run --platform linux/amd64 --name anycloud-preheat \
    -v "$PWD":/data devkitpro/devkita64:20251117 bash -c "/data/scripts/build_switch.sh"
docker commit anycloud-preheat anycloud/devkit-a64:20251117
docker rm anycloud-preheat

./scripts/build_local.sh          # 之后每次构建只需这一条
```

产物：`build_switch/apps/cloud/cloud.nro`。
注意 `build_switch/` 与 CI 共用，切换镜像后建议先 `rm -rf build_switch` 再编，避免缓存串版本。

#### 本机原生构建（可选，需自行锁版本）

前置：

- [devkitPro](https://devkitpro.org/)（`DEVKITPRO`、`DEVKITARM` 环境变量）
- Switch 版 mpv 及其依赖：`switch-mpv`、`switch-ffmpeg`（需带 mbedTLS 的版本，否则 HTTPS 播放会失败）
- `switch-mupdf` / `switch-mupdf-third`（PDF 渲染，缺失时 PDF 页会提示不支持）
- `switch-libwebp`（夸克封面）、`zlib`（zip 解压）
- libnx、curl、cpr 等 portlibs

```sh
export DEVKITPRO=/opt/devkitpro DEVKITARM=/opt/devkitpro/devkitARM
cmake -S . -B build_switch -DPLATFORM_SWITCH=ON -DPYTHON_EXECUTABLE=/usr/bin/python3
cmake --build build_switch --target cloud.nro -j8
```

产物：`build_switch/apps/cloud/cloud.nro`

> 必须显式指定 `PYTHON_EXECUTABLE`，OpenCC 的构建脚本依赖它。

### macOS 桌面

需要 GLFW、mpv、curl 等依赖。

```sh
cmake -S . -B build_desktop -DPLATFORM_DESKTOP=ON
cmake --build build_desktop --target cloud -j8
```

### 推送到 Switch

通过 USB 直接写入 SD 卡（需要设备端部署 SwLink sysmodule）：

```sh
swlink-cli put build_switch/apps/cloud/cloud.nro /switch/cloud.nro
```

## 按键

| 界面 | 按键 | 作用 |
| --- | --- | --- |
| 通用 | L / R | 切换顶部栏目（最近 / 全部文件 / 传输 / 我的） |
| 通用 | B | 返回：目录内逐级返回上一层，根目录/无子页面时回到左侧版块 |
| 文件列表 | A | 打开文件或进入文件夹 |
| 文件列表 | X | 更多操作（重命名 / 删除 / 移动 / 下载到本机 / 收藏） |
| 文件列表 | Y | 排序菜单 |
| 文件列表 | 右上角按钮 | 刷新、搜索、切换列表/网格视图、上传、新建文件夹 |
| 传输管理 | Y | 进入 / 退出多选 |
| 传输管理 | X | 删除当前记录或选中的记录 |
| 传输管理 | A | 查看任务详情，失败的任务可重试 |
| 播放页 | A | 播放 / 暂停 |
| 播放页 | ← / → | 快退 / 快进 10 秒 |
| 播放页 | ZL / ZR | 快退 / 快进 30 秒 |
| 播放页 | ↑ / ↓ | 音量 + / − 5% |
| 播放页 | L / R | 上一集 / 下一集 |
| 播放页 | X | 播放设置（倍速 / 画面比例 / 清晰度 / 字幕音轨 / 循环 / 睡眠定时） |
| 播放页 | Y | 播放目录（同目录视频） |
| 播放页 | B | 退出播放并保存进度 |
| 音乐页 | A | 播放 / 暂停（↑ / ↓ 选曲后按 A 播放） |
| 音乐页 | ↑ / ↓ | 在播放队列中选曲 |
| 音乐页 | ← / → | 快退 / 快进 10 秒 |
| 音乐页 | L / R | 上一首 / 下一首 |
| 音乐页 | ZL / ZR | 音量 − / + |
| 音乐页 | Y | 随机播放 |
| 音乐页 | X | 播放设置（倍速 / 循环 / 睡眠定时） |
| 音乐页 | B | 返回（可选后台播放） |
| 通用 | R3 | 从「正在播放」浮窗回到播放页 |
| PDF | L / R | 上一页 / 下一页 |
| PDF | 方向键 | 放大后平移画面 |
| PDF | Y / X | 放大 / 缩小 |
| EPUB | L / R、方向键 | 翻页 |
| EPUB | ZL / ZR | 上一章 / 下一章 |
| 图片 | L / R | 上一张 / 下一张 |

## 目录结构

```
apps/cloud/          应用本体（登录、文件列表、传输管理、播放器、文档/图片查看、各网盘驱动）
core/                通用框架：borealis 扩展控件、HTTP 客户端、mpv 封装、i18n、本地存储
library/             第三方库（borealis、cpr、lunasvg、OpenCC 等）
resources/           字体、图标、i18n 文案（随 romfs 打包）
cmake/NXKitApp.cmake 应用打包宏（Switch 下生成 NACP + NRO）
```

## 版本与发布

- 版本号在根 [CMakeLists.txt](CMakeLists.txt) 的 `VERSION_MAJOR/MINOR/REVISION`
- 当前版本 `3.0.0`：放开**后台下载** —— 设置里一键装卸 sysmodule，授权码解锁（一码一设备，扫码进群领），配 Tesla 下载面板；下载这条线补上一串中断 / 续传 / 总大小的修复
- `2.7.6`：修夸克播放（直链打不开 / 一直转圈 / fmp4 转码流误判），并落进「后台播放与后台下载」的 sysmodule（入口先收着，等真机跑通再放）
- `2.7.5`：新增**飞牛私有云**（fnOS）源 —— 复用 WebDAV 实现，填 `http://<nas>:5005` + NAS 账号即可；媒体库走 Jellyfin 那一栏的 8005 端口
- `2.7.1`：主题色换成图标本身那颗蓝紫（`#6759EC` / `#8F83FF`）；「我的」页收紧到一页装下并改成可滚，看电视入口卡与右栏瓦片上下边缘对齐
- `2.7.0`：看电视重做成「画面先行」（进入即起播、频道浮层盖在画面上、L/R 换台）；新增节目单、台标缓存、在线字幕搜索、响度归一与均衡器、字幕调整、手动挑线路；解码收敛为唯一一条硬件 copy-back 路径，设置页那三个开关删掉
- 发布包上传到自建商店 `https://ecfun.cc`（`POST /api/v1/admin/apps/cloud/versions`，form 字段 `file` / `version` / `changelog`）；应用内「检查更新」读取同一接口的 `latest_version`
- 商店详情里的功能介绍通过 `PUT /api/v1/admin/apps/cloud` 的 `description` 字段维护
- GitHub Release 以版本号作 tag（如 `1.8.0`）并附上 `cloud.nro`；Homebrew App Store 上架后会按 Release 自动抓取新版本，无需重复提交表单

## 更新日志

### 2.1.0

- 新增 **SD 卡 HTTP 共享**：手机 / 电脑同局域网打开 `http://<Switch IP>:18080`
  即可浏览、播放、下载与上传卡内文件，支持 4 位 PIN 与带 PIN 的二维码
- 新增网页 **手机遥控器**（`/remote`）、**相册**（`/photos`）与 **推送播放**（`/push`）
- 新增 **配置备份**：导出 / 导入账号、设置与播放记录，导入前自动备份当前配置
- 新增 **播放结束自动连播**（10 秒倒计时，A 立即播放 / B 取消，可在设置关闭）
- 剧集按自然顺序排列并显示 SxxExx 集数标签
- 新增播放链路崩溃黑匣子；修复传输页删除任务后焦点崩溃、播放器退出后定时器残留崩溃
- 设置页重新分组，检查更新与配置备份并入「通用」

### 2.0.5

- 新增 **设置中心**（「我的」→ 设置）：硬件解码开关、解码方式（自动 / 硬件直出 /
  硬件拷贝 / 软件）、低画质解码、操作提示、系统状态栏、启动动画、开源许可、
  缓存清理与检查更新，解码相关设置重启后生效
- 新增 **Switch 风格开机动画**：两只 Joy-Con 滑入 + 标题淡入，可在设置关闭；
  公告与更新弹窗会排队到动画结束后再弹出
- 首页四个栏目底部新增 **系统状态栏**：电量 / 网络 / 时间 + B 返回 / A 确认，
  直接使用系统 BottomBar，样式与切换网盘弹窗一致
- 新增 **启动公告**：后台可配置，同一设备只弹一次，支持 1 / 3 / 7 天稍后提醒
- 新增 PV / UV 使用统计上报（随机设备标识，仅上报版本与页面，不含隐私数据）
- 新增 **文件搜索**：当前目录按关键词过滤，网盘走各自搜索接口
- 新增 **播放设置记忆**（音量 / 倍速 / 画面比例 / 字幕开关）、**睡眠定时**
  （30 / 60 / 90 分钟）与 **封面缓存清理**
- **错误日志**增强：保留 PC / LR / SP / FP、固件与内存信息、mpv 解码错误，
  URL 与本地路径自动脱敏；仅在上次异常退出时附带系统崩溃报告
- 播放按键收敛：X 打开播放设置（倍速 / 画面比例 / 清晰度 / 字幕音轨 / 循环 /
  睡眠定时），Y 打开播放目录；操作指南补充音乐播放按键
- 修复启动动画结束时的焦点悬空崩溃、公告与更新弹窗在开屏动画期间无法选中的问题
- 修复 libsmb2 随机数并发初始化导致的 SMB 播放偶发崩溃

### 2.0.4

- 新增 **WebDAV** 数据源：地址 + 账号（或匿名）连接 Nextcloud、群晖、Alist、
  nginx-dav 等任意 WebDAV 服务；浏览、上传、新建文件夹、重命名、移动、删除，
  视频 / 音乐直接串流，PDF / EPUB / 图片直接打开
- 音乐播放页按 B 返回时弹窗询问「后台播放 / 退出播放」，不再一律留在后台
- 修复歌曲自然播完后回到列表仍显示「正在播放」浮窗的问题

### 2.0.3

- 修复从「正在播放」浮窗回到播放页后，L / R 切歌仍播放原来那首的问题

### 2.0.2

- 修复 PDF 记忆页码在 SD 卡上写入失败（每次打开都停在第 2 页）

### 2.0.0

- 音乐播放器重做为全屏唱片界面：旋转唱片、唱臂、右侧播放列表与进度条
- 音乐支持后台播放，离开播放页后右下角显示「正在播放」浮窗，按 R3 回到播放页
- 从浮窗返回时无缝续播：不再重新解析地址与缓冲，切歌恢复正常
- PDF 记住上次阅读页码，下次打开直接翻到该页
- 修复文件列表分页加载时摇杆焦点偶尔跳回顶部的问题

### 1.9.5

- 播放页 ↑/↓ 改为调节 **Switch 系统音量**（快速设置里的音量条），自动跟随
  当前输出（扬声器 / 耳机 / 电视）；系统服务不可用时回退为只调播放器音量

### 1.9.4

- 「我的」页新增「更新历史」：从商店后台拉取全部已发布版本，按版本号与日期
  列出更新说明，可直接在机内查看

### 1.9.2

- 播放页 ↑/↓ 改为调节音量（每次 5%，OSD 显示当前音量），进度仍可用
  ←/→ 10 秒、ZL/ZR 30 秒调节
- 播放页按键提示与「操作指南」同步更新

### 1.9.1

- 修复更新提示弹窗：更新说明不再挤成一行，长文本按对话框宽度自动换行，
  标题、更新内容与底部提示分层显示

### 1.9.0

- 新增 **网络邻居（SMB）** 数据源：直接连接局域网 SMB/CIFS 共享（账号密码或匿名），
  浏览 / 上传 / 新建文件夹 / 重命名 / 删除 / 移动，视频、音频、图片、PDF、EPUB 直接打开
- 播放与看图走本地 HTTP 桥接（127.0.0.1 + Range），拖动进度、按需读取，无需整份下载
- 共享配置保存到本机，重启或退出登录后仍会预填，重连只需按一次「连接」
- 修复登录成功后「我的」页面账号状态不刷新（需要切 tab 才更新）的问题
- 修复退出登录会把 SMB 共享配置一并清空的问题；退出提示改为「重新配置连接」

## 关注与反馈

- 抖音：**爱柯基**，抖音号 `40054844563` —— 真机演示、版本更新与使用技巧
- 问题与建议：[GitHub Issues](https://github.com/xbw12138/AnyCloud/issues)

<img src="promo/douyin-qr.png" width="200" alt="打开抖音扫码关注 爱柯基">

（宣传海报：[抖音竖版](promo/AnyCloud-2.5.0-poster-douyin.png) · [横版](promo/AnyCloud-2.5.0-poster-landscape.png)）

## 许可证

[MIT](LICENSE) © 2026 xbw12138

## 运行时数据

| 平台 | 路径 |
| --- | --- |
| Switch | `sdmc:/switch/nxkit/` |
| 桌面 | 运行目录下的 `nxkit_data/` |

包含：

- `config.json`：Cookie、设置（含公告已读与稍后提醒状态）
- `recent.json`：最近观看记录
- `error/error.log`：错误日志（设置 → 诊断 → 错误日志，可一键脱敏上传）
- `qr_debug.log` / `mpv.log`：调试日志（排查播放问题时非常有用）

## 文案与图标

- 文案：`resources/i18n/{zh-Hans,en-US}/cloud.json`
- 应用图标：`resources/img/cloud-icon.jpg`（256×256 JPEG）
- 应用名与作者在 `apps/cloud/CMakeLists.txt` 中通过 `DISPLAY_NAME` / `AUTHOR` 指定

## 致谢

- NXKit 框架
- [borealis](https://github.com/xfangfang/borealis) UI 库
- [wiliwili](https://github.com/xfangfang/wiliwili) 的播放与构建方案参考
- [MuPDF](https://mupdf.com/) 提供 PDF 渲染
