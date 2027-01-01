import { bridge, ui } from "clover:renderer";

const PLUGIN_NAME = "CloverWayland";

const ICON_SVG =
    '<svg viewBox="0 0 20 20" width="20" height="20" fill="none" xmlns="http://www.w3.org/2000/svg" aria-hidden="true">' +
    '<rect x="3" y="4" width="14" height="12" rx="2.5" stroke="currentColor" stroke-width="1.4"/>' +
    '<path d="M6.2 7.8L8.1 12.6L10 8.8L11.9 12.6L13.8 7.8" stroke="currentColor" stroke-width="1.4" stroke-linecap="round" stroke-linejoin="round"/>' +
    "</svg>";

function makeInlineTail(items) {
    const wrap = document.createElement("div");
    wrap.style.display = "inline-flex";
    wrap.style.alignItems = "center";
    wrap.style.gap = "8px";
    for (const item of items) {
        if (item) {
            wrap.appendChild(item);
        }
    }
    return wrap;
}

function stateBadgeFor(status) {
    switch (status.bridgeState) {
        case "active":
            return {
                label: status.waylandProtocol && status.waylandProtocol !== "none"
                    ? `运行中 · ${status.waylandProtocol}`
                    : "运行中",
                color: "ok",
            };
        case "starting":
            return { label: "启动中", color: "blue" };
        case "skipped_kde":
            return { label: "KDE 无需启用", color: "grey" };
        case "disabled":
            return { label: "已关闭", color: "grey" };
        case "unavailable":
            return { label: "不可用", color: "warn" };
        case "error":
            return { label: "异常", color: "error" };
        default:
            return null;
    }
}

function renderSettingsPage(container) {
    const c = ui.components;
    const rpc = bridge.plugin(PLUGIN_NAME);

    let disposed = false;
    let busy = false;
    let hasLoaded = false;

    const root = document.createElement("div");
    root.style.display = "flex";
    root.style.flexDirection = "column";
    root.style.gap = "12px";
    container.replaceChildren(root);

    function renderLoading() {
        root.replaceChildren(
            c.group("功能", [
                c.row({ title: "正在加载…" }),
            ]),
        );
    }

    function renderError(message) {
        root.replaceChildren(
            c.alert({
                tone: "error",
                block: true,
                text: `无法读取 CloverWayland 状态：${message}`,
            }),
            c.group("操作", [
                c.row({
                    title: "重新加载",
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
        hasLoaded = true;

        const children = [];

        if (status.bridgeState === "error") {
            children.push(
                c.alert({
                    tone: "error",
                    block: true,
                    text: `剪贴板互通初始化失败：${status.lastError || "当前合成器不支持 data-control 协议"}`,
                }),
            );
        }

        const isKdeSkipped = status.bridgeState === "skipped_kde";
        const clipboardLocked =
            busy ||
            isKdeSkipped ||
            !status.isWaylandMain ||
            !status.x11Display;

        let clipboardTip = "双向互通图片、文本、文件与 QQ 表情格式";
        if (!status.isWaylandMain) {
            clipboardTip = `当前 QQ 未运行在原生 Wayland 模式（ozone=${status.ozonePlatform || "unknown"}），无需启用`;
        } else if (!status.x11Display) {
            clipboardTip = "未检测到 XWayland（DISPLAY），当前不可用";
        } else if (isKdeSkipped) {
            clipboardTip = "KDE Plasma（KWin / Klipper）已原生支持剪贴板双向同步，无需启用此功能";
        }

        const badge = stateBadgeFor(status);
        const clipboardChecked = !isKdeSkipped && Boolean(status.clipboardEnabled);

        children.push(
            c.group("功能", [
                c.row({
                    title: "Wayland 剪贴板互通",
                    tip: clipboardTip,
                    wrapTip: true,
                    disabled: clipboardLocked,
                    tail: makeInlineTail([
                        badge ? c.tag(badge.label, badge.color) : null,
                        c.toggle({
                            checked: clipboardChecked,
                            disabled: clipboardLocked,
                            onChange: checked => void applyPatch({ clipboardEnabled: checked }),
                        }),
                    ]),
                }),
            ]),
        );

        children.push(
            c.group("调试", [
                c.row({
                    title: "详细调试日志",
                    tip: `写入 ${status.logFilePath || "CloverWayland.log"}（不记录剪贴板内容）`,
                    wrapTip: true,
                    disabled: busy,
                    tail: c.toggle({
                        checked: Boolean(status.debugLog),
                        disabled: busy,
                        onChange: checked => void applyPatch({ debugLog: checked }),
                    }),
                }),
            ]),
        );

        root.replaceChildren(...children);
    }

    async function loadStatus() {
        if (disposed) {
            return;
        }
        busy = true;
        if (!hasLoaded) {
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
        } catch (error) {
            busy = false;
            ui.toast(`保存失败：${error instanceof Error ? error.message : String(error)}`, "error", 3000);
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
        description: "Linux Wayland 桌面适配",
        icon: ICON_SVG,
        placement: "panel",
        order: 30,
        render: renderSettingsPage,
    });
    return () => {
        unregister();
    };
}
