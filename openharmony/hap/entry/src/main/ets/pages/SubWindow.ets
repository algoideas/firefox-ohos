/*
 * 第二个浏览器窗口的宿主页面（多 Surface 阶段 2）。
 * XComponent 不用 libraryname（native 模块每个 .so 只对一个 XComponent
 * 生效）；改用 XComponentController.getXComponentSurfaceId() 把子 surface
 * 的 id 交给 libffxbridge，由 native 侧
 * OH_NativeWindow_CreateNativeWindowFromSurfaceId 建立 OHNativeWindow 并
 * 绑定到对应的 Gecko toplevel（见 PORTING §12）。
 */
import * as ffxbridge from 'libffxbridge.so';
import Logger from '../utils/Logger';
import WindowUtil from '../utils/WindowUtil';
import emitter from '@ohos.events.emitter';

const logger = new Logger('SubWindow');
const TITLE_EVENT_ID: number = 1001;
const FULLSCREEN_EVENT_ID: number = 1002;
const TOGGLEMAX_EVENT_ID: number = 1004;

interface TitlePayload {
  id: string;
  title: string;
}

interface FullscreenPayload {
  id: string;
  full: number;
}

interface ToggleMaxPayload {
  id: string;
}

@Entry
@Component
struct SubWindow {
  @State pageTitle: string = '';
  @State windowFullscreen: boolean = false;
  private controller: XComponentController = new XComponentController();
  private surfaceId: string = '';
  private areaW: number = 0;   // vp
  private areaH: number = 0;   // vp
  private bound: boolean = false;
  private claimed: boolean = false;
  private lastPxW: number = 0;
  private lastPxH: number = 0;
  private dragStartX: number = -1;
  private dragStartY: number = -1;
  private lastTitleTap: number = 0;
  /* 阶段 16: 贴边状态 0=无 1=左半屏 2=右半屏；preSnap 用于拖离还原。 */
  private snapState: number = 0;
  private preSnapX: number = 0;
  private preSnapY: number = 0;
  private preSnapW: number = 0;
  private preSnapH: number = 0;
  private resizeStartX: number = 0;
  private resizeStartY: number = 0;
  private resizeStartW: number = 0;
  private resizeStartH: number = 0;
  @State maximized: boolean = false;
  @State minHover: boolean = false;
  @State maxHover: boolean = false;
  @State closeHover: boolean = false;
  private savedX: number = 0;
  private savedY: number = 0;
  private savedW: number = 1280;
  private savedH: number = 800;

  aboutToAppear(): void {
    const event: emitter.InnerEvent = { eventId: TITLE_EVENT_ID };
    emitter.on(event, this.onTitleEvent);
    const fsEvent: emitter.InnerEvent = { eventId: FULLSCREEN_EVENT_ID };
    emitter.on(fsEvent, this.onFullscreenEvent);
    const maxEvent: emitter.InnerEvent = { eventId: TOGGLEMAX_EVENT_ID };
    emitter.on(maxEvent, this.onToggleMaxEvent);
  }

  aboutToDisappear(): void {
    emitter.off(TITLE_EVENT_ID, this.onTitleEvent);
    emitter.off(FULLSCREEN_EVENT_ID, this.onFullscreenEvent);
    emitter.off(TOGGLEMAX_EVENT_ID, this.onToggleMaxEvent);
  }

  private onTitleEvent = (data: emitter.EventData): void => {
    const payload = data.data as TitlePayload;
    if (payload && payload.id === this.surfaceId) {
      this.pageTitle = payload.title;
    }
  };

  private onFullscreenEvent = (data: emitter.EventData): void => {
    const payload = data.data as FullscreenPayload;
    if (payload && payload.id === this.surfaceId) {
      this.windowFullscreen = payload.full === 1;
    }
  };

  private onToggleMaxEvent = (data: emitter.EventData): void => {
    const payload = data.data as ToggleMaxPayload;
    if (payload && payload.id === this.surfaceId) {
      this.onSubMaximize();
    }
  };

