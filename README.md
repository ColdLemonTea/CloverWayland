# CloverWayland

Linux x86_64 原生 Wayland 下的 [CloverNT](https://clovernt.github.io) 原生插件，用于解决 Linux QQ（`--ozone-platform=wayland`）在原生 Wayland 会话下的桌面集成问题，无需额外 `LD_PRELOAD` 启动器或切回 XWayland。

## 当前功能

### 1. `wrapper.node` X11 ↔ Wayland 剪贴板桥接

Linux QQ 在原生 Wayland 模式下，底层 `wrapper.node` 仍通过 Xlib 的 `CLIPBOARD` 选区处理部分复制/粘贴（尤其是右键复制图片与 QQ 私有格式），导致 QQ 与外部 Wayland 应用及剪贴板管理器无法互通。

`CloverWayland` 通过 CloverCore 的导入表 Hook 精准接管 QQ `wrapper.node` 的剪贴板调用，将其直接桥接到 Wayland 剪贴板：

- **精准作用域**：仅对 `wrapper.node` 的 `XSetSelectionOwner`、`XGetSelectionOwner`、`XConvertSelection` 安装 Import Hook（启动探测 + `clovernt:dll-load` / `clovernt:ready` 延迟兜底），不修改其他 X11 客户端或全局符号；透传时自动规避未解析的 Lazy PLT stub，避免 `_dl_runtime_resolve` 覆写 GOT。
- **原生 Wayland 协议**：优先绑定 `ext-data-control-v1`，合成器不支持时自动回退至 `wlr-data-control-unstable-v1`（适用于 Niri、Hyprland、Sway 等合成器；KDE Plasma 由 KWin/Klipper 原生同步，默认跳过）。
- **完整格式保留**：双向保留图片（`image/png` 等）、文本（`UTF8_STRING` / `text/plain;charset=utf-8`）、文件列表（`text/uri-list` 与 `x-special/gnome-copied-files` 互转，跳过缺失缓存路径并移除干扰性的 `text/html`）及 QQ 私有格式（如 `QQ_Unicode_RichEdit_Format`、`QQ_MultiMsg_RichEdit_Format`）。
- **安全可卸载**：独立工作线程与短命读写线程通过 `eventfd` 协作优雅退出，支持插件热卸载并恢复原始 `XErrorHandler`。

### 2. CloverNT 原生设置页与实时开关

插件采用 CloverNT `mixed` 结构（原生 C++ 子单元 `CloverWayland.so` + 零依赖 ESM 设置页 `renderer.js`），通过 `CloverNT::Bridge` 在 CloverNT 设置面板中提供：

- **实时状态诊断**：展示当前桌面会话、`WAYLAND_DISPLAY` / `DISPLAY`、使用的 Wayland 协议、`wrapper.node` Hook 挂载状态，以及本次运行的复制/粘贴计数与最近同步的 MIME 类型名称（不记录剪贴板正文）；
- **KDE 跳过说明与开关**：在 KDE Plasma 下明确提示 KWin/Klipper 原生同步原因，并可在界面中直接控制「Wayland 剪贴板桥接」「在 KDE 会话下强制启用」「详细调试日志」，变更立即生效并持久化保存到 `<clovernt_config_dir>/CloverWayland/config.json`。

## 环境要求

- Linux x86_64，使用 CloverLoader + `CloverCore` 以原生 Wayland 模式（`--ozone-platform=wayland`）运行 Linux QQ；
- Wayland 合成器支持 `ext-data-control-v1` 或 `wlr-data-control-unstable-v1`，同时存在可用的 XWayland（`DISPLAY`，供 `wrapper.node` 内部通信）；
- 构建依赖：`clang` / `clang++`、`make`、`wayland-scanner`、`libx11`、`wayland`（`libwayland-client`）、`curl`、`tar`、`python3`。

## 构建与安装

`CloverCore.so` 使用静态链接的 LLVM `libc++`（`__Cr` ABI 命名空间）。`Makefile` 会自动将对应版本的 `CloverCore` 头文件与 `CloverNT/libcxx-build` 缓存到 `~/.cache/` 后编译：

```sh
make
make verify-abi
make test
make install
make clean
```

### 与本机 `CloverCore` 版本对齐

> [!IMPORTANT]
> `CloverCore` 的 `NativePlugin` 头文件布局可能随版本变化。编译时请将 `CLOVERCORE_REF` 设为与本机 `CloverCore.so` 一致的 commit（或通过 `CLOVERNT_SDK_INCLUDE` 指向本地 `CloverCore/include`），再执行 `make verify-abi` 确认所有未定义 `CloverNT::*` 符号均与本机 `CloverCore.so` 精确匹配。

常用覆盖变量：

```sh
# 指定匹配的 CloverCore commit 或本地头文件目录
make CLOVERCORE_REF=<commit-or-tag>
make CLOVERNT_SDK_INCLUDE=/path/to/CloverCore/include

# 指定本机 CloverCore.so 与插件安装目录
make verify-abi CLOVERCORE_SO=/path/to/CloverCore.so
make install INSTALL_DIR=/path/to/clovernt/plugins/CloverWayland
```

## 环境变量与日志

配置文件保存在 `<clovernt_config_dir>/CloverWayland/config.json`，可通过 CloverNT 设置页直接修改并实时生效；以下环境变量具有更高优先级，适合排查或脚本控制。

运行日志默认写入 `<clovernt_logs_dir>/CloverWayland.log`（仅记录状态、MIME 名称与字节数，不记录剪贴板内容）。

| 环境变量 | 说明 |
|---|---|
| `CLOVER_WAYLAND_DEBUG=1` | 开启详细调试日志（记录 X11 selection 调用与拉取耗时） |
| `CLOVER_WAYLAND_DISABLE=1` | 禁用整个插件 |
| `CLOVER_WAYLAND_CLIPBOARD_DISABLE=1` | 仅禁用剪贴板桥接 |
| `CLOVER_WAYLAND_FORCE=1` | 强制启用剪贴板桥接（例如在 KDE 上绕过自动跳过） |

## 测试

```sh
make test
```

[tests/test_bridge.cpp](tests/test_bridge.cpp) 包含离线格式与 URI 转换测试；在存在 `WAYLAND_DISPLAY` 和 `DISPLAY` 时，还会执行只读的 `ext-data-control-v1` 绑定/生命周期测试与点对点 XWayland 往返测试（不会修改系统剪贴板）。

## 致谢

- X11 ↔ Wayland `data-control` 剪贴板桥接思路与格式转换逻辑参考并源自 [SHORiN-KiWATA/linuxqq-wayland-fix](https://github.com/SHORiN-KiWATA/linuxqq-wayland-fix)（MIT License）。
- 插件接口基于 [CloverNT/CloverCore](https://github.com/CloverNT/CloverCore) 与 [CloverNT/libcxx-build](https://github.com/CloverNT/libcxx-build)。
- `protocol/` 目录下的协议 XML 保留各自的原始版权声明。

## 许可证

[MIT](LICENSE)
