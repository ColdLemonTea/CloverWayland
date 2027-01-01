import { bridge, ui } from "clover:renderer";

const PLUGIN_NAME = "CloverWayland";

const ICON_SVG =
    '<svg viewBox="0 0 20 20" width="20" height="20" fill="none" xmlns="http://www.w3.org/2000/svg" aria-hidden="true">' +
    '<rect x="3" y="4" width="14" height="12" rx="2.5" stroke="currentColor" stroke-width="1.4"/>' +
    '<path d="M6.2 7.8L8.1 12.6L10 8.8L11.9 12.6L13.8 7.8" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round"/>' +
    "</svg>";

function makeValueText(text, muted = false) {
    const span = document.createElement("span");
    span.className = "clovernt-row__value";
    if (muted) {
        span.style.opacity = "0.65";
    }
    span.textContent = text;
    span.title = text;
    return span;
}

function makeTagList(tags) {
    const wrap = document.createElement("div");
    wrap.style.display = "inline-flex";
    wrap.style.alignItems = "center";
    wrap.style.gap = "6px";
    wrap.style.flexWrap = "wrap";
    for (const item of tags) {
        if (item) {
            wrap.appendChild(item);
        }
    }
    return wrap;
}

function describeBridgeState(status) {
    switch (status.bridgeState) {
        case "active":
            return { label: "运行中", color: "ok" };
        case "starting":
            return { label: "启动中", color: "blue" };
        case "skipped_kde":
            return { label: "KDE 已默认跳过", color: "warn" };
        case "disabled_env":
            return { label: "环境变量禁用", color: "grey" };
        case "disabled":
            return { label: "已关闭", color: "grey" };
        case "unavailable":
            return { label: "当前会话不可用", color: "warn" };
        case "error":
            return { label: "初始化失败", color: "error" };
        default:
            return { label: String(status.bridgeState || "未知"), color: "grey" };
    }
}