  /* 系统窗口标题栏图标（20vp 画布，按真机系统窗口逐像素校准）：
   * Path 命令坐标为 px，按当前 density 换算，1.2vp 描边走抗锯齿；
   * 图标颜色 #C7000000（系统实测 alpha≈0.78），
   * 最大化/还原可见 15px、最小化 15px、关闭 13px。 */
  private iconMaxPath(): string {
    const a = vp2px(5);
    const b = vp2px(9.4);
    const c = vp2px(10.6);
    const d = vp2px(15);
    return `M${a} ${b} V${a} H${b} M${d} ${c} V${d} H${c}`;
  }

  private iconRestorePath(): string {
    const a = vp2px(4.4);
    const b = vp2px(8.3);
    const c = vp2px(11.7);
    const d = vp2px(15.6);
    return `M${a} ${b} H${b} V${a} M${c} ${c} H${d} M${c} ${c} V${d}`;
  }

  private iconMinPath(): string {
    return `M${vp2px(4)} ${vp2px(10)} H${vp2px(16)}`;
  }

  private iconClosePath(): string {
    const a = vp2px(5);
    const b = vp2px(15);
    return `M${a} ${a} L${b} ${b} M${b} ${a} L${a} ${b}`;
  }

  build(): void {
    Column() {
      /* Windows 风格 8 方向缩放边框：上/下/左/右四条边 + 四个角。
       * 边框位于 XComponent surface 之外（ArkUI 无法覆盖 SURFACE 区域）；
       * 最大化/全屏时全部收为 0，内容铺满。 */
      Row() {
        Row()
          .width((this.windowFullscreen || this.maximized) ? 0 : 8)
          .height((this.windowFullscreen || this.maximized) ? 0 : 8)
          .backgroundColor('#D8D8D8')
          .gesture(
            PanGesture({ fingers: 1 })
              .onActionStart(() => this.onResizeStart())
              .onActionUpdate((event: GestureEvent) => this.onResizeTopLeft(event))
              .onActionEnd(() => this.onResizeEnd())
          )
        Row()
          .layoutWeight(1)
          .height((this.windowFullscreen || this.maximized) ? 0 : 8)
          .backgroundColor('#E4E4E4')
          .gesture(
            PanGesture({ fingers: 1 })
              .onActionStart(() => this.onResizeStart())
              .onActionUpdate((event: GestureEvent) => this.onResizeTop(event))
              .onActionEnd(() => this.onResizeEnd())
          )
        Row()
          .width((this.windowFullscreen || this.maximized) ? 0 : 8)
          .height((this.windowFullscreen || this.maximized) ? 0 : 8)
          .backgroundColor('#D8D8D8')
          .gesture(
            PanGesture({ fingers: 1 })
              .onActionStart(() => this.onResizeStart())
              .onActionUpdate((event: GestureEvent) => this.onResizeTopRight(event))
              .onActionEnd(() => this.onResizeEnd())
          )
      }
      .width('100%')
      .height((this.windowFullscreen || this.maximized) ? 0 : 8)

      Row() {
        /* 左边缘覆盖标题栏与内容区（窗口边框语义）。 */
        Column()
          .width((this.windowFullscreen || this.maximized) ? 0 : 8)
          .height('100%')
          .backgroundColor('#E4E4E4')
          .gesture(
            PanGesture({ fingers: 1 })
              .onActionStart(() => this.onResizeStart())
              .onActionUpdate((event: GestureEvent) => this.onResizeLeft(event))
              .onActionEnd(() => this.onResizeEnd())
          )

        Column() {
          /* 子窗口不支持系统装饰（setWindowDecorVisible 失败），这里用
           * ArkTS 顶部条提供“窗口标题 + 关闭按钮”。关闭走 Gecko 正常
           * 关窗流程（RequestWindowClose），随后 closesub 销毁本窗口。 */
          Row() {
            /* 双击标题文字/空白区最大化/还原；按钮区独立，避免与按钮
             * onClick 叠加（双击 □/× 不应切换窗口状态）。 */
            Row() {
              Text(this.pageTitle.length > 0 ? this.pageTitle : 'Firefox')
                .fontSize(16)
                .fontWeight(FontWeight.Medium)
                .fontColor('#000000')
                .margin({ left: 12 })
                .maxLines(1)
                .textOverflow({ overflow: TextOverflow.Ellipsis })
                .constraintSize({ maxWidth: 560 })
            }
            .layoutWeight(1)
            .height('100%')
            .alignItems(VerticalAlign.Center)
            .onClick(() => this.onTitleTap())
            /* 窗口控制键对齐系统窗口（ContainerModal / PC 标题栏）：
             * 顺序 最大化/还原、最小化、关闭；按钮 28vp、4vp 圆角、
             * 间距 12vp、右侧留白 20vp；图标可见 12vp，悬停背景
             * #0C000000（关闭 #FA2A2D + 白色图标），图标放大 1.1。 */
            Row({ space: 12 }) {
              Button() {
                Path()
                  .width(20)
                  .height(20)
                  .commands(this.maximized ? this.iconRestorePath() : this.iconMaxPath())
                  .stroke('#C7000000')
                  .strokeWidth(1.2)
                  .fillOpacity(0)
                  .antiAlias(true)
                  .scale({ x: this.maxHover ? 1.1 : 1.0, y: this.maxHover ? 1.1 : 1.0 })
              }
              .id('ffx-sub-max')
              .type(ButtonType.Normal)
              .width(28)
              .height(28)
              .borderRadius(4)
              .backgroundColor(this.maxHover ? '#0C000000' : '#00000000')
              .hoverEffect(HoverEffect.None)
              .stateEffect(true)
              .focusable(false)
              .responseRegion({ x: -8, y: -8, width: 40, height: 40 })
              .onHover((isHover: boolean) => {
                this.maxHover = isHover;
              })
              .onClick(() => this.onSubMaximize())

              Button() {
                Path()
                  .width(20)
                  .height(20)
                  .commands(this.iconMinPath())
                  .stroke('#C7000000')
                  .strokeWidth(1.2)
                  .fillOpacity(0)
                  .antiAlias(true)
                  .scale({ x: this.minHover ? 1.1 : 1.0, y: this.minHover ? 1.1 : 1.0 })
              }
              .id('ffx-sub-min')
              .type(ButtonType.Normal)
              .width(28)
              .height(28)
              .borderRadius(4)
              .backgroundColor(this.minHover ? '#0C000000' : '#00000000')
              .hoverEffect(HoverEffect.None)
              .stateEffect(true)
              .focusable(false)
              .responseRegion({ x: -8, y: -8, width: 40, height: 40 })
              .onHover((isHover: boolean) => {
                this.minHover = isHover;
              })
              .onClick(() => WindowUtil.minimizeWindow(this.surfaceId))

              Button() {
                Path()
                  .width(20)
                  .height(20)
                  .commands(this.iconClosePath())
                  .stroke(this.closeHover ? '#FFFFFF' : '#C7000000')
                  .strokeWidth(1.2)
                  .fillOpacity(0)
                  .antiAlias(true)
                  .scale({ x: this.closeHover ? 1.1 : 1.0, y: this.closeHover ? 1.1 : 1.0 })
              }
              .id('ffx-sub-close')
              .type(ButtonType.Normal)
              .width(28)
              .height(28)
              .borderRadius(4)
              .backgroundColor(this.closeHover ? '#FA2A2D' : '#00000000')
              .hoverEffect(HoverEffect.None)
              .stateEffect(true)
              .focusable(false)
              .responseRegion({ x: -8, y: -8, width: 40, height: 40 })
              .onHover((isHover: boolean) => {
                this.closeHover = isHover;
              })
              .onClick(() => this.onSubClose())
            }
            .height('100%')
            .padding({ left: 12, right: 20 })
            .alignItems(VerticalAlign.Center)
          }
          .width('100%')
          .height(37)
          .backgroundColor('#E6E5EA')
          .alignItems(VerticalAlign.Center)
          /* 全屏时隐藏自绘标题栏，让 XComponent 铺满整个窗口。 */
          .visibility(this.windowFullscreen ? Visibility.None : Visibility.Visible)
          /* 桌面式拖拽：按住标题栏移动子窗口（moveWindowTo, px）。 */
          .gesture(
            PanGesture({ fingers: 1 })
              .onActionStart(() => {
                /* 从贴边状态拖离：先还原贴边前的尺寸/位置，再从该位置
                 * 跟随指针（Windows/GNOME 的 unsnap 语义）。 */
                if (this.snapState !== 0 && this.preSnapW > 0) {
                  /* 在贴边位置恢复原尺寸（不跳回原坐标），再从当前位置
                   * 跟随指针；避免 resize 与拖拽坐标竞争造成跳变。 */
                  this.snapState = 0;
                  const cur = WindowUtil.getWindowPosition(this.surfaceId);
                  const cx = cur ? cur.x : this.preSnapX;
                  const cy = cur ? cur.y : this.preSnapY;
                  WindowUtil.setWindowRect(this.surfaceId, cx, cy,
                    this.preSnapW, this.preSnapH);
                  this.dragStartX = cx;
                  this.dragStartY = cy;
                  return;
                }
                const p = WindowUtil.getWindowPosition(this.surfaceId);
                if (p) {
                  this.dragStartX = p.x;
                  this.dragStartY = p.y;
                }
              })
              .onActionUpdate((event: GestureEvent) => {
                if (this.dragStartX < 0) {
                  return;
                }
                WindowUtil.moveWindow(this.surfaceId,
                  this.dragStartX + vp2px(event.offsetX),
                  this.dragStartY + vp2px(event.offsetY));
              })
              .onActionEnd(() => {
                if (this.dragStartX < 0) {
                  return;
                }
                this.dragStartX = -1;
                this.dragStartY = -1;
                this.applySnap();
              })
          )

          Row() {
            Stack() {
              XComponent({
                id: 'ffx-sub-surface',
                type: XComponentType.SURFACE,
                controller: this.controller
              })
                .width('100%')
                .height('100%')
                .id('ffx-sub-surface')
                .onLoad(() => this.onSubLoad())
                .onDestroy(() => this.onSubDestroy())
                .onTouch((event: TouchEvent) => this.onSubTouch(event))
                .onMouse((event: MouseEvent) => this.onSubMouse(event))
                .onAxisEvent((event: AxisEvent) => this.onSubAxis(event))
                .onAreaChange((_old: Area, now: Area) => {
                  this.areaW = Number(now.width);
                  this.areaH = Number(now.height);
                  logger.info(`sub area changed ${this.areaW}x${this.areaH} vp`);
                  this.tryBind();
                  this.resizeIfNeeded();
                })
            }
            .layoutWeight(1)
            .height('100%')
          }
          .width('100%')
          .layoutWeight(1)
        }
        .layoutWeight(1)
        .height('100%')

        Column()
          .width((this.windowFullscreen || this.maximized) ? 0 : 8)
          .height('100%')
          .backgroundColor('#E4E4E4')
          .gesture(
            PanGesture({ fingers: 1 })
              .onActionStart(() => this.onResizeStart())
              .onActionUpdate((event: GestureEvent) => this.onResizeRight(event))
              .onActionEnd(() => this.onResizeEnd())
          )
      }
      .width('100%')
      .layoutWeight(1)

      Row() {
        Row()
          .width((this.windowFullscreen || this.maximized) ? 0 : 8)
          .height((this.windowFullscreen || this.maximized) ? 0 : 8)
          .backgroundColor('#D8D8D8')
          .gesture(
            PanGesture({ fingers: 1 })
              .onActionStart(() => this.onResizeStart())
              .onActionUpdate((event: GestureEvent) => this.onResizeBottomLeft(event))
              .onActionEnd(() => this.onResizeEnd())
          )
        Row()
          .layoutWeight(1)
          .height((this.windowFullscreen || this.maximized) ? 0 : 8)
          .backgroundColor('#E4E4E4')
          .gesture(
            PanGesture({ fingers: 1 })
              .onActionStart(() => this.onResizeStart())
              .onActionUpdate((event: GestureEvent) => this.onResizeBottom(event))
              .onActionEnd(() => this.onResizeEnd())
          )
        Row()
          .width((this.windowFullscreen || this.maximized) ? 0 : 8)
          .height((this.windowFullscreen || this.maximized) ? 0 : 8)
          .backgroundColor('#D8D8D8')
          .gesture(
            PanGesture({ fingers: 1 })
              .onActionStart(() => this.onResizeStart())
              .onActionUpdate((event: GestureEvent) => this.onResizeBottomRight(event))
              .onActionEnd(() => this.onResizeEnd())
          )
      }
      .width('100%')
      .height((this.windowFullscreen || this.maximized) ? 0 : 8)
    }
    .width('100%')
    .height('100%')
    /* 键盘焦点放在根容器，而不是 XComponent 表面：XComponent 有 surface
     * 时会吞掉硬件键（主窗口必须用 native RegisterKeyEventCallback，
     * BUG-037），ArkTS onKeyEvent 在它上面不触发。根容器聚焦后按键经
     * onKeyEvent → injectSubKey 定向到本窗口。 */
    .focusable(true)
    .defaultFocus(true)
    .onKeyEvent((event: KeyEvent) => this.onSubKey(event))
  }

