# DR Reader

Windows 本地 EPUB / PDF 阅读器。C++20 + Win32 / Direct2D / DirectWrite + WebView2，不使用 Electron、Node.js 运行时或 Python 解析 EPUB。书库、笔记和阅读进度都保存在本机。

## 安装

需要 Windows 10/11 x64 和 [Microsoft Edge WebView2 Runtime](https://developer.microsoft.com/microsoft-edge/webview2/)（Windows 11 已自带）。

通过 [Scoop](https://scoop.sh/) 安装：

```powershell
scoop bucket add yldm https://github.com/yldm-ai/scoop-bucket
scoop install yldm/dr-reader
```

或从 [Releases](https://github.com/yldm-ai/dr-reader/releases) 下载 `DRReader-<版本>-windows-x64.zip`，解压后运行 `dr-reader.exe`。请保持同目录下的 `web/` 和 `resources/` 一起使用。

## 快速上手

1. 首次启动会添加原创示例书《给阅读留一盏灯》，可以直接打开体验。
2. 点“添加电子书”（Ctrl+O）导入自己的无 DRM EPUB、PDF 或 Kindle 电子书（MOBI / PRC / AZW / AZW3），也可以把这些文件或文件夹拖进书库。PDF 导入后由 pdf.js 读取一次页数、目录、封面和每页文字。文件选择窗口中按住 Ctrl 或 Shift 可多选，单本失败不影响其余图书，完成后统一显示失败原因。
3. 点击封面开始阅读。按 `F8` 打开阅读设置，调整字体、字号、行距、主题和翻页方式。
4. 选中正文会弹出菜单：高亮、下划线、记笔记、复制、书内搜索、查词典、问 AI。
5. 进度自动保存，下次从书库“继续阅读”即可回到原处。

也可以从命令行打开：

```powershell
dr-reader.exe "D:/Books/example.epub"
dr-reader.exe --shell direct2d
dr-reader.exe --shell mica --data-dir "D:/ReaderData"
```

### 快捷键

| 操作 | 快捷键 |
| --- | --- |
| 导入电子书 | Ctrl+O |
| 搜索书库 | Ctrl+K |
| 本节查找 | Ctrl+F（阅读时）；Enter / Shift+Enter 或 F3 / Shift+F3 切换匹配 |
| 全书搜索 | Ctrl+Shift+F（阅读时） |
| 翻页 | ← / → / PageUp / PageDown，或点击页面左右区域 |
| 阅读设置 | F8 |
| 隐藏 / 显示标题栏 | Alt+Enter |
| 全屏 | F11 |
| 关闭弹层 / 退出全屏 / 返回书库 | Esc |

隐藏标题栏时窗口大小、位置和正文位置不变，保留阴影、圆角、贴靠和调整大小；可用 Win+方向键或 Alt+空格移动窗口。隐藏工具栏后，点击正文中央或把鼠标移到顶部可临时显示书库、阅读设置和退出全屏入口。

## 功能

- **书库**：网格 / 列表、封面、书名 / 作者搜索、排序、作者筛选、最近阅读、未读 / 已读筛选、分类。右键图书可打开阅读、导入 / 导出笔记、添加至分类（含新建分类），也可确认后删除图书及其阅读数据（保留原始 EPUB 文件）；支持批量删除。
- **排版**：目录、上下滚动 / 左右翻页、单页或双页（窗口窄于 640px 自动回到单页）；字体、字号、字重、行距、段距、字距、首行缩进、对齐、正文宽度、上下左右留白、原书样式开关，以及明亮 / 纸张 / 夜间主题。可分别隐藏工具栏、目录、章节标题、翻页栏和进度条，或一键“只看正文”。
- **翻页动画**：平移、覆盖、淡入淡出，基于 [StPageFlip](https://github.com/Nodlik/StPageFlip) 的软纸卷页与硬纸翻页，基于 [grabfold](https://github.com/javocsoft/grabfold) 折痕几何的折页（可从角或整条外侧边缘翻起）；另有彩色圆环、翻开书本、封面展开等开书动画。动画可在应用设置中关闭。
- **笔记与高亮**：五色高亮、下划线、笔记编辑 / 删除、标注列表、书签；重排后用文本锚点恢复位置。
- **查词典**：在 [DR Dict](https://github.com/yldm-ai/dr-dict) 置顶弹窗中查选中的文字，弹窗出现在选中文字正下方。DR Dict 已在运行时直接交给它；否则按其注册的 App Paths 启动 `dr-dict.exe --lookup`，因此需要先运行过一次 DR Dict。也可以用默认浏览器或自定义查词网站查词。
- **AI 问书**：侧栏“问书”标签中就当前这本书提问，选中正文后点“问 AI”可附上原文。回答由本机已安装并登录的 Codex、Claude Code、opencode、豆包、WorkBuddy（CodeBuddy Code）或 pi 生成，可在应用设置中选择，也可指定程序路径或接入兼容 Claude Code 协议的自定义 CLI；问题里写“全书”或 `/全书` 可检索整本书，写“联网”或 `/联网` 可让 AI 上网查资料。对话保存在这本书的阅读数据中，可在“历史”中找回。提问时，选中的文字、阅读位置附近的正文和对话会发送给该工具连接的模型服务。
- **搜索**：参照 VS Code 区分两种查找。Ctrl+F 在阅读区右上角打开查找栏，在当前章节中查找（PDF 为整份文档），所有匹配以浅琥珀色常亮标出，当前匹配颜色更深，并显示“第几处 / 共几处”，切换时自动翻到所在页。Ctrl+Shift+F 打开侧栏全书搜索（C++ 本地检索，英文不区分大小写，逐处列出匹配、按章节分组，最多 500 处）；点击结果会跳到这一处并让关键词闪烁几下后淡出。
- **窗口**：系统云母（Windows 11 22H2+）或 Direct2D 自绘标题栏，可在设置中即时切换，支持 DPI 缩放和系统贴靠。

应用设置与阅读设置分开：应用设置控制界面主题、标题栏外壳、动画、选词菜单、AI 工具和自定义查词网站；阅读设置只影响正文。

## 笔记备份与恢复

右键图书选择“导出笔记与对话”，默认保存 `.drnotes` 备份；也可在保存窗口中选择 Markdown，供阅读和分享。右键同一本书选择“导入笔记与对话”，即可从 `.drnotes` 恢复高亮、下划线、笔记和 AI 问书对话，完成后显示新增和跳过的数量。

备份保留完整的文字定位、颜色、样式、唯一 ID 和创建 / 修改时间，只接受同一原始 EPUB、相同章节布局的备份；重复 ID 跳过并保留本地版本。导入使用 SQLite 事务，有任一无效记录时全部回滚。备份最多 10000 条、32 MiB。详细格式见 [笔记文件格式](docs/notes-format.md)。

## 数据位置

默认在 `%LOCALAPPDATA%/DRReader`，可用 `--data-dir` 指定独立目录。从带包标识的应用启动时，Windows 可能重定向到该包的 LocalCache；设置底部会显示实际书库路径。

```text
config.toml                    应用设置、阅读设置、排序规则与启动窗口比例
reader.sqlite3                 SQLite 标注、笔记、书签与 AI 问书对话
books/<content-id>/book.json   元数据、目录与阅读进度
books/<content-id>/content/    解包资源、拆分后的 XHTML
books/<content-id>/search/     C++ 提取的每节纯文本
webview-profile/               WebView2 用户数据
```

原始 EPUB 不会被修改。关闭应用后可直接编辑 `config.toml`：`[window]` 的 `widthRatio = 0.6` 和 `heightRatio = 0.75` 控制启动窗口占当前屏幕的比例，`[application]` 的 `librarySort` 支持 `added`、`read`、`title`、`author`。旧版 `settings.json` 和 JSON 书签会在首次启动时自动迁移。

## 当前边界

当前针对无 DRM、可重排 EPUB 与 PDF；无 DRM 的 MOBI / AZW3 导入时转换为 EPUB 再解析（Topaz、KFX 与 DRM 加密的 Kindle 书会给出明确提示并拒绝）。PDF 按原页显示（单页、双页或连续滚动），支持目录、进度、书签、书内搜索、选词查词 / 复制 / AI 问书，以及高亮、下划线和笔记（跨页的文字按页分成多条标注；一条笔记需选在同一页内；导出的 Markdown 按 PDF 目录分组并注明页码）。扫描版 PDF 没有文字层，不做 OCR，因而不能搜索、选词和标注。尚未实现漫画 / 固定版式 EPUB、竖排 / RTL 分页和云同步。分页位置采用“章节 + 相对位置”，改变字号后恢复到附近位置，不是 EPUB CFI。标注使用 UTF-16 文本偏移和前后文重定位，跨多个不同结构节点的复杂选区仍可能无法稳定恢复。
拆分参考 calibre 的处理思路，独立用 C++ 实现，**不是 calibre 转换管线的等价移植**：尚无完整 CSS cascade、复杂选择器、`@import` 和损坏 HTML 修复；巨型段落、表格、SVG、pre 等保持完整。字体混淆暂不解码；解析到明确 DRM 时拒绝导入。书籍脚本被移除并在 sandbox iframe 内禁用；资源从本地虚拟主机提供，不启动 HTTP 服务器。细节见 [架构说明](docs/architecture.md)。

## 从源码构建

需要 Windows 10/11、Visual Studio 2022 或更新版的“使用 C++ 的桌面开发”工具链、Windows SDK、CMake 3.25+、Node.js 22.18+、pnpm 12 和 WebView2 Evergreen Runtime。C++ 依赖由 CMake 下载固定版本，前端依赖由 pnpm 锁文件固定；首次配置需要联网，不需要 vcpkg。

```powershell
pnpm install --frozen-lockfile
cmake -S . -B build -A x64
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
pnpm test
pnpm test:browser
```

也可以运行 `./scripts/build.ps1`；`CMakePresets.json` 的预设对应 Visual Studio 2026，使用 VS 2022 时执行上面的通用命令或向脚本传 `-Generator 'Visual Studio 17 2022'`。`./scripts/package.ps1` 生成便携目录。

- CMake 在前端源码变化时自动运行 `pnpm build`，将 `dist/` 复制到程序的 `web/` 目录，运行时无需 Node.js。
- `pnpm dev` 用于样式开发与热更新；书库、SQLite 和系统字体枚举仍由桌面程序提供。
- `pnpm test:browser` 使用本机 Edge 的独立无界面进程测试源码和生产包，结果保存到 `build/browser-tests/`；可通过 `DR_EDGE_PATH` 指定 Chromium / Edge 路径。
- Logo：`resources/dr-reader.svg` 是原始矢量图；安装 ImageMagick 后运行 `./tools/generate_icon.ps1` 重新生成 PNG 和 ICO。

```text
app/          应用组合、COM 生命周期、WebView2 宿主、消息桥、串行后台任务
ui/           不依赖业务的 Win32 / Direct2D / DirectWrite 窗口外壳
engine/       不依赖 WebView2 的 C++ EPUB、DOM 拆分、书库、检索、SQLite 标注与设置
web/          TypeScript 书架和阅读器；Vite 入口与严格类型的通用组件
resources/    SVG / PNG / ICO logo 和可再分发的原创示例 EPUB
tests/        C++ 集成测试，运行时生成 EPUB / 恶意 ZIP 测试夹具
tools/        无界面 EPUB 导入检查工具 dr-epub
scripts/      本地构建、打包、示例书生成
docs/         架构、拆分策略与验证记录
```

## 致谢

DR Reader 使用或参考了以下项目，感谢它们的作者与贡献者：

- [pugixml](https://github.com/zeux/pugixml)、[nlohmann/json](https://github.com/nlohmann/json)、[toml++](https://github.com/marzer/tomlplusplus)、[miniz](https://github.com/richgel999/miniz)（均为 MIT）与 [SQLite](https://www.sqlite.org/)（公有领域）：EPUB 解析、设置、解压与数据存储。
- [PDF.js](https://github.com/mozilla/pdf.js)（Apache-2.0）：PDF 渲染、文字层、目录与书内查找。
- [StPageFlip](https://github.com/Nodlik/StPageFlip)（MIT，Nodlik）：软纸 / 硬纸翻页，修改后随源码位于 `web/vendor/page-flip`。
- [grabfold](https://github.com/javocsoft/grabfold)（MIT，JavocSoft）：折页的折痕几何，随源码位于 `web/vendor/grabfold`。
- [Material Symbols](https://github.com/google/material-design-icons)（Apache-2.0，Google）：界面图标。
- Python `html.entities` 的 HTML5 命名字符表（PSF License）。
- [Microsoft WebView2 SDK](https://www.nuget.org/packages/Microsoft.Web.WebView2)。
- [MyKeymap](https://github.com/xianyukang/MyKeymap)（xianyukang）：开书动画参考了其 `examples/SoundControlAnimation/main.cpp` 中的五层彩色圆环效果，本项目用 Canvas 2D 重现。
- missarray 的 [Book opening animation (pure css)](https://codepen.io/missarray/pen/oQmgzW)：分层开书场景的灵感来源。
- [calibre](https://calibre-ebook.com/)（GPL-3.0）：EPUB 拆分思路的参考；Kindle（MOBI / AZW3）读取由 calibre 的 MOBI 输入代码移植为 C++（ngine/src/mobi.cpp，GPL-3.0），运行时不依赖 calibre。
- Neat Reader 与 Starrea：界面布局参考；MSIME-Windows（同作者项目）：`ui/` 分层、标题栏命中测试、DPI 处理及 `scripts/convert-png-to-ico.ps1`。
- [Vite](https://vite.dev/)、[TypeScript](https://www.typescriptlang.org/) 与 Playwright：构建与测试工具。

完整说明与版本见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

## 许可证

本项目以 [GNU 通用公共许可证第 3 版（GPL-3.0-only）](LICENSE) 发布。随源码分发的第三方组件保留各自的许可证。
