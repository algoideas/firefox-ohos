/**
 * Firefox browser main page — native chrome replica.
 *
 * Firefox 的完整界面(标题栏/标签栏/导航栏/地址栏)由 Gecko 自绘 chrome
 * 在 XComponent 内渲染, 与桌面原生 Firefox 完全一致。ArkTS 层只承载
 * 全屏 XComponent, 不再自绘任何工具栏/标题栏/状态栏。
 *
 * 输入链路:
 *   - 触摸: XComponent DispatchTouchEvent → inject_touch (命中测试路由)
 *   - 鼠标: XComponent DispatchMouseEvent → inject_mouse (含滚轮需 ArkTS 转发)
 *   - 键盘: XComponent onKeyEvent → sendKey → inject_key
 */
import * as ffxbridge from 'libffxbridge.so';
import Logger from '../utils/Logger';
import FilePickerUtil from '../utils/FilePickerUtil';
import window from '@ohos.window';
import common from '@ohos.app.ability.common';
import { BusinessError } from '@kit.BasicServicesKit';

@Entry
@Component
struct Index {
  private logger: Logger = new Logger('index');
  private xComponentId: string = '';

  @State loaded: boolean = false;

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
    // 启动页由 Gecko chrome 的 about:home 负责, 与原生 Firefox 启动行为一致。
    try {
      // 启动页: 百度首页 (音视频已修复并真机验证: H.264 走 FFmpeg 8.0.1,
      ffxbridge.setStartupUrl('https://www.baidu.com/');
    } catch (e) {
      this.logger.error(`setStartupUrl failed: ${(e as Error).message}`);
    }
    // picker 请求前; 发射器安装于 libxul dlsym 批处理点, 两侧时序解耦。
    try {
      FilePickerUtil.register();
    } catch (e) {
      this.logger.error(`filepicker register failed: ${(e as Error).message}`);
    }
    // 软键盘 (native IME) 通道: attach 移到 onWindowStageCreate ——
    // aboutToAppear 时机 windowStage 未就绪, getLastWindow 异步回调失败
    // (上轮日志 "getLastWindow failed:"), attach 从未发生。
    // onWindowStageCreate 用同步 getMainWindowSync (API 11+) 取 windowId,
    // 通过 AppStorage 传给 Index 页触发 attach。
  }

  // 系统返回键 (组件方法, @Component 级): 交给 Gecko 处理 (先关键盘,
  // 否则 Alt+Left 返回导航), 不退应用。
  onBackPress(): boolean {
    try {
      ffxbridge.handleBack();
      return true;
    } catch (e) {
      this.logger.error(`handleBack failed: ${(e as Error).message}`);
      return false;
    }
  }

  // 软键盘开关已移除: 软键盘由 Gecko/系统输入焦点自动弹出, 无需手动切换。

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
    // 获焦组件。XComponent SURFACE 原生消费触摸, focusOnTouch 实际不生效,
    // 需显式 requestFocus (延迟到布局完成后)。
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
  // KeyCode 与 @ohos.multimodalInput.keyCode 一致; action 0=down 1=up。
  private handleKeyEvent(event: KeyEvent): boolean {
    try {
      this.logger.info(`key evt: code=${event.keyCode} type=${event.type}`);
      const isDown = event.type === KeyType.Down;
      // 先更新修饰键跟踪 (Down/Up 都要处理, 避免状态卡死)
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
      // 不拦截: 保留系统默认处理(返回键退出等由 Ability 处理)
      return false;
    } catch (e) {
      this.logger.error(`sendKey: ${(e as Error).message}`);
      return false;
    }
  }

  // ---- 鼠标滚轮转发: onAxisEvent → sendScroll ----
  private handleAxisEvent(event: AxisEvent): void {
    try {
      // 鼠标滚轮会被引擎拆成 fake BEGIN(0) + UPDATE(value) + BEGIN(value)，
      // 只取 UPDATE 避免同一格滚轮注入两次。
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
    Stack() {
      XComponent({
        id: 'ffx-render-surface',
        type: XComponentType.SURFACE,
        libraryname: 'ffxbridge'
      })
        .width('100%')
        .height('100%')
        // focusControl.requestFocus 按 ArkUI 组件 id (通用属性 .id()) 查找,
        // 与构造参数里的 surface id 是两回事 —— 两个都要有。
        .id('ffx-render-surface')
        // XComponent 必须可聚焦并持有焦点, onKeyEvent 才会触发。
        .focusable(true)
        .focusOnTouch(true)
        .onLoad(() => this.onXComponentLoad())
        .onDestroy(() => this.onXComponentDestroy())
        .onKeyEvent((event: KeyEvent) => this.handleKeyEvent(event))
        .onAxisEvent((event: AxisEvent) => this.handleAxisEvent(event))
        // 不重建, 原生 onSurfaceChanged 不触发 —— GDK 一直用旧几何, 表现为
        // “还原不生效”(仍按最大化尺寸渲染) 和 popup 锚点/命中坐标错位。
        // 布局尺寸变化时主动把新尺寸转给 GDK 的 notify_resize。
        .onAreaChange((_old: Area, now: Area) => {
          // Area.width/height 是 vp, GDK 需要物理 px。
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
    // 的空窗显示本背景,黑色会闪黑屏。
    .backgroundColor('#F0F0F0')
  }
}
