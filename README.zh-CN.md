# OT2 Mobile

**在 Apple 芯片上原生运行 Nintendo Switch 游戏，提供经典 Metal 兼容后端。** 本项目是 [nxnative](https://github.com/seedds/nxnative) 的分支，最初为《八方旅人 II》开发，现在也持续适配和测试《Hades II》（哈迪斯 II）。游戏自己的 ARM64 程序直接在 Apple 芯片上执行，共享宿主负责 Switch 系统服务和 Metal 图形处理。经典 Metal 后端面向 **macOS 15 / iOS、iPadOS 18**，无需等待 Metal 4。

保留 OT2 Mobile 项目名称，通过同一运行核心、独立游戏配置、独立 Xcode 工程和应用包支持多款游戏，不为每款游戏重复维护一份底层代码。

平台：Apple 芯片 Mac · iPhone/iPad · ARM64 iOS 模拟器 · 许可：MIT · **需自备游戏文件**

English: [README.md](README.md)

## 当前状态

以下是本分支自身的验证结果，不代表继承自 nxnative 的所有游戏配置均已适配经典 Metal：

| 游戏及实测版本 | Mac | iOS 模拟器 | 真机 |
|---|---|---|---|
| **八方旅人 II 1.1.1** | 已通过早期剧情、首场战斗、存档读档；有声音，约 30 FPS | 尚未验证 | 早期 iPhone 18 Pro 实测进入村庄场景，约 30 FPS；长时间游玩未验证 |
| **哈迪斯 II 1.0.137848 (`v589824`)** | 强制 Tier 1 的短测进入 Erebus，约 30 FPS | **32 分钟实际游戏长测，29.97 FPS**，未观察到崩溃或 GPU 命令缓冲错误 | A12 目标的未签名 iOS 18 构建通过；**A12X 真机游戏运行尚未验证** |

设备默认编译目标为 A17（`apple-a17`）；`DM_IOS_CPU=apple-a12` 是面向老设备的实验性编译选项，不代表已经验证硬件兼容性。安装、免费 Personal Team 签名、性能数据及真机验收步骤见 [Hades II 专属指南](docs/hades-ii.md)（英文）。

Hades II 模拟器长测的 NVN 提交耗时中位数由 27.924 ms 降至 2.589 ms，帧时间 P99 由 41.691 ms 降至 35.274 ms。这是宿主编码开销的改善，不是 A12X 真机 GPU 性能实测。

## 八方旅人 II 运行画面

<p align="center">
  <img src="docs/images/snow-town.jpg" width="100%" alt="夜晚的雪城：红色窗灯、火盆、头顶带对话气泡的村民，右下角是小地图">
</p>
<p align="center">
  <img src="docs/images/title.jpg" width="32%" alt="标题画面，HD-2D 城市背景">
  <img src="docs/images/tavern-dialogue.jpg" width="32%" alt="Agnea 在酒馆舞台上：You're all too kind…">
  <img src="docs/images/first-battle.jpg" width="32%" alt="森林里的第一场战斗，Gus 与带翅膀的敌人">
</p>

此前八方旅人 II 在 Mac 的标题轮播场景运行 2 小时、酒馆运行 31 分钟均无崩溃；常驻内存峰值约 2.6 GB，但仍缓慢增长（约 0.45 GB/小时）。此前静态构建从 62,547 条 shader 记录中提取了 13,942 个不同 shader。这些是八方旅人 II 的早期测试结果，并非本轮 Hades II 优化后重新完成的全游戏验证。

[八方旅人 II 早期适配记录](docs/ot2-macos-trial.md) · [哈迪斯 II 安装与验证指南](docs/hades-ii.md)


## 它是什么，不是什么

**它是：**

- 游戏自己的程序**直接在 Apple 芯片上执行**，不采用传统 CPU 指令模拟循环。只改写在苹果内核下无法原样运行的指令（nxnative 的 NSO 改写器）。
- nxnative 提供的 Switch 系统服务宿主，以及从 [d2r-mobile](https://github.com/jhaizhou-ops/d2r-mobile) 的 `DM_NVN_M3` 分支演化而来的**经典 Metal NVN 后端**。
- 共享离线 shader 转译、构建流水线，以及[独立的游戏配置](dm/games/README.md)：每款游戏拥有自己的内存布局、shader 元数据与按版本生效的补丁。

**它不是：**

- 传统 CPU 模拟器、云游戏或串流。
- **游戏内容的来源。** 仓库不分发游戏程序、RomFS 数据、主机密钥或生成后的 shader 库。截图只用于记录本地运行效果。
- 联网服务实现，也不代表所有 Switch 游戏均已兼容。

## 相对 nxnative 新增了什么

| 改动 | 位置 |
|---|---|
| 面向 macOS 15 / iOS 18 的经典 Metal NVN 后端，源自 d2r-mobile | `dm/host/m3_routea_*`、`dm/host/m3gfx/` |
| 上游命令和控制内存语义、GPU fence 安全生命周期、内存池和顶点流绑定缓存、闲置纹理主动回收 | `dm/host/m3_routea_*` |
| ARM64 iOS 模拟器专用 shader 库；兼容 shader 使用固定槽直接绑定，真机仍保持原有参数缓冲 ABI | `dm/ios/tools/sim_metal.py`、`dm/host/m3_routea_nvn_mtl.m` |
| 每款游戏独立生成 Xcode 工程、Bundle ID 与资源打包 | `scripts/build_ipa_from_nsp.py`、`dm/ios/tools/` |
| 八方旅人 II 的 UE4 内存分配器替换与 4,064 MiB 引擎地址区域布局 | `dm/host/hle_uemalloc.c`、`dm/games/0100A3501946E000/` |
| UE4 第 11 版 PAK 内嵌 shader、运行时截取兜底及 OT2 静态 LZ4 shader 提取 | `dm/gfx/tools/uepak.py`、`shader_split.py`、`nvn_capture_split.py`、`ot2_uexp_static.py` |
| 整数片元输出、分层顶点 shader、NVN 深度模式选择及 Hades II 按版本生效的渲染分辨率调整 | `dm/host/m3_routea_nvn_mtl.m`、`dm/games/0100A00019DE0000/patches.py` |
| 更顺手的 Mac 键盘映射：回车 / 空格确认，Esc 取消 | `dm/host/front_mac.m` |

## 上手（Mac）

需要 Apple 芯片 Mac、macOS 15 及以上、带 iOS SDK 和 Metal 工具的完整 Xcode（16 及以上），以及你合法拥有的 Nintendo Switch 游戏备份和自己主机的 `prod.keys`。请选用上表已验证的版本，并将示例路径替换成实际位置。

> 本项目只提供工具。游戏备份、密钥、解包文件和生成缓存应保存在源码仓库之外，不要对外分发包含游戏内容的应用或 IPA。

**1. 获取代码和工具**（与 nxnative 相同）：

```
git clone https://github.com/leeashine/ot2-mobile.git && cd ot2-mobile
brew install xcodegen zstd spirv-cross glslang
brew install --cask dotnet-sdk
python3 -m venv /path/to/game-drive/.nxnative-venv
source /path/to/game-drive/.nxnative-venv/bin/activate
python3 -m pip install lz4 capstone fonttools "backports.zstd; python_version < '3.14'"
```

Homebrew Python 可能因 `externally-managed-environment` 拒绝全局 `pip install`；请改用上面的虚拟环境安装。

请选择完整的 Xcode 工具链。安装多个 Xcode 版本时，优先为当前 shell 设置作用域内的 `DEVELOPER_DIR`，避免影响其他项目：

```sh
export DEVELOPER_DIR="/Applications/Xcode.app/Contents/Developer"
xcodebuild -version
xcrun --sdk iphoneos --show-sdk-path
xcrun -find metal
```

也可以用 `sudo xcode-select --switch "/Applications/Xcode.app/Contents/Developer"` 修改系统级选择。选中的 Xcode 必须包含 iOS SDK 和 Metal 工具。

**2. 构建 Mac 版。** 按游戏选择其中一条命令：

```sh
# Octopath Traveler II
python3 scripts/build_ipa_from_nsp.py ~/Games/OT2 -k ~/keys/prod.keys --platform mac

# Hades II, tested update
python3 scripts/build_ipa_from_nsp.py ~/Games/HadesII -k ~/keys/prod.keys -p v589824 --platform mac
```

经典 Metal 图形源码已随仓库内置；无需设置 `M3_GFX_DIR`。

脚本会解包游戏、改写代码模块、翻译能找到的 shader、编译 Mac 宿主，最后打印启动游戏的命令。

此前八方旅人 II 的 GitHub 干净克隆首次 Mac 构建实测 775 秒（约 13 分钟），Mac shader cache 占 3.5 GiB。耗时和磁盘占用随游戏、输入文件及硬件变化。

对于启用了 NVN 运行时截取的 profile（包括 OT2），在没有完整本地截取的首次构建中，即使已找到静态 shader，也会无窗口启动游戏并合并采集结果。若配置了 `nvn_capture_keys`，会按其 `DM_KEYS` 输入推进；该步骤与构建后打印的交互式游戏命令相互独立。

对于八方旅人 II，若要补齐首次启动未覆盖区域的运行时 shader，先用打印的 Mac 命令启动并游玩到目标区域，然后重新运行构建：

```sh
python3 scripts/build_ipa_from_nsp.py ~/Games/OT2 -k ~/keys/prod.keys --platform mac --capture-more
```

`--capture-more` 会合并完整的本地截取并重建，不会再次自动启动无窗口采集流程。

**3. 开始玩。** 运行 Mac 构建步骤打印的原始宿主命令。八方旅人 II 还可以使用专用的便捷启动脚本：

```sh
scripts/ot2_play.sh ~/Games/OT2
```

OT2 启动脚本默认使用 `<NSP 文件夹>/0100A3501946E000_build`，可设置 `OT2_WORK` 覆盖；存档保存在 `<OT2_WORK>/run/save`。Hades II 使用独立构建目录及构建后打印的宿主命令，不使用 `ot2_play.sh`。先用鼠标点一下游戏窗口。推荐实体手柄（Xbox、PlayStation、Switch Pro），尤其是需要右摇杆瞄准的 Hades II。

八方旅人 II 的键盘操作：

| 按键 | 对应 |
|---|---|
| W A S D | 移动（左摇杆） |
| 方向键 | 十字键 / 菜单选择 |
| 回车 / 空格 | A — 确认、对话 |
| Esc / 退格 | B — 取消 |
| X / Tab | X — 主菜单 |
| Y | Y |
| Q / E、Z / C | L / R、ZL / ZR |
| F / G | L3 / R3 |
| P / O | + / − |
| Cmd-Q | 退出 |

## 上手（iPhone、iPad 与模拟器）

同一个脚本可为每款游戏生成独立的 Xcode 工程，或生成仅供个人使用的未签名 IPA。以老设备 Hades II 实验版为例，准备实测版本：

```sh
DM_IOS_CPU=apple-a12 python3 scripts/build_ipa_from_nsp.py ~/Games/HadesII \
  -k ~/keys/prod.keys -p v589824 --platform ios --prepare-xcode
```

打开 `~/Games/HadesII/0100A00019DE0000_build/xcode/DmIOS.xcodeproj`，选择 Hades II scheme。模拟器可以直接通过 Xcode 运行；真机需要连接并信任设备、按提示开启 Developer Mode，然后在 Xcode 的 Signing & Capabilities 选择签名团队、自动签名并自行运行安装。脚本本身不会签名或安装。

只有免费 Apple 账号时，可以选择 Xcode 中的 Personal Team 进行本地测试。Apple 的免费开发签名每台设备最多安装 3 个应用，描述文件有效期为 7 天。如果账号无法申请 **Increased Memory Limit**，准备工程时设置 `DM_ENTITLEMENTS=` 可以去掉该权限请求；这不会增加设备可用内存，也不能保证老 iPad 成功运行游戏。

Hades II 模拟器推荐先按已验证的 30 FPS、75% 渲染比例运行。真机可将 `DM_FPS_TARGET=30`、`DM_RENDER_SCALE=0.75` 分行写入应用的 `Documents/env.txt` 作为首轮实验设置，但 A12X 是否稳定仍需实际验证。

- [哈迪斯 II 完整安装、Personal Team、性能和验收指南](docs/hades-ii.md)
- [共享 Xcode 构建及每款游戏独立工程说明](docs/development.md#build-and-run-on-a-device-with-xcode)
- [Apple 免费开发账号及 Personal Team 官方限制](https://developer.apple.com/help/account/basics/about-your-developer-account/)

## 已知限制

| 项目 | 状态 |
|---|---|
| 游戏版本和 Shader 覆盖 | 必须匹配游戏版本、已登记构建及 shader 库。继承的其他游戏配置或新版本并不会自动获得兼容性验证。 |
| 设备 | 仅面向 Apple 芯片。macOS 15 / iOS 18 是构建目标，不代表所有设备都能游玩；A12/A12X/A12Z 仍属于实验性目标。 |
| 内存与稳定性 | 游戏内存、纹理、签名权限和设备限制均会影响运行。模拟器内存不含独立 GPU 服务，真机长测仍需完成。 |
| 联网 | 不在范围内。 |

## 工作原理

| 部分 | 位置 | 作用 |
|---|---|---|
| 改写器 | `dm/tools` | 改写在苹果内核下无法原样运行的少数指令 |
| 宿主 | `dm/host` | 加载改写后的程序，提供 Switch 系统服务 |
| 图形 | `dm/host/m3_routea_*`、`dm/gfx` | 在经典 Metal 上实现 NVN；shader 由游戏原始 shader 离线翻译（Ryujinx 翻译器 → SPIR-V → SPIRV-Cross → Metal） |
| 游戏配置 | `dm/games/<title ID>` | 每款游戏独立标识、内存布局、版本补丁和 shader 元数据 |
| iOS 应用 | `dm/ios` | 共享应用外壳与按游戏生成的独立工程、Bundle ID、存档容器 |

内部实现见 [docs/development.md](docs/development.md)、[游戏配置体系](dm/games/README.md) 及历史记录 [docs/ot2-macos-trial.md](docs/ot2-macos-trial.md)。游戏专属安装说明独立维护，通用兼容性和性能修复保留在共享运行核心。

## 法律声明

**你必须合法拥有游戏。** 这是独立、非商业、以学习为目的的项目，与 Square Enix、Supergiant Games 和任天堂无关联，也未获其认可或赞助。游戏名称、商标和内容归各自权利人所有。截图来自作者自己的游戏，仅用于记录项目运行效果。不得转发游戏文件、密钥、改写后的游戏程序或包含游戏内容的应用/IPA。

## 致谢

- **[nxnative](https://github.com/seedds/nxnative)**（seedds，MIT）：本分支所基于的宿主、改写器、shader 流水线、游戏配置体系和 iOS 外壳，以及移植进经典后端的上游修复。
- **[d2r-mobile](https://github.com/jhaizhou-ops/d2r-mobile)**（jhaizhou，MIT）：原生执行的思路，以及经典 Metal 的 `DM_NVN_M3` 后端。
- **Ryujinx / Ryubing**（MIT）：shader 翻译器。
- nxnative 致谢的全部项目——Atmosphère、LibHac、SPIRV-Cross、glslang、deko3d、libvpx、stb_vorbis 等——见 [dm/third_party](dm/third_party/README.md) 和 [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md)。

## 许可

MIT，见 [LICENSE](LICENSE)。第三方代码保留各自的许可，见 [THIRD-PARTY-NOTICES.md](THIRD-PARTY-NOTICES.md)。
