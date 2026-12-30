/**
 * Firefox browser main page — native chrome replica.
 *
 * Firefox 的完整界面(标题栏/标签栏/导航栏/地址栏)由 Gecko 自绘 chrome
 * 在 XComponent 内渲染, 与桌面原生 Firefox 完全一致。ArkTS 层只承载
 * 全屏 XComponent (桌面形态), 或 Android Firefox 风格移动端工具栏
 * (手机竖屏形态, 由 userChrome.css 隐藏 Gecko 桌面 chrome)。
 *
 * 手机形态功能对齐桌面版:
 *   导航(后退/前进/刷新/停止/主页)、地址栏与搜索、标签页管理(新建/关闭/切换)、
 *   查找页面、书签、历史、下载、阅读模式、页面缩放、桌面版命令、打印、
 *   分享、复制网址、设置、退出、全屏、无痕模式提示。图标全部来自
 *   Firefox 官方 mozac_ic_* 矢量图标 (base/media/ffx_ic_*.svg), 无 emoji。
 *
 * 自适应: 依据 display 宽高/dpr/屏幕形状动态判定形态, 支持旋转、
 * 折叠屏展开/折叠、平板/手机分辨率差异; 菜单高度与按钮密度随可用高度调整。
 */
import * as ffxbridge from 'libffxbridge.so';
import Logger from '../utils/Logger';
import FilePickerUtil from '../utils/FilePickerUtil';
import WindowUtil from '../utils/WindowUtil';
import window from '@ohos.window';
import display from '@ohos.display';
import common from '@ohos.app.ability.common';
import pasteboard from '@ohos.pasteboard';
import { BusinessError } from '@kit.BasicServicesKit';
import emitter from '@ohos.events.emitter';

const MINIMIZED_EVENT_ID: number = 1006;
const RESIZE_EVENT_ID: number = 1007;

interface MinimizedPayload {
  count: number;
}

// 菜单项: 全部使用 Firefox 官方 SVG 资源, 无 emoji / 文字符号
interface MenuItem {
  label: string;
  icon: string;
  enabled: boolean;
  danger?: boolean;
  // 副标题 (Fenix 账号项: 登录 / 同步密码、书签等数据)
  caption?: string;
  // 行尾图标 (Fenix 更多项的展开箭头)
  trailing?: string;
  action: () => void;
}

@Entry
@Component
struct Index {
  private logger: Logger = new Logger('index');
  private xComponentId: string = '';
  private context: common.UIAbilityContext =
    this.getUIContext().getHostContext() as common.UIAbilityContext;

  @State loaded: boolean = false;
  @State minimizedSubs: number = 0;

  // 手机形态竖屏: ArkTS 绘制 Android 风格工具栏, Gecko 隐藏桌面 chrome
  @State phoneMode: boolean = false;
  @State screenW: number = 0;
  @State screenH: number = 0;
  @State phoneDpr: number = 1;
  @State urlText: string = '';
  @State pageTitle: string = '';
  @State loading: boolean = false;
  @State secure: boolean = false;
  @State canBack: boolean = false;
  @State canFwd: boolean = false;
  @State zoomPercent: number = 100;
  @State editingUrl: boolean = false;
  @State urlInput: string = '';
  @State showMenu: boolean = false;
  @State showTabs: boolean = false;
  @State moreExpanded: boolean = false;
  @State tabCount: number = 1;
  @State toastText: string = '';
  private navTimer: number = -1;
  private toastTimer: number = -1;

  // 修饰键跟踪: OHOS onKeyEvent 不携带修饰状态, 需自行跟踪,
  // 否则 Ctrl+T/Ctrl+L 等 Gecko 快捷键永远收不到修饰位。
  private shiftDown: boolean = false;
  private ctrlDown: boolean = false;
  private altDown: boolean = false;
  // OHOS KeyCode (与 @ohos.multimodalInput.keyCode 一致)
  private static readonly KC_SHIFT_L: number = 2047;
  private static readonly KC_SHIFT_R: number = 2048;
  private static readonly KC_CTRL_L: number = 2072;
  private static readonly KC_CTRL_R: number = 2073;
  private static readonly KC_ALT_L: number = 2045;
  private static readonly KC_ALT_R: number = 2046;

