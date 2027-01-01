# CloverWayland

Linux Wayland 下的 [CloverNT](https://clovernt.github.io) 插件，修复 Linux QQ（`--ozone-platform=wayland`）在原生 Wayland 会话下的剪贴板互通问题。

## 功能

- **Wayland 剪贴板互通**：修复 QQ 复制图片、文本、文件与表情后无法粘贴到外部应用或剪贴板管理器，以及外部内容粘贴回 QQ 的问题，保留 QQ 私有格式。

## 环境要求

- Linux x86_64，Linux QQ 以 `--ozone-platform=wayland` 运行，且存在可用的 XWayland（`DISPLAY`）。
- 合成器支持 `ext-data-control-v1` 或 `wlr-data-control-unstable-v1`（如 Niri、Hyprland、Sway；KDE Plasma 由 KWin 原生同步，无需启用）。

## 安装

从 GitHub Releases / Actions 下载预编译压缩包，解压到 CloverNT 的 `plugins/` 目录后重启 QQ。安装后的目录结构如下：

```text
<CloverNT 目录>/
└── plugins/
    ├── CloverCore/
    └── CloverWayland/
        ├── clover.json
        ├── CloverWayland.so
        └── renderer.js
```

### 从源码构建

需要 `clang`、`make`、`wayland-scanner`、`libx11`、`wayland`、`curl`、`tar`、`python3`：

```sh
make
make verify-abi
make test
make install
make clean
```

如果本机 `CloverCore` 版本不同，编译时可指定匹配的 commit 或本地头文件目录并核验符号：

```sh
make CLOVERCORE_REF=<commit-or-tag>
make CLOVERNT_SDK_INCLUDE=/path/to/CloverCore/include
make verify-abi CLOVERCORE_SO=/path/to/CloverCore.so
make install INSTALL_DIR=/path/to/clovernt/plugins/CloverWayland
```

## 设置

可在 CloverNT 设置 → **CloverWayland** 中实时开关功能或开启详细调试日志。日志写入 `<clovernt_logs_dir>/CloverWayland.log`（不记录剪贴板内容）。

## 致谢

- 剪贴板桥接设计参考并源自 [SHORiN-KiWATA/linuxqq-wayland-fix](https://github.com/SHORiN-KiWATA/linuxqq-wayland-fix)（MIT）。
- 基于 [CloverNT/CloverCore](https://github.com/CloverNT/CloverCore)。

## 许可证

[MIT](LICENSE)
