/**
 * Firefox native bridge — TypeScript declaration.
 *
 * Exposed by libffxbridge.so, loaded by XComponent(libraryname='ffx').
 * ArkTS imports these via `import ffxbridge from 'libffxbridge.so'`.
 */
export const isLoaded: () => boolean;
export const getXComponentId: () => string;

/** 上报 XComponent 的布局尺寸(px). 最大化/还原时 surface 不重建,
 *  onSurfaceChanged 不触发, 需由 ArkTS onAreaChange 主动通知 GDK. */
export const notifyLayoutSize: (width: number, height: number) => void;

/** 设置 Gecko GRE 路径(沙箱访问,EntryAbility onCreate 时通知). */
export const setGrePath: (path: string) => void;

/** 设置启动 URL(XComponent 创建前调用,通过 -url 命令行参数在 Gecko 启动时打开). */
export const setStartupUrl: (url: string) => void;

/** 手机形态 UI (竖屏手机): 隐藏桌面 chrome 并启用移动 UA/viewport/DPR. */
export const setPhoneMode: (enabled: boolean, dpr: number) => void;

/** 在新标签页打开 URL. */
export const openUrlNewTab: (url: string) => void;

/** Navigate to an absolute or relative URL. */
export const loadUrl: (url: string) => void;

/** Browser navigation. */
export const goBack: () => void;
export const goForward: () => void;
export const reload: () => void;
export const stop: () => void;

/** Page lifecycle queries (polled from ArkTS to update toolbar state). */
export const canGoBack: () => boolean;
export const canGoForward: () => boolean;
export const isLoading: () => boolean;
export const getCurrentUrl: () => string;
export const getTitle: () => string;

/** 手机形态扩展状态: 标签页数、HTTPS 安全状态、当前页面缩放百分比. */
export interface PhoneUiState {
  tabCount: number;
  secure: boolean;
  zoomPercent: number;
}
export const getPhoneUiState: () => PhoneUiState;

/** 页面缩放; zoom < 0 表示重置 100%. */
export const setZoom: (zoom: number) => void;

/** 执行桌面 Firefox chrome 命令 (如 Cmd+AddBookmark、Cmd+Print 等). */
export const runChromeCommand: (command: string) => void;

/** 键盘事件转发 (XComponent onKeyEvent → inject_key). keycode=OHOS KeyCode, action 0=down 1=up. */
export const sendKey: (keycode: number, action: number, shift: boolean,
  ctrl: boolean, alt: boolean) => void;

/** 鼠标滚轮转发 (ArkTS onAxisEvent → inject_mouse_target). surfaceId 为空 = 主窗口; x/y 为窗口内 px. */
export const sendScroll: (surfaceId: string, x: number, y: number,
  vertical: number, horizontal: number) => void;

/** 注册 native IME 软键盘通道 (主线程, windowId 来自 ArkTS 窗口属性). 返回是否 attach 成功. */
export const setImeConfig: (windowId: number) => boolean;

/** 显示/收起系统软键盘. */
export const setImeVisible: (visible: boolean) => void;

/** 软键盘当前是否可见. */
export const isImeVisible: () => boolean;

/** 系统返回键 (onBackPress): 先关键盘, 否则 Alt+Left 返回导航. */
export const handleBack: () => void;