  aboutToAppear(): void {
    this.logger.info('aboutToAppear');
    this.updateDisplayMode();
    // 启动页由 Gecko chrome 的 about:home 负责, 与原生 Firefox 启动行为一致。
    try {
      // 启动页: 百度首页 (音视频已修复并真机验证: H.264 走 FFmpeg 8.0.1,
      // 音频走 cubeb OHAudio 后端, mov_bbb.mp4 视频+声音均正常, 见 BUG-033)。
      ffxbridge.setStartupUrl('https://www.baidu.com/');
    } catch (e) {
      this.logger.error(`setStartupUrl failed: ${(e as Error).message}`);
    }
    // BUG-158-28: 文件选择桥 (DocumentViewPicker)。
    try {
      FilePickerUtil.register();
    } catch (e) {
      this.logger.error(`filepicker register failed: ${(e as Error).message}`);
    }
    const minEvent: emitter.InnerEvent = { eventId: MINIMIZED_EVENT_ID };
    emitter.on(minEvent, this.onMinimizedEvent);
    const resizeEvent: emitter.InnerEvent = { eventId: RESIZE_EVENT_ID };
    emitter.on(resizeEvent, this.onResizeEvent);
    this.minimizedSubs = WindowUtil.getMinimizedSubCount();
    this.startNavPolling();
  }

  aboutToDisappear(): void {
    emitter.off(MINIMIZED_EVENT_ID, this.onMinimizedEvent);
    emitter.off(RESIZE_EVENT_ID, this.onResizeEvent);
    this.stopNavPolling();
    if (this.toastTimer >= 0) {
      clearTimeout(this.toastTimer);
      this.toastTimer = -1;
    }
  }

  // 形态与自适应: 竖屏(高>宽)且为手机/折叠态 → 移动端 UI;
  // 横屏/平板宽屏/桌面设备 → 桌面端完整 chrome UI。
  // 依据真实显示尺寸而非设备型号, 适配任意手机/折叠屏/平板分辨率。
  private updateDisplayMode(): void {
    try {
      const d = display.getDefaultDisplaySync();
      const w = px2vp(d.width);
      const h = px2vp(d.height);
      this.screenW = w;
      this.screenH = h;
      this.phoneDpr = d.densityPixels > 0 ? d.densityPixels : 1;
      // 手机竖屏判定: 高明显大于宽, 且宽度不超过平板阈值 (600vp)
      const portrait = h > w * 1.05;
      const phoneWidth = w <= 600;
      const nextPhoneMode = portrait && phoneWidth;
      this.phoneMode = nextPhoneMode;
      ffxbridge.setPhoneMode(nextPhoneMode, this.phoneDpr);
      this.logger.info(`display ${d.width}x${d.height} vp=${Math.round(w)}x${Math.round(h)} ` +
        `dpr=${d.densityPixels} phoneMode=${nextPhoneMode}`);
    } catch (e) {
      this.logger.error(`display detect failed: ${(e as Error).message}`);
    }
  }

  // 窗口尺寸变化(旋转/折叠屏/分屏/自由窗口): 重新评估形态并同步给 Gecko
  private onResizeEvent = (_data: emitter.EventData): void => {
    this.updateDisplayMode();
    this.startNavPolling();
  };

  private startNavPolling(): void {
    if (this.navTimer >= 0) return;
    this.navTimer = setInterval(() => this.pollNavState(), 400);
  }

  private stopNavPolling(): void {
    if (this.navTimer >= 0) {
      clearInterval(this.navTimer);
      this.navTimer = -1;
    }
  }

  private onMinimizedEvent = (data: emitter.EventData): void => {
    const payload = data.data as MinimizedPayload;
    if (payload) {
      this.minimizedSubs = payload.count;
    }
  };

  // 系统返回键 (组件方法, @Component 级): 手机形态下先关面板/退出编辑/
  // 页面后退, 根页面返回 false 交给系统退出应用; 桌面形态沿用 Gecko 处理。
  onBackPress(): boolean {
    if (this.phoneMode) {
      if (this.showMenu || this.showTabs) {
        this.closeSheets();
        return true;
      }
      if (this.editingUrl) {
        this.editingUrl = false;
        return true;
      }
      try {
        if (ffxbridge.isImeVisible()) {
          ffxbridge.handleBack();
          return true;
        }
      } catch (e) {
        // ignore
      }
      if (this.canBack) {
        this.goBack();
        return true;
      }
      return false;
    }
    try {
      ffxbridge.handleBack();
      return true;
    } catch (e) {
      this.logger.error(`handleBack failed: ${(e as Error).message}`);
      return false;
    }
  }