  private canResize(): boolean {
    return this.surfaceId.length > 0 && !this.maximized && !this.windowFullscreen;
  }

  private onResizeStart(): void {
    if (!this.canResize()) {
      this.resizeStartW = 0;
      this.resizeStartH = 0;
      return;
    }
    const r = WindowUtil.getWindowRect(this.surfaceId);
    if (!r) {
      this.resizeStartW = 0;
      this.resizeStartH = 0;
      return;
    }
    /* 手动缩放后贴边状态失效，下次贴边重新记录 preSnap。 */
    this.snapState = 0;
    this.resizeStartX = r.x;
    this.resizeStartY = r.y;
    this.resizeStartW = r.w;
    this.resizeStartH = r.h;
  }

  private onResizeRight(event: GestureEvent): void {
    if (this.resizeStartW <= 0) {
      return;
    }
    const w = Math.max(400, this.resizeStartW + vp2px(event.offsetX));
    WindowUtil.resizeWindow(this.surfaceId, w, this.resizeStartH);
  }

  private onResizeBottom(event: GestureEvent): void {
    if (this.resizeStartH <= 0) {
      return;
    }
    const h = Math.max(300, this.resizeStartH + vp2px(event.offsetY));
    WindowUtil.resizeWindow(this.surfaceId, this.resizeStartW, h);
  }