function renderSettingsPage(container) {
    const c = ui.components;
    const rpc = bridge.plugin(PLUGIN_NAME);

    let disposed = false;
    let busy = false;
    let currentStatus = null;

    const root = document.createElement("div");
    root.style.display = "flex";
    root.style.flexDirection = "column";
    root.style.gap = "12px";
    container.replaceChildren(root);

    function renderLoading() {
        root.replaceChildren(
            c.group("CloverWayland", [
                c.row({
                    title: "正在读取原生模块状态…",
                    tip: "通过 CloverNT Bridge 查询 Wayland 剪贴板桥接运行状态",
                }),
            ]),
        );
    }

    function renderError(message) {
        root.replaceChildren(
            c.alert({
                tone: "error",
                block: true,
                text: `无法连接到 CloverWayland 原生模块：${message}`,
            }),
            c.group("操作", [
                c.row({
                    title: "重新获取状态",
                    tip: "确认 CloverWayland 原生子插件已在 Linux 桌面环境下加载",
                    tail: c.button("重试", {
                        variant: "secondary",
                        onClick: () => void loadStatus(),
                    }),
                }),
            ]),
        );
    }

    function renderStatus(status) {
        if (disposed || !container.isConnected) {
            return;
        }
        currentStatus = status;

        const children = [];

        if (status.envDisabled) {
            children.push(
                c.alert({
                    tone: "warn",
                    block: true,
                    text: "已检测到环境变量 CLOVER_WAYLAND_DISABLE，整个插件当前处于强制禁用状态，界面开关暂不生效。",
                }),
            );
        } else if (!status.isWaylandMain) {
            const ozone = status.ozonePlatform || "unknown";
            children.push(
                c.alert({
                    tone: "warn",
                    block: true,
                    text: `当前 QQ 未运行在原生 Wayland 主进程模式（ozone=${ozone}，WAYLAND_DISPLAY=${status.waylandDisplay || "未设置"}），无需启用 Wayland 剪贴板桥接。`,
                }),
            );
        } else if (status.isKde && !status.forceOnKde && !status.envForceOnKde) {
            children.push(
                c.alert({
                    tone: "warn",
                    block: true,
                    text: "检测到 KDE Plasma 会话：KWin / Klipper 已原生支持 XWayland ↔ Wayland 剪贴板双向同步，因此剪贴板桥接已默认跳过，避免重复同步或互相争抢。如需在 KDE 下测试或桥接 QQ 私有格式，可开启下方「在 KDE 会话下强制启用」。",
                }),
            );
        } else if (!status.x11Display) {
            children.push(
                c.alert({
                    tone: "warn",
                    block: true,
                    text: "未检测到 DISPLAY（XWayland），wrapper.node 无法建立 X11 剪贴板连接，剪贴板桥接不可用。",
                }),
            );
        } else if (status.bridgeState === "error") {
            children.push(
                c.alert({
                    tone: "error",
                    block: true,
                    text: `剪贴板桥接初始化失败：${status.lastError || "合成器不支持 ext-data-control-v1 或 wlr-data-control-unstable-v1"}`,
                }),
            );
        }

        const stateBadge = describeBridgeState(status);
        const stateTags = [c.tag(stateBadge.label, stateBadge.color)];
        if (status.waylandProtocol && status.waylandProtocol !== "none") {
            stateTags.push(c.tag(status.waylandProtocol, "blue"));
        }

        const desktopName = status.desktop || "未知桌面";
        const sessionDesc = `${desktopName} · Wayland=${status.waylandDisplay || "无"} · X11=${status.x11Display || "无"}`;

        let hookTag;
        if (status.hooksInstalled) {
            hookTag = c.tag("已挂载", "ok");
        } else if (status.bridgeState === "active" || status.bridgeState === "starting") {
            hookTag = c.tag("等待 wrapper.node", "blue");
        } else {
            hookTag = c.tag("未挂载", "grey");
        }

        const copyCount = Number(status.copyCount || 0);
        const pasteCount = Number(status.pasteCount || 0);
        const lastMimes = status.lastCopyMimes
            ? `最近同步格式：${status.lastCopyMimes}`
            : "仅统计数量与 MIME 名称，不记录剪贴板正文内容";

        children.push(
            c.group(
                "运行状态",
                [
                    c.row({
                        title: "剪贴板桥接状态",
                        tip: status.lastError || "接管 QQ wrapper.node 的 X11 CLIPBOARD 并桥接到 Wayland data-control",
                        wrapTip: true,
                        tail: makeTagList(stateTags),
                    }),
                    c.row({
                        title: "当前会话环境",
                        tip: `Ozone 平台：${status.ozonePlatform || "auto"}`,
                        tail: makeValueText(sessionDesc),
                    }),
                    c.row({
                        title: "wrapper.node 导入表 Hook",
                        tip: "仅拦截 wrapper.node 的 XSetSelectionOwner / XGetSelectionOwner / XConvertSelection",
                        wrapTip: true,
                        tail: hookTag,
                    }),
                    c.row({
                        title: "本次运行桥接计数",
                        tip: lastMimes,
                        wrapTip: true,
                        tail: makeValueText(`复制 ${copyCount} 次 / 粘贴 ${pasteCount} 次`),
                    }),
                ],
                {
                    extra: c.button("刷新", {
                        variant: "secondary",
                        disabled: busy,
                        onClick: () => void loadStatus(),
                    }),
                },
            ),
        );

        const clipboardLocked = busy || status.envDisabled || status.envClipboardDisabled;
        let clipboardTip =
            "将 QQ wrapper.node 的 X11 剪贴板（图片、文本、文件及 QQ 私有格式）双向桥接到 Wayland 剪贴板，开关变更立即生效";
        if (status.envDisabled || status.envClipboardDisabled) {
            clipboardTip = "已由环境变量强制禁用，无法在界面中开启";
        } else if (status.isKde && !status.forceOnKde && !status.envForceOnKde) {
            clipboardTip = "当前处于 KDE Plasma 会话，KWin 原生已同步 XWayland 剪贴板，该功能已自动跳过";
        }

        const kdeLocked = busy || status.envDisabled || status.envForceOnKde;
        let kdeTip =
            "KDE Plasma（KWin / Klipper）自带 XWayland ↔ Wayland 剪贴板同步，默认跳过以避免冲突；仅在排查问题或需要桥接 QQ 私有格式时开启";
        if (status.envForceOnKde) {
            kdeTip = "已由环境变量 CLOVER_WAYLAND_FORCE / QQ_CLIPBOARD_FIX_FORCE 强制开启";
        } else if (!status.isKde) {
            kdeTip = `当前桌面为 ${desktopName}（非 KDE），无需开启此项；保留此开关供 KDE Plasma 用户按需覆盖默认跳过策略`;
        }

        const debugLocked = busy || status.envDebugLog;
        const debugTip = status.envDebugLog
            ? "已由环境变量 CLOVER_WAYLAND_DEBUG / QQ_CLIPBOARD_DEBUG 强制开启"
            : `记录 X11 选区调用与格式拉取耗时，不记录剪贴板内容；日志路径：${status.logFilePath || "CloverWayland.log"}`;

        children.push(
            c.group(
                "功能开关",
                [
                    c.row({
                        title: "Wayland 剪贴板桥接",
                        tip: clipboardTip,
                        wrapTip: true,
                        disabled: clipboardLocked,
                        tail: c.toggle({
                            checked: Boolean(status.clipboardEnabled && !status.envDisabled && !status.envClipboardDisabled),
                            disabled: clipboardLocked,
                            onChange: checked => void applyPatch({ clipboardEnabled: checked }),
                        }),
                    }),
                    c.row({
                        title: "在 KDE 会话下强制启用",
                        tip: kdeTip,
                        wrapTip: true,
                        disabled: kdeLocked,
                        tail: c.toggle({
                            checked: Boolean(status.forceOnKde || status.envForceOnKde),
                            disabled: kdeLocked,
                            onChange: checked => void applyPatch({ forceOnKde: checked }),
                        }),
                    }),
                    c.row({
                        title: "详细调试日志",
                        tip: debugTip,
                        wrapTip: true,
                        disabled: debugLocked,
                        tail: c.toggle({
                            checked: Boolean(status.debugLog || status.envDebugLog),
                            disabled: debugLocked,
                            onChange: checked => void applyPatch({ debugLog: checked }),
                        }),
                    }),
                ],
                {
                    note: status.configFilePath ? `配置文件：${status.configFilePath}` : undefined,
                },
            ),
        );

        root.replaceChildren(...children);
    }

    async function loadStatus() {
        if (disposed) {
            return;
        }
        busy = true;
        if (!currentStatus) {
            renderLoading();
        }
        try {
            const status = await rpc.call("getStatus");
            busy = false;
            renderStatus(status);
        } catch (error) {
            busy = false;
            if (!disposed) {
                renderError(error instanceof Error ? error.message : String(error));
            }
        }
    }

    async function applyPatch(patch) {
        if (disposed || busy) {
            return;
        }
        busy = true;
        try {
            const nextStatus = await rpc.call("updateConfig", patch);
            busy = false;
            renderStatus(nextStatus);
            ui.toast("CloverWayland 设置已生效", "success", 1800);
        } catch (error) {
            busy = false;
            ui.toast(`保存设置失败：${error instanceof Error ? error.message : String(error)}`, "error", 3000);
            await loadStatus();
        }
    }

    void loadStatus();

    return () => {
        disposed = true;
        root.replaceChildren();
    };
}

export default function initCloverWaylandRenderer() {
    const unregister = ui.registerSettingsPage({
        id: `${PLUGIN_NAME}:settings`,
        plugin: PLUGIN_NAME,
        title: PLUGIN_NAME,
        description: "Linux 原生 Wayland 适配（QQ 剪贴板桥接与会话状态诊断）",
        icon: ICON_SVG,
        placement: "panel",
        order: 30,
        render: renderSettingsPage,
    });
    return () => {
        unregister();
    };
}