  // ---- 手机形态 UI 状态与操作 ----
  private pollNavState(): void {
    try {
      const url: string = ffxbridge.getCurrentUrl();
      const title: string = ffxbridge.getTitle();
      const loading: boolean = ffxbridge.isLoading();
      const back: boolean = ffxbridge.canGoBack();
      const fwd: boolean = ffxbridge.canGoForward();
      if (url !== this.urlText) this.urlText = url;
      if (title !== this.pageTitle) this.pageTitle = title;
      if (loading !== this.loading) this.loading = loading;
      if (back !== this.canBack) this.canBack = back;
      if (fwd !== this.canFwd) this.canFwd = fwd;
      if (this.phoneMode) {
        const state: ffxbridge.PhoneUiState = ffxbridge.getPhoneUiState();
        if (state.tabCount !== this.tabCount) this.tabCount = state.tabCount;
        if (state.secure !== this.secure) this.secure = state.secure;
        if (state.zoomPercent !== this.zoomPercent) this.zoomPercent = state.zoomPercent;
      }
    } catch (e) {
      // Gecko 尚未就绪时忽略
    }
  }

  private displayUrl(): string {
    if (!this.urlText || this.urlText === 'about:blank') {
      return '搜索或输入网址';
    }
    if (this.urlText.startsWith('about:')) {
      return this.pageTitle || this.urlText;
    }
    if (this.pageTitle && this.pageTitle.length > 0) {
      return this.pageTitle;
    }
    return this.urlText.replace(/^https?:\/\//, '').replace(/^www\./, '');
  }

  private showToast(msg: string): void {
    this.toastText = msg;
    if (this.toastTimer >= 0) clearTimeout(this.toastTimer);
    this.toastTimer = setTimeout(() => {
      this.toastText = '';
      this.toastTimer = -1;
    }, 1800);
  }

  private closeSheets(): void {
    this.showMenu = false;
    this.showTabs = false;
    this.moreExpanded = false;
  }

  // 地址栏站点信息图标: 与 Fenix BrowserToolbarMiddleware 的 SiteInfo 一致
  // (https → shield_checkmark, http → shield_slash, about/file → page_portrait,
  //  其它/未知 → globe)
  private siteIcon(): string {
    const u = this.urlText || '';
    if (u.startsWith('about:') || u.startsWith('file:')) {
      return 'ffx_ic_page';
    }
    if (u.startsWith('https:')) {
      return 'ffx_ic_shield_check';
    }
    if (u.startsWith('http:')) {
      return 'ffx_ic_shield_slash';
    }
    return 'ffx_ic_globe';
  }

  // 分享: OHOS SDK 18 无系统分享面板, 退化为复制链接
  private shareCurrentUrl(): void {
    this.copyCurrentUrl();
  }

  private sendKeyCombo(keycode: number, shift: boolean, ctrl: boolean): void {
    try {
      ffxbridge.sendKey(keycode, 0, shift, ctrl, false);
      ffxbridge.sendKey(keycode, 1, shift, ctrl, false);
    } catch (e) {
      this.logger.error(`sendKeyCombo ${keycode} failed: ${(e as Error).message}`);
    }
  }

  private sendCtrlKey(keycode: number): void {
    this.sendKeyCombo(keycode, false, true);
  }

  private runChromeCommand(cmd: string): void {
    try {
      ffxbridge.runChromeCommand(cmd);
    } catch (e) {
      this.logger.error(`runChromeCommand ${cmd} failed: ${(e as Error).message}`);
    }
  }

  private newTab(): void {
    this.sendCtrlKey(2036);
    if (this.tabCount < 99) this.tabCount++;
    this.closeSheets();
  }

  private closeCurrentTab(): void {
    this.sendCtrlKey(2039);
    if (this.tabCount > 1) this.tabCount--;
    this.closeSheets();
  }

  private selectPrevTab(): void {
    this.sendKeyCombo(2049, true, true);
    this.closeSheets();
  }

  private selectNextTab(): void {
    this.sendCtrlKey(2049);
    this.closeSheets();
  }

  private toggleReload(): void {
    if (this.loading) {
      try {
        ffxbridge.stop();
      } catch (e) {
        this.logger.error(`stop failed: ${(e as Error).message}`);
      }
    } else {
      try {
        ffxbridge.reload();
      } catch (e) {
        this.logger.error(`reload failed: ${(e as Error).message}`);
      }
    }
    this.closeSheets();
  }

  private goBack(): void {
    try {
      ffxbridge.goBack();
    } catch (e) {
      this.logger.error(`goBack failed: ${(e as Error).message}`);
    }
    this.closeSheets();
  }

  private goForward(): void {
    try {
      ffxbridge.goForward();
    } catch (e) {
      this.logger.error(`goForward failed: ${(e as Error).message}`);
    }
    this.closeSheets();
  }

  private goHome(): void {
    this.loadUrl('about:home');
  }

  private loadUrl(url: string): void {
    try {
      ffxbridge.loadUrl(url);
    } catch (e) {
      this.logger.error(`loadUrl failed: ${(e as Error).message}`);
    }
    this.closeSheets();
  }

  private copyCurrentUrl(): void {
    const url = this.urlText;
    if (!url) return;
    try {
      const data = pasteboard.createData(pasteboard.MIMETYPE_TEXT_PLAIN, url);
      pasteboard.getSystemPasteboard().setDataSync(data);
      this.showToast('已复制网址');
    } catch (e) {
      this.logger.error(`copy URL failed: ${(e as Error).message}`);
    }
    this.closeSheets();
  }

  private zoomIn(): void {
    try {
      ffxbridge.setZoom((this.zoomPercent + 25) / 100.0);
    } catch (e) {
      this.logger.error(`zoomIn failed: ${(e as Error).message}`);
    }
    this.closeSheets();
  }

  private zoomOut(): void {
    try {
      ffxbridge.setZoom((this.zoomPercent - 25) / 100.0);
    } catch (e) {
      this.logger.error(`zoomOut failed: ${(e as Error).message}`);
    }
    this.closeSheets();
  }

  private zoomReset(): void {
    try {
      ffxbridge.setZoom(-1);
    } catch (e) {
      this.logger.error(`zoomReset failed: ${(e as Error).message}`);
    }
    this.closeSheets();
  }

  private openUrlEditor(): void {
    this.closeSheets();
    this.urlInput = this.urlText;
    this.editingUrl = true;
    setTimeout(() => {
      try {
        focusControl.requestFocus('ffx-url-input');
      } catch (e) {
        // ignore
      }
    }, 120);
  }

  private submitUrl(): void {
    const input = this.urlInput.trim();
    if (!input) {
      this.editingUrl = false;
      return;
    }
    let target = input;
    const hasScheme = /^[a-zA-Z][a-zA-Z0-9+.-]*:/.test(input);
    if (!hasScheme) {
      if (/\s/.test(input) || !input.includes('.')) {
        target = 'https://www.baidu.com/s?wd=' + encodeURIComponent(input);
      } else {
        target = 'https://' + input;
      }
    }
    this.editingUrl = false;
    this.urlInput = '';
    this.loadUrl(target);
  }

  // 统一菜单项渲染 (Fenix MenuItem: 图标 24vp + 标题 + 可选副标题/行尾图标)
  @Builder
  MenuRow(item: MenuItem) {
    Row() {
      Image($r(`app.media.${item.icon}`))
        .width(24)
        .height(24)
        .fillColor(item.danger ? '#C5000F' : (item.enabled ? '#5F6368' : '#BDC1C6'))
        .margin({ right: 16 })
      Column() {
        Text(item.label)
          .fontSize(15)
          .fontColor(item.danger ? '#C5000F' : (item.enabled ? '#202124' : '#9AA0A6'))
        if (item.caption) {
          Text(item.caption)
            .fontSize(12)
            .fontColor('#5F6368')
            .margin({ top: 2 })
        }
      }
      .alignItems(HorizontalAlign.Start)
      .layoutWeight(1)

      if (item.trailing) {
        Image($r(`app.media.${item.trailing}`))
          .width(20)
          .height(20)
          .fillColor('#5F6368')
      }
    }
    .width('100%')
    .constraintSize({ minHeight: this.screenH < 520 ? 44 : 48 })
    .padding({ left: 16, right: 16, top: 8, bottom: 8 })
    .onClick(() => {
      if (item.enabled) {
        item.action();
      }
    })
  }

  // Fenix 资料库组: 图标在上、文字在下的磁贴
  @Builder
  LibraryTile(icon: string, label: string, action: () => void) {
    Column() {
      Image($r(`app.media.${icon}`))
        .width(24)
        .height(24)
        .fillColor('#5F6368')
      Text(label)
        .fontSize(12)
        .fontColor('#202124')
        .margin({ top: 6 })
        .maxLines(2)
        .textAlign(TextAlign.Center)
    }
    .layoutWeight(1)
    .padding({ top: 12, bottom: 12 })
    .onClick(() => {
      action();
    })
  }

  onXComponentLoad(): void {
    this.logger.info('XComponent loaded');
    try {
      this.xComponentId = ffxbridge.getXComponentId();
      this.logger.info(`xComponentId=${this.xComponentId}`);
      this.loaded = ffxbridge.isLoaded();
      this.logger.info(`bridge loaded=${this.loaded}`);
    } catch (e) {
      this.logger.error(`failed to query bridge: ${(e as Error).message}`);
    }
    setTimeout(() => {
      try {
        const ok: boolean = focusControl.requestFocus('ffx-render-surface');
        this.logger.info(`requestFocus → ${ok}`);
      } catch (e) {
        this.logger.error(`requestFocus failed: ${(e as Error).message}`);
      }
    }, 300);
  }

  onXComponentDestroy(): void {
    this.logger.info('XComponent destroyed');
  }

  // ---- 键盘转发: XComponent onKeyEvent → sendKey ----
  private handleKeyEvent(event: KeyEvent): boolean {
    try {
      this.logger.info(`key evt: code=${event.keyCode} type=${event.type}`);
      const isDown = event.type === KeyType.Down;
      switch (event.keyCode) {
        case Index.KC_SHIFT_L:
        case Index.KC_SHIFT_R:
          this.shiftDown = isDown;
          break;
        case Index.KC_CTRL_L:
        case Index.KC_CTRL_R:
          this.ctrlDown = isDown;
          break;
        case Index.KC_ALT_L:
        case Index.KC_ALT_R:
          this.altDown = isDown;
          break;
        default:
          break;
      }
      const action = isDown ? 0 : 1;
      ffxbridge.sendKey(event.keyCode, action,
        this.shiftDown, this.ctrlDown, this.altDown);
      return false;
    } catch (e) {
      this.logger.error(`sendKey: ${(e as Error).message}`);
      return false;
    }
  }

  // ---- 鼠标滚轮转发: onAxisEvent → sendScroll ----
  private handleAxisEvent(event: AxisEvent): void {
    try {
      if (event.action !== AxisAction.UPDATE) {
        return;
      }
      const v = event.getVerticalAxisValue();
      const h = event.getHorizontalAxisValue();
      if (v === 0 && h === 0) {
        return;
      }
      ffxbridge.sendScroll('', vp2px(event.x), vp2px(event.y), v, h);
    } catch (e) {
      this.logger.error(`sendScroll: ${(e as Error).message}`);
    }
  }

  build(): void {
    Stack({ alignContent: Alignment.Bottom }) {
      Column() {
        if (this.phoneMode) {
          if (this.editingUrl) {
            Row() {
              Image($r('app.media.ffx_ic_search'))
                .width(18).height(18).fillColor('#5F6368')
                .margin({ left: 8, right: 8 })
              TextInput({ text: this.urlInput, placeholder: '搜索或输入网址' })
                .id('ffx-url-input')
                .layoutWeight(1)
                .height(40)
                .fontSize(15)
                .backgroundColor('#F0F1F3')
                .borderRadius(20)
                .padding({ left: 8, right: 14 })
                .onChange((value: string) => {
                  this.urlInput = value;
                })
                .onSubmit((_key: EnterKeyType) => {
                  this.submitUrl();
                })
              Button('取消')
                .height(40)
                .fontSize(14)
                .fontColor('#0060DF')
                .backgroundColor(Color.Transparent)
                .margin({ left: 4 })
                .onClick(() => {
                  this.editingUrl = false;
                })
            }
            .width('100%')
            .height(56)
            .padding({ left: 6, right: 8 })
            .backgroundColor('#FFFFFF')
          } else {
            Row() {
              Row() {
                Image($r(`app.media.${this.siteIcon()}`))
                  .width(15)
                  .height(15)
                  .fillColor('#5F6368')
                Text(this.displayUrl())
                  .fontSize(15)
                  .fontColor('#202124')
                  .maxLines(1)
                  .textOverflow({ overflow: TextOverflow.Ellipsis })
                  .layoutWeight(1)
                  .margin({ left: 7 })
                // 加载指示: about:preferences 等重页面首帧较慢, 给出可见反馈
                if (this.loading) {
                  LoadingProgress()
                    .width(16)
                    .height(16)
                    .color('#0060DF')
                    .margin({ left: 6 })
                }
              }
              .layoutWeight(1)
              .height(40)
              .backgroundColor('#F0F1F3')
              .borderRadius(20)
              .padding({ left: 12, right: 12 })
              .onClick(() => {
                this.openUrlEditor();
              })

              // 标签计数: 对齐 Fenix TabCounter —— mozac_ic_tab_24 空外框 + 居中数字;
              // 超过 99 个标签改用 infinite_tabs 且不显示数字 (原 tab_number 图标自带
              // "88" 字形, 与计数文字叠加造成重叠)。
              Stack() {
                Image($r(this.tabCount > 99 ? 'app.media.ffx_ic_infinite_tabs' : 'app.media.ffx_ic_tab'))
                  .width(24)
                  .height(24)
                  .fillColor('#5F6368')
                if (this.tabCount <= 99) {
                  Text(`${this.tabCount}`)
                    .fontSize(this.tabCount > 9 ? 10 : 12)
                    .fontWeight(FontWeight.Bold)
                    .fontColor('#202124')
                }
              }
              .width(40)
              .height(40)
              .margin({ left: 4 })
              .onClick(() => {
                this.showTabs = true;
                this.showMenu = false;
              })

              // 菜单按钮: 固定 40x40 触控区, 图标 24x24 居中 (此前重复设置
              // width/height 导致图标被拉伸并与相邻元素重叠)
              Stack() {
                Image($r('app.media.ffx_ic_ellipsis_v'))
                  .width(24)
                  .height(24)
                  .fillColor('#5F6368')
              }
              .width(40)
              .height(40)
              .margin({ right: 2 })
              .onClick(() => {
                this.showMenu = true;
                this.showTabs = false;
              })
            }
            .width('100%')
            .height(56)
            .padding({ left: 8, right: 4 })
            .backgroundColor('#FFFFFF')
          }
        }
        XComponent({
          id: 'ffx-render-surface',
          type: XComponentType.SURFACE,
          libraryname: 'ffxbridge'
        })
          .width('100%')
          .layoutWeight(1)
          .id('ffx-render-surface')
          .focusable(true)
          .focusOnTouch(true)
          .onLoad(() => this.onXComponentLoad())
          .onDestroy(() => this.onXComponentDestroy())
          .onKeyEvent((event: KeyEvent) => this.handleKeyEvent(event))
          .onAxisEvent((event: AxisEvent) => this.handleAxisEvent(event))
          .onAreaChange((_old: Area, now: Area) => {
            const w = Math.round(vp2px(Number(now.width)));
            const h = Math.round(vp2px(Number(now.height)));
            if (w > 0 && h > 0) {
              try {
                ffxbridge.notifyLayoutSize(w, h);
              } catch (e) {
                this.logger.error(`notifyLayoutSize failed: ${(e as Error).message}`);
              }
            }
          })
      }
      .width('100%')
      .height('100%')

      if (this.phoneMode && (this.showMenu || this.showTabs)) {
        Column()
          .width('100%')
          .height('100%')
          .backgroundColor('#66000000')
          .onClick(() => {
            this.closeSheets();
          })
        if (this.showMenu) {
          this.buildMainMenu()
        }
        if (this.showTabs) {
          this.buildTabSheet()
        }
      }

      if (this.toastText.length > 0 && this.phoneMode) {
        Text(this.toastText)
          .fontSize(13)
          .fontColor('#FFFFFF')
          .backgroundColor('#CC202124')
          .borderRadius(16)
          .padding({ left: 16, right: 16, top: 8, bottom: 8 })
          .margin({ bottom: 40 })
      }

      if (this.minimizedSubs > 0 && !this.phoneMode) {
        Button(`恢复最小化窗口 (${this.minimizedSubs})`)
          .id('ffx-restore-minimized')
          .height(36)
          .fontSize(14)
          .fontColor('#FFFFFF')
          .backgroundColor('#CC333333')
          .borderRadius(18)
          .margin({ right: 16, bottom: 16 })
          .onClick(() => {
            try {
              WindowUtil.restoreMinimizedWindows();
            } catch (e) {
              this.logger.error(`restoreMinimizedWindows failed: ${(e as Error).message}`);
            }
          })
      }
    }
    .width('100%')
    .height('100%')
    .backgroundColor('#F0F0F0')
  }

  // 主菜单: 结构与图标对齐 Fenix (components/menu/BrowserMenuBuilder.kt + compose/MainMenu.kt)
  //   1) 顶部固定导航网格: 后退 / 前进 / 分享 / 刷新|停止
  //   2) 工具组: 书签 / 在页面中查找 / 扩展 / 更多(可展开子菜单)
  //   3) 资料库组: 历史 / 书签 / 下载 / 密码 (图标磁贴)
  //   4) 账号 + 设置组
  //   5) 退出组
  @Builder
  buildMainMenu() {
    Column() {
      // 1) 导航网格 (Fenix MenuNavigation: 4 项, 图标在上/文字在下, 固定在顶部)
      Row() {
        this.NavGridItem('ffx_ic_back', '后退', this.canBack, () => this.goBack())
        this.NavGridItem('ffx_ic_forward', '前进', this.canFwd, () => this.goForward())
        this.NavGridItem('ffx_ic_share', '分享', true, () => this.shareCurrentUrl())
        this.NavGridItem(this.loading ? 'ffx_ic_close' : 'ffx_ic_reload',
          this.loading ? '停止' : '刷新', true, () => this.toggleReload())
      }
      .width('100%')
      .padding({ left: 4, right: 4, top: 12, bottom: 12 })
      .backgroundColor('#FFFFFF')

      Scroll() {
        Column({ space: 8 }) {
          // 2) 工具组 (Fenix ToolsAndActionsMenuGroup)
          Column() {
            this.MenuRow({ label: '为页面添加书签', icon: 'ffx_ic_bookmark', enabled: true,
              action: () => { this.runChromeCommand('Browser:AddBookmarkAs'); this.closeSheets(); } })
            this.MenuRow({ label: '在页面中查找', icon: 'ffx_ic_search', enabled: true,
              action: () => { this.runChromeCommand('cmd_find'); this.closeSheets(); } })
            this.MenuRow({ label: '扩展', icon: 'ffx_ic_extension', enabled: true,
              action: () => this.loadUrl('about:addons') })
            this.MenuRow({ label: '更多', icon: 'ffx_ic_ellipsis_h', enabled: true,
              trailing: this.moreExpanded ? 'ffx_ic_chevron_up' : 'ffx_ic_chevron_down',
              action: () => { this.moreExpanded = !this.moreExpanded; } })
            if (this.moreExpanded) {
              // 更多子菜单 (Fenix MoreSettingsSubmenu + 桌面版等价能力)
              this.MenuRow({ label: '翻译页面', icon: 'ffx_ic_translate', enabled: true,
                action: () => { this.runChromeCommand('cmd_translate'); this.closeSheets(); } })
              this.MenuRow({ label: '反馈网站问题', icon: 'ffx_ic_report', enabled: true,
                action: () => { this.runChromeCommand('cmd_reportBrokenSite'); this.closeSheets(); } })
              this.MenuRow({ label: '打印', icon: 'ffx_ic_print', enabled: true,
                action: () => { this.runChromeCommand('cmd_print'); this.closeSheets(); } })
              this.MenuRow({ label: '阅读模式', icon: 'ffx_ic_reader', enabled: true,
                action: () => { this.runChromeCommand('View:ReaderView'); this.closeSheets(); } })
              this.MenuRow({ label: '放大页面', icon: 'ffx_ic_text_size', enabled: true,
                action: () => this.zoomIn() })
              this.MenuRow({ label: '重置缩放', icon: 'ffx_ic_reset', enabled: true,
                action: () => this.zoomReset() })
              this.MenuRow({ label: '主页', icon: 'ffx_ic_home', enabled: true,
                action: () => this.goHome() })
              this.MenuRow({ label: '复制链接', icon: 'ffx_ic_copy', enabled: true,
                action: () => this.copyCurrentUrl() })
              this.MenuRow({ label: '帮助', icon: 'ffx_ic_help_circle', enabled: true,
                action: () => this.loadUrl('about:support') })
            }
          }
          .width('100%')
          .backgroundColor('#FFFFFF')
          .borderRadius(16)

          // 3) 资料库组 (Fenix LibraryMenuGroup: 4 个图标磁贴)
          Row() {
            this.LibraryTile('ffx_ic_history', '历史', () => this.loadUrl('about:history'))
            this.LibraryTile('ffx_ic_bookmark_tray', '书签', () => this.loadUrl('about:bookmarks'))
            this.LibraryTile('ffx_ic_download', '下载', () => this.loadUrl('about:downloads'))
            this.LibraryTile('ffx_ic_passwords', '密码', () => this.loadUrl('about:logins'))
          }
          .width('100%')
          .backgroundColor('#FFFFFF')
          .borderRadius(16)

          // 4) 账号 + 设置组
          Column() {
            this.MenuRow({ label: '登录', icon: 'ffx_ic_account', enabled: true,
              caption: '同步密码、书签等数据',
              action: () => this.loadUrl('about:preferences#sync') })
            this.MenuRow({ label: '设置', icon: 'ffx_ic_settings', enabled: true,
              action: () => this.loadUrl('about:preferences') })
          }
          .width('100%')
          .backgroundColor('#FFFFFF')
          .borderRadius(16)

          // 5) 退出组 (Fenix QuitMenuGroup)
          Column() {
            this.MenuRow({ label: '退出 Firefox', icon: 'ffx_ic_quit', enabled: true, danger: true,
              action: () => { this.runChromeCommand('cmd_quitApplication'); this.closeSheets(); } })
          }
          .width('100%')
          .backgroundColor('#FFFFFF')
          .borderRadius(16)
        }
        .width('100%')
        .padding({ left: 8, right: 8, top: 8, bottom: 16 })
      }
      .width('100%')
      .layoutWeight(1)
      .constraintSize({ maxHeight: this.screenH > 0 ? this.screenH * 0.7 : 520 })
      .align(Alignment.Top)
    }
    .width('100%')
    .backgroundColor('#F0F1F3')
    .borderRadius({ topLeft: 16, topRight: 16 })
  }

  // 导航网格项 (Fenix MenuNavItem: 图标在上, 文字在下, 等宽)
  @Builder
  NavGridItem(icon: string, label: string, enabled: boolean, action: () => void) {
    Column() {
      Image($r(`app.media.${icon}`))
        .width(24)
        .height(24)
        .fillColor(enabled ? '#5F6368' : '#BDC1C6')
      Text(label)
        .fontSize(12)
        .fontColor(enabled ? '#202124' : '#9AA0A6')
        .margin({ top: 4 })
        .maxLines(2)
        .textAlign(TextAlign.Center)
    }
    .layoutWeight(1)
    .padding({ top: 4, bottom: 4 })
    .onClick(() => {
      if (enabled) {
        action();
      }
    })
  }

  @Builder
  buildTabSheet() {
    Column() {
      Row() {
        Text(`标签页 (${this.tabCount})`)
          .fontSize(14)
          .fontColor('#5F6368')
          .layoutWeight(1)
        Image($r('app.media.ffx_ic_close'))
          .width(18).height(18).fillColor('#5F6368')
          .onClick(() => this.closeSheets())
      }
      .width('100%').height(40).padding({ left: this.screenW < 360 ? 14 : 20, right: this.screenW < 360 ? 14 : 20 })

      // 当前标签页卡片
      Row() {
        Image($r(`app.media.${this.siteIcon()}`))
          .width(14).height(14).fillColor('#5F6368')
        Text(this.displayUrl())
          .fontSize(14).fontColor('#202124')
          .maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
          .layoutWeight(1).margin({ left: 8 })
        Image($r('app.media.ffx_ic_close'))
          .width(18).height(18).fillColor('#5F6368')
          .margin({ left: 8 })
          .onClick(() => this.closeCurrentTab())
      }
      .width('100%')
      .height(48)
      .backgroundColor('#F0F1F3')
      .borderRadius(8)
      .padding({ left: 12, right: 12 })
      .margin({ bottom: 8 })

      this.MenuRow({ label: '新建标签页', icon: 'ffx_ic_plus', enabled: true,
        action: () => this.newTab() })
      this.MenuRow({ label: '关闭当前标签页', icon: 'ffx_ic_tab_close',
        enabled: this.tabCount > 1, action: () => this.closeCurrentTab() })
      this.MenuRow({ label: '下一个标签页', icon: 'ffx_ic_chevron_right',
        enabled: this.tabCount > 1, action: () => this.selectNextTab() })
      this.MenuRow({ label: '上一个标签页', icon: 'ffx_ic_chevron_left',
        enabled: this.tabCount > 1, action: () => this.selectPrevTab() })
      this.MenuRow({ label: '在新标签页中打开', icon: 'ffx_ic_tab_tray', enabled: true,
        action: () => { ffxbridge.openUrlNewTab('about:newtab'); this.closeSheets(); } })
    }
    .width('100%')
    .backgroundColor('#FFFFFF')
    .borderRadius({ topLeft: 16, topRight: 16 })
    .padding({
      top: 8,
      bottom: 12,
      left: this.screenW < 360 ? 14 : 20,
      right: this.screenW < 360 ? 14 : 20
    })
  }
}