  private onResizeBottomRight(event: GestureEvent): void {
    if (this.resizeStartW <= 0) {
      return;
    }
    const w = Math.max(400, this.resizeStartW + vp2px(event.offsetX));
    const h = Math.max(300, this.resizeStartH + vp2px(event.offsetY));
    WindowUtil.resizeWindow(this.surfaceId, w, h);
  }

  /* 左/上边缘缩放需要同时移动窗口：保持对侧边缘不动。
   * setWindowRect 内部先 move 再 resize。 */
  private onResizeLeft(event: GestureEvent): void {
    if (this.resizeStartW <= 0) {
      return;
    }
    const w = Math.max(400, this.resizeStartW - vp2px(event.offsetX));
    const x = this.resizeStartX + this.resizeStartW - w;
    WindowUtil.setWindowRect(this.surfaceId, x, this.resizeStartY, w,
      this.resizeStartH);
  }

  private onResizeTop(event: GestureEvent): void {
    if (this.resizeStartH <= 0) {
      return;
    }
    const h = Math.max(300, this.resizeStartH - vp2px(event.offsetY));
    const y = this.resizeStartY + this.resizeStartH - h;
    WindowUtil.setWindowRect(this.surfaceId, this.resizeStartX, y,
      this.resizeStartW, h);
  }

  private onResizeTopLeft(event: GestureEvent): void {
    if (this.resizeStartW <= 0) {
      return;
    }
    const w = Math.max(400, this.resizeStartW - vp2px(event.offsetX));
    const h = Math.max(300, this.resizeStartH - vp2px(event.offsetY));
    const x = this.resizeStartX + this.resizeStartW - w;
    const y = this.resizeStartY + this.resizeStartH - h;
    WindowUtil.setWindowRect(this.surfaceId, x, y, w, h);
  }

  private onResizeTopRight(event: GestureEvent): void {
    if (this.resizeStartW <= 0) {
      return;
    }
    const w = Math.max(400, this.resizeStartW + vp2px(event.offsetX));
    const h = Math.max(300, this.resizeStartH - vp2px(event.offsetY));
    const y = this.resizeStartY + this.resizeStartH - h;
    WindowUtil.setWindowRect(this.surfaceId, this.resizeStartX, y, w, h);
  }

  private onResizeBottomLeft(event: GestureEvent): void {
    if (this.resizeStartW <= 0) {
      return;
    }
    const w = Math.max(400, this.resizeStartW - vp2px(event.offsetX));
    const x = this.resizeStartX + this.resizeStartW - w;
    const h = Math.max(300, this.resizeStartH + vp2px(event.offsetY));
    WindowUtil.setWindowRect(this.surfaceId, x, this.resizeStartY, w, h);
  }

  private onResizeEnd(): void {
    this.resizeStartX = 0;
    this.resizeStartY = 0;
    this.resizeStartW = 0;
    this.resizeStartH = 0;
  }

  private onTitleTap(): void {
    const now = Date.now();
    if (now - this.lastTitleTap < 350) {
      this.lastTitleTap = 0;
      this.onSubMaximize();
    } else {
      this.lastTitleTap = now;
    }
  }

  /* 桌面式最大化/还原；GDK 侧 resize/bind 已 marshal 到 GTK 主循环，
   * 避免 surface 失效与 GTK draw frame 的跨线程竞态。 */
  /* 阶段 16: 拖拽释放时贴边：顶部→最大化；左/右→半屏平铺。 */
  private applySnap(): void {
    if (this.surfaceId.length === 0 || this.maximized || this.windowFullscreen) {
      return;
    }
    const r = WindowUtil.getWindowRect(this.surfaceId);
    if (!r) {
      return;
    }
    const s = WindowUtil.getScreenSize();
    const T = 12;
    if (r.y <= T) {
      this.onSubMaximize();
      return;
    }
    let x = 0, y = 0, w = 0, h = 0, state = 0;
    if (r.x <= T) {
      x = 0;
      w = Math.floor(s.x / 2);
      h = s.y - 120;
      state = 1;
    } else if (r.x + r.w >= s.x - T) {
      x = Math.floor(s.x / 2);
      w = s.x - x;
      h = s.y - 120;
      state = 2;
    }
    if (state === 0) {
      return;
    }
    if (this.snapState === 0) {
      this.preSnapX = r.x;
      this.preSnapY = r.y;
      this.preSnapW = r.w;
      this.preSnapH = r.h;
    }
    this.snapState = state;
    logger.info(`sub snap ${state === 1 ? 'left' : 'right'} ${w}x${h}`);
    WindowUtil.setWindowRect(this.surfaceId, x, y, w, h);
  }

  private onSubMaximize(): void {
    if (this.surfaceId.length === 0) {
      return;
    }
    try {
      if (!this.maximized) {
        if (this.snapState !== 0 && this.preSnapW > 0) {
          this.savedX = this.preSnapX;
          this.savedY = this.preSnapY;
          this.savedW = this.preSnapW;
          this.savedH = this.preSnapH;
        } else {
          const r = WindowUtil.getWindowRect(this.surfaceId);
          if (r) {
            this.savedX = r.x;
            this.savedY = r.y;
            this.savedW = r.w;
            this.savedH = r.h;
          }
        }
        this.snapState = 0;
        const s = WindowUtil.getScreenSize();
        WindowUtil.setWindowRect(this.surfaceId, 0, 0, s.x, s.y - 120);
        this.maximized = true;
        logger.info('sub maximize');
      } else {
        WindowUtil.setWindowRect(this.surfaceId, this.savedX, this.savedY,
                                 this.savedW, this.savedH);
        this.maximized = false;
        logger.info('sub restore');
      }
    } catch (e) {
      logger.error(`maximize toggle failed: ${(e as Error).message}`);
    }
  }

  private onSubClose(): void {
    logger.info('sub close button');
    try {
      if (this.surfaceId.length > 0) {
        ffxbridge.closeSubSurface(this.surfaceId);
      }
    } catch (e) {
      logger.error(`closeSubSurface failed: ${(e as Error).message}`);
    }
  }

  private onSubKey(event: KeyEvent): void {
    try {
      let action: number = -1;
      if (event.type === KeyType.Down) {
        action = 0;
      } else if (event.type === KeyType.Up) {
        action = 1;
      } else {
        return;
      }
      if (!this.bound) {
        return;
      }
      /* 组合键状态：onKeyEvent 对 Alt 等 modifier-only 事件可能不下发，
       * 直接读 KeyEvent.getModifierKeyState（bit0 Shift/1 Ctrl/2 Alt）。 */
      const gmk = event.getModifierKeyState;
      if (gmk) {
        try {
          let mods = 0;
          if (event.getModifierKeyState!(['Shift'])) mods |= 1;
          if (event.getModifierKeyState!(['Ctrl'])) mods |= 2;
          if (event.getModifierKeyState!(['Alt'])) mods |= 4;
          ffxbridge.injectSubKey(this.surfaceId, event.keyCode, action, mods);
          return;
        } catch (e) {
          logger.info(`modifier state unavailable: ${(e as Error).message}`);
        }
      }
      ffxbridge.injectSubKey(this.surfaceId, event.keyCode, action);
    } catch (e) {
      logger.error(`injectSubKey failed: ${(e as Error).message}`);
    }
  }

  private onSubDestroy(): void {
    logger.info('sub XComponent destroyed');
    if (this.surfaceId.length > 0) {
      WindowUtil.releaseSurface(this.surfaceId);
    }
    if (this.bound) {
      try {
        ffxbridge.unbindSubSurface(this.surfaceId);
      } catch (e) {
        logger.error(`unbindSubSurface failed: ${(e as Error).message}`);
      }
      this.bound = false;
    }
  }

  private onSubTouch(event: TouchEvent): void {
    try {
      // GDK 枚举: DOWN=0, MOVE=1, UP=2, CANCEL=3
      let phase: number = -1;
      switch (event.type) {
        case TouchType.Down: phase = 0; break;
        case TouchType.Move: phase = 1; break;
        case TouchType.Up: phase = 2; break;
        case TouchType.Cancel: phase = 3; break;
        default: return;
      }
      let touch: TouchObject | undefined = undefined;
      if (event.touches && event.touches.length > 0) {
        touch = event.touches[0];
      } else if (event.changedTouches && event.changedTouches.length > 0) {
        touch = event.changedTouches[0];
      }
      if (!touch) {
        return;
      }
      const x = Math.round(vp2px(touch.x));
      const y = Math.round(vp2px(touch.y));
      if (phase === 0) {
        logger.info(`sub touch down ${x},${y} screen=${touch.screenX},${touch.screenY}`);
      }
      ffxbridge.injectSubTouch(this.surfaceId, phase, x, y);
    } catch (e) {
      logger.error(`injectSubTouch failed: ${(e as Error).message}`);
    }
  }

  /* 子 XComponent 没有 native 鼠标回调（未绑定 libraryname），鼠标右键
   * 菜单、中键、侧键与 hover 运动经 ArkTS onMouse 转发给 GDK。 */
  private onSubMouse(event: MouseEvent): void {
    try {
      let action: number = -1;
      switch (event.action) {
        case MouseAction.Press: action = 0; break;
        case MouseAction.Release: action = 1; break;
        case MouseAction.Move: action = 2; break;
        case MouseAction.Hover: action = 3; break;
        default: return;
      }
      let button: number = 5;
      switch (event.button) {
        case MouseButton.Left: button = 0; break;
        case MouseButton.Right: button = 1; break;
        case MouseButton.Middle: button = 2; break;
        case MouseButton.Back: button = 3; break;
        case MouseButton.Forward: button = 4; break;
        default: button = 5; break;
      }
      const x = vp2px(event.x);
      const y = vp2px(event.y);
      if (action === 0 && button === 1) {
        logger.info(`sub mouse right press ${Math.round(x)},${Math.round(y)}`);
      }
      ffxbridge.injectSubMouse(this.surfaceId, action, button, x, y, 0);
    } catch (e) {
      logger.error(`injectSubMouse failed: ${(e as Error).message}`);
    }
  }

  private onSubAxis(event: AxisEvent): void {
    try {
      if (event.action !== AxisAction.UPDATE) {
        return;
      }
      const v = event.getVerticalAxisValue();
      const h = event.getHorizontalAxisValue();
      if (v === 0 && h === 0) {
        return;
      }
      ffxbridge.sendScroll(this.surfaceId, vp2px(event.x), vp2px(event.y), v, h);
    } catch (e) {
      logger.error(`sendScroll failed: ${(e as Error).message}`);
    }
  }

  private onSubLoad(): void {
    try {
      this.surfaceId = this.controller.getXComponentSurfaceId();
      logger.info(`sub XComponent loaded surfaceId=${this.surfaceId}`);
      if (!this.claimed) {
        this.claimed = true;
        WindowUtil.claimWindow(this.surfaceId);
      }
      this.tryBind();
    } catch (e) {
      logger.error(`sub load failed: ${(e as Error).message}`);
    }
  }

  /* 窗口 resize 会改变 XComponent 尺寸。surface 尺寸变化必须同步给 GDK
   * （buffer 几何 + 窗口钳制），否则 buffer 与 surface 不一致，画面被裁切、
   * 触摸坐标整体偏移。相同尺寸的重复回调直接跳过。
   * 真机 OSK 为覆盖式，不改变 XComponent 布局，因此不会走到这里。 */
  private resizeIfNeeded(): void {
    if (!this.bound || this.areaW <= 0 || this.areaH <= 0) {
      return;
    }
    try {
      const w = Math.round(vp2px(this.areaW));
      const h = Math.round(vp2px(this.areaH));
      if (w === this.lastPxW && h === this.lastPxH) {
        return;
      }
      this.lastPxW = w;
      this.lastPxH = h;
      ffxbridge.resizeSubSurface(this.surfaceId, w, h);
      logger.info(`resizeSubSurface sent ${w}x${h} px`);
    } catch (e) {
      logger.error(`resizeSubSurface failed: ${(e as Error).message}`);
    }
  }

  /* 等 surfaceId 和 XComponent 实际尺寸都就绪后绑定一次。尺寸必须用组件
   * 实际 px 尺寸：GDK 的 buffer/window 与 surface 1:1，触摸坐标才能直接
   * 映射；固定 vp2px(1280) 会在密度 ≠1 时得到 1600x1000，而窗口内容只有
   * 1280x800，导致画面缩放和输入错位。 */
  private tryBind(): void {
    if (this.bound || this.surfaceId.length === 0 ||
        this.areaW <= 0 || this.areaH <= 0) {
      return;
    }
    try {
      const w: number = Math.round(vp2px(this.areaW));
      const h: number = Math.round(vp2px(this.areaH));
      ffxbridge.bindSubSurface(this.surfaceId, w, h);
      this.bound = true;
      this.lastPxW = w;
      this.lastPxH = h;
      logger.info(`bindSubSurface sent ${w}x${h} px`);
    } catch (e) {
      logger.error(`bindSubSurface failed: ${(e as Error).message}`);
    }
  }
}
