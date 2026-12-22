import window from '@ohos.window';
import display from '@ohos.display';
import Logger from './Logger';
import emitter from '@ohos.events.emitter';

interface WinPos {
  x: number;
  y: number;
}

interface WinRect {
  x: number;
  y: number;
  w: number;
  h: number;
}

class WindowUtil {
  private logger: Logger = new Logger('WindowUtil');
  private stage: window.WindowStage | null = null;
  private seq = 0;
  /* surfaceId → 子窗口。SubWindow 在 onLoad 里按创建顺序认领
   * （先到先得队列），Gecko 关闭 toplevel 时按 surfaceId 销毁。 */
  private pending: window.Window[] = [];
  private surfaceWindows: Map<string, window.Window> =
    new Map<string, window.Window>();
  private fullscreenRects: Map<string, WinRect> = new Map<string, WinRect>();
  private minimizedIds: Set<string> = new Set<string>();
  private stageActive: boolean = true;
  private suppressRestoreUntil: number = 0;
  private mainFullscreenRect: WinRect | null = null;
  private mainMaximizeRect: WinRect | null = null;
  private mainMinimizeRect: WinRect | null = null;
  private static readonly FULLSCREEN_EVENT_ID: number = 1002;
  private static readonly TOGGLEMAX_EVENT_ID: number = 1004;

  setStage(stage: window.WindowStage): void {
    this.stage = stage;
    this.logger.info('window stage ready');
    stage.on('windowStageEvent', (state: window.WindowStageEventType) => {
      if (state === window.WindowStageEventType.INACTIVE ||
          state === window.WindowStageEventType.HIDDEN) {
        this.stageActive = false;
      } else if (state === window.WindowStageEventType.SHOWN ||
                 state === window.WindowStageEventType.ACTIVE) {
        const wasInactive = !this.stageActive;
        this.stageActive = true;
        if (wasInactive && Date.now() >= this.suppressRestoreUntil) {
          this.restoreMinimizedWindows();
        }
      }
    });
  }

  minimizeWindow(id: string): void {
    if (id === 'main') {
      /* F9 对主窗口是 toggle：已最小化（mainMinimizeRect 非空）→
       * 几何恢复，否则最小化。dock 不会重新激活应用（无 HIDDEN 事件）。 */
      if (this.mainMinimizeRect !== null) {
        this.restoreMainWindowGeometry();
        return;
      }
      this.minimizeMainWindow();
      return;
    }
    const win = this.surfaceWindows.get(id);
    if (!win) {
      this.logger.error('minimizeWindow: unknown surface');
      return;
    }
    this.suppressRestoreUntil = Date.now() + 1500;
    win.minimize().then(() => {
      this.minimizedIds.add(id);
      this.logger.info(`subwindow minimized: ${id}`);
    }).catch((e: Error) => {
      this.logger.error(`minimize failed: ${e.message}`);
    });
  }

  private minimizeMainWindow(): void {
    const stage = this.stage;
    if (!stage) {
      return;
    }
    try {
      const win = stage.getMainWindowSync();
      this.suppressRestoreUntil = Date.now() + 1500;
      if (this.mainMinimizeRect === null) {
        const r = win.getWindowProperties().windowRect;
        this.mainMinimizeRect = { x: r.left, y: r.top, w: r.width, h: r.height };
      }
      win.minimize().then(() => {
          /* 与子窗口一致：登记到 minimizedIds，dock/应用重新激活时
           * showWindow 还原（否则 F9 最小化主窗口后无任何恢复路径）。 */
          this.minimizedIds.add('main');
          this.logger.info('main window minimized');
        }).catch((e: Error) => {
          this.logger.error(`main minimize failed: ${e.message}`);
        });
    } catch (e) {
      this.logger.error(`main minimize failed: ${(e as Error).message}`);
    }
  }

  private restoreMainWindowGeometry(): void {
    const stage = this.stage;
    const r = this.mainMinimizeRect;
    this.mainMinimizeRect = null;
    if (!stage || !r) {
      return;
    }
    try {
      const win = stage.getMainWindowSync();
      win.show().then(() => {
          /* 主窗口 hide 后 show() 单独无效（z 仍 -1）：move+resize
           * 强制重新挂载（与 maximize restore 相同的几何兜底）。 */
          win.moveWindowTo(r.x, r.y);
          win.resize(r.w, r.h).catch(() => {});
        }).catch((e: Error) => {
          this.logger.error(`main geometry restore failed: ${e.message}`);
        });
    } catch (e) {
      this.logger.error(`main geometry restore failed: ${(e as Error).message}`);
    }
  }

  restoreMinimizedWindows(): void {
    if (this.minimizedIds.size === 0) {
      return;
    }
    this.minimizedIds.forEach((id: string) => {
      if (id === 'main') {
        /* 主窗口：getMainWindowSync().show()（不在 surfaceWindows 中）。 */
        try {
          const stage = this.stage;
          if (!stage) {
            this.minimizedIds.delete(id);
            return;
          }
          const win = stage.getMainWindowSync();
          /* 主窗口 hide 后 show() 无效（z 仍 -1，应用认为自己仍在前台）：
           * 用与 maximize restore 相同的几何兜底——move+resize 强制重新挂载。 */
          this.restoreMainWindowGeometry();
          this.minimizedIds.delete(id);
          this.logger.info('main window restored');
        } catch (e) {
          this.logger.error(`main restore failed: ${(e as Error).message}`);
        }
        return;
      }
      const win = this.surfaceWindows.get(id);
      if (!win) {
        this.minimizedIds.delete(id);
        return;
      }
      win.showWindow().then(() => {
        this.minimizedIds.delete(id);
        this.logger.info(`subwindow restored: ${id}`);
      }).catch((e: Error) => {
        /* 旧 SDK 回退 show() */
        win.show().then(() => {
          this.minimizedIds.delete(id);
          this.logger.info(`subwindow restored via show: ${id}`);
        }).catch((e2: Error) => {
          this.logger.error(`restore failed: ${e2.message}`);
        });
      });
    });
  }

  toggleWindowMaximize(id: string): void {
    if (id === 'main') {
      this.toggleMainMaximize();
      return;
    }
    if (!this.surfaceWindows.has(id)) {
      this.logger.error('toggleWindowMaximize: unknown surface');
      return;
    }
    const ev: emitter.InnerEvent = { eventId: WindowUtil.TOGGLEMAX_EVENT_ID };
    const data: emitter.EventData = { data: { id: id } };
    emitter.emit(ev, data);
  }

  private toggleMainMaximize(): void {
    const stage = this.stage;
    if (!stage) {
      return;
    }
    try {
      const win = stage.getMainWindowSync();
      const s = this.getScreenSize();
      const rectOf = (): WinRect => {
        const r = win.getWindowProperties().windowRect;
        return { x: r.left, y: r.top, w: r.width, h: r.height };
      };
      /* 最大化：贴 (0,0)、宽=屏宽、高<屏高（dock 工作区）；全屏高=屏高。 */
      const r = rectOf();
      const isMax = r.x <= 0 && r.y <= 0 && r.w >= s.x;
      const apply = (x: number, y: number, w: number, h: number): void => {
        win.moveWindowTo(x, y);
        win.resize(w, h).catch((e: Error) => {
          this.logger.error(`main geometry resize failed: ${e.message}`);
        });
      };
      if (isMax) {
        const saved = this.mainMaximizeRect;
        win.restore().catch((e: Error) => {
          this.logger.error(`main restore failed: ${e.message}`);
        });
        /* Window.maximize/restore 在本设备返回成功但 WM 不改几何
         * （resolve 后 rect 不变），几何兜底保证快捷键可用。 */
        setTimeout(() => {
          const r2 = rectOf();
          if (r2.w >= s.x && saved) {
            this.logger.info('main restore fallback to saved rect');
            apply(saved.x, saved.y, saved.w, saved.h);
          }
        }, 250);
      } else {
        this.mainMaximizeRect = r;
        /* 纯几何最大化：move+resize 到屏幕尺寸，WM 会钳制到工作区
         * （底部 dock 除外），避免调用 maximize() 的 immersive 状态。 */
        apply(0, 0, s.x, s.y);
      }
    } catch (e) {
      this.logger.error(`toggleMainMaximize failed: ${(e as Error).message}`);
    }
  }

  setWindowFullscreen(id: string, full: boolean): void {
    if (id === 'main') {
      this.setMainWindowFullscreen(full);
      return;
    }
    const win = this.surfaceWindows.get(id);
    if (!win) {
      this.logger.error('setWindowFullscreen: unknown surface');
      return;
    }
    try {
      if (full) {
        const r = this.getWindowRect(id);
        if (r) {
          this.fullscreenRects.set(id, r);
        }
        const s = this.getScreenSize();
        win.moveWindowTo(0, 0);
        win.resize(s.x, s.y).then(() => {
          this.logger.info(`sub fullscreen ${s.x}x${s.y}`);
        }).catch((e: Error) => {
          this.logger.error(`sub fullscreen resize failed: ${e.message}`);
        });
      } else {
        const r = this.fullscreenRects.get(id);
        this.fullscreenRects.delete(id);
        const x = r ? r.x : 160;
        const y = r ? r.y : 100;
        const w = r ? r.w : 1280;
        const h = r ? r.h : 800;
        win.moveWindowTo(x, y);
        win.resize(w, h).then(() => {
          this.logger.info(`sub unfullscreen ${w}x${h}`);
        }).catch((e: Error) => {
          this.logger.error(`sub unfullscreen resize failed: ${e.message}`);
        });
      }
      const ev: emitter.InnerEvent = { eventId: WindowUtil.FULLSCREEN_EVENT_ID };
      const data: emitter.EventData = { data: { id: id, full: full ? 1 : 0 } };
      emitter.emit(ev, data);
    } catch (e) {
      this.logger.error(`setWindowFullscreen failed: ${(e as Error).message}`);
    }
  }

  private setMainWindowFullscreen(full: boolean): void {
    const stage = this.stage;
    if (!stage) {
      return;
    }
    try {
      const win = stage.getMainWindowSync();
      if (full && this.mainFullscreenRect === null) {
        const r = win.getWindowProperties().windowRect;
        this.mainFullscreenRect = { x: r.left, y: r.top, w: r.width, h: r.height };
      }
      const applyMainGeometry = () => {
        try {
          if (full) {
            /* maximize() 已切到 FULLSCREEN 并铺满屏幕；FULLSCREEN 状态下
             * WMS 拒绝 resize（This window state is abnormal），无需再调。 */
            return;
          }
          if (this.mainFullscreenRect !== null) {
            const r = this.mainFullscreenRect;
            this.mainFullscreenRect = null;
            win.moveWindowTo(r.x, r.y);
            win.resize(r.w, r.h).catch((e: Error) => {
              this.logger.error(`main unfullscreen resize failed: ${e.message}`);
            });
          }
        } catch (e) {
          this.logger.error(`main geometry failed: ${(e as Error).message}`);
        }
      };
      /* 隐藏/恢复系统窗口装饰（标题栏 + 最小化/最大化/关闭按钮）与系统栏。
       * 在 layoutFullScreen 完成后再调用一次：部分设备 WMS 在布局切换完成
       * 时会把 decor 重置为可见，必须在其后重新隐藏。 */
      const applyButtons = (phase: string) => {
        try {
          win.setWindowTitleButtonVisible(!full, !full, !full);
          this.logger.info(`titleButtons(${!full}) ${phase}`);
        } catch (e) {
          this.logger.info(`titleButtons(${!full}) ${phase} skipped: ${(e as Error).message}`);
        }
      };
      const applyDecor = (phase: string) => {
        try {
          win.setWindowDecorVisible(!full);
          let readback = 'n/a';
          try {
            readback = `${win.getWindowDecorVisible()}`;
          } catch (e) {
            readback = `err:${(e as Error).message}`;
          }
          this.logger.info(`decor(${!full}) ${phase} readback=${readback}`);
        } catch (e) {
          this.logger.info(`decor(${!full}) ${phase} skipped: ${(e as Error).message}`);
        }
        try {
          const bars: Array<'status' | 'navigation'> =
            full ? [] : ['status', 'navigation'];
          win.setWindowSystemBarEnable(bars).catch((e: Error) => {
            this.logger.info(`systemBar(${full}) ${phase} skipped: ${e.message}`);
          });
        } catch (e) {
          this.logger.info(`systemBar(${full}) ${phase} failed: ${(e as Error).message}`);
        }
        applyButtons(phase);
      };
      applyDecor('pre');
      /* PC 多窗口且非兼容沉浸模式下 JsWindow::OnSetWindowLayoutFullScreen
       * 会把 setWindowLayoutFullScreen 短路为 SetIgnoreSafeArea（只改安全区），
       * 窗口模式仍是 FLOATING，property IsLayoutFullScreen 不变，sceneboard
       * 收不到 layoutFullScreenChange，系统装饰与 Dock 都不会隐藏。
       * 改用 maximize()（默认 ENTER_IMMERSIVE）：WMS 置 IsLayoutFullScreen、
       * 通知 sceneboard layoutFullScreenChange(true) 并切到 FULLSCREEN，
       * 隐藏系统装饰与 Dock；退出用 recover() 回到 FLOATING 并恢复 Dock。 */
      const applyLayout = () => {
        win.setWindowLayoutFullScreen(full).then(() => {
          applyMainGeometry();
          applyDecor('post');
        }).catch((e: Error) => {
          this.logger.error(`layoutFullScreen(${full}) failed: ${e.message}`);
          applyMainGeometry();
          applyDecor('post');
        });
      };
      const modeOp: Promise<void> = full ? win.maximize() : win.recover();
      modeOp.then(() => {
        this.logger.info(`main fullscreen mode(${full}) ok`);
        applyLayout();
      }).catch((e: Error) => {
        this.logger.error(`main fullscreen mode(${full}) failed: ${e.message}`);
        applyLayout();
      });
    } catch (e) {
      this.logger.error(`main fullscreen failed: ${(e as Error).message}`);
    }
  }

  setMainWindowTitle(title: string): void {
    const stage = this.stage;
    if (!stage || title.length === 0) {
      return;
    }
    try {
      stage.getMainWindowSync().setWindowTitle(title).then(() => {
        this.logger.info(`main title: ${title}`);
      }).catch((e: Error) => {
        this.logger.info(`setWindowTitle skipped: ${e.message}`);
      });
    } catch (e) {
      this.logger.info(`setWindowTitle failed: ${(e as Error).message}`);
    }
  }

  createWindow(): void {
    const stage = this.stage;
    if (!stage) {
      this.logger.error('createWindow: no window stage');
      return;
    }
    const name = `ffx-sub-${++this.seq}`;
    this.logger.info(`createWindow: ${name}`);
    const n = this.seq;
    stage.createSubWindow(name).then((win: window.Window) => {
      this.logger.info(`subwindow created: ${name}`);
      this.pending.push(win);
      win.resize(1280, 800).then(() => {
        /* 桌面式摆放：级联偏移，避免每个子窗口都盖在 (0,0) 把主窗口
         * 遮成一条；系统装饰（标题栏/关闭按钮）可用时一并打开。 */
        const cascade = (n - 1) % 5;
        try {
          win.setWindowDecorVisible(true);
        } catch (e) {
          // 子窗口不支持系统装饰，属预期；Gecko 自己的标签栏即窗口顶部。
          this.logger.info(`setWindowDecorVisible skipped: ${(e as Error).message}`);
        }
        win.setRaiseByClickEnabled(true).catch((e: Error) => {
          this.logger.info(`setRaiseByClickEnabled skipped: ${e.message}`);
        });
        win.moveWindowTo(160 + cascade * 40, 100 + cascade * 40).then(() => {
          this.logger.info(`subwindow moved: ${name}`);
        }).catch((e: Error) => {
          this.logger.error(`moveWindowTo failed: ${e.message}`);
        });
        win.setUIContent('pages/SubWindow').then(() => {
          this.logger.info(`subwindow content loaded: ${name}`);
          win.show().then(() => {
            this.logger.info(`subwindow shown: ${name}`);
            /* 新窗口置于应用内最上层；桌面语义与 Windows 一致。 */
            win.raiseToAppTop().then(() => {
              this.logger.info(`subwindow raised: ${name}`);
            }).catch((e: Error) => {
              this.logger.info(`raiseToAppTop skipped: ${e.message}`);
            });
            try {
              const props = win.getWindowProperties();
              this.logger.info(`subwin rect=${JSON.stringify(props.windowRect)} drawable=${JSON.stringify(props.drawableRect)}`);
            } catch (e) {
              this.logger.error(`getWindowProperties failed: ${(e as Error).message}`);
            }
          }).catch((e: Error) => {
            this.logger.error(`show failed: ${e.message}`);
          });
        }).catch((e: Error) => {
          this.logger.error(`setUIContent failed: ${e.message}`);
        });
      }).catch((e: Error) => {
        this.logger.error(`resize failed: ${e.message}`);
      });
    }).catch((e: Error) => {
      this.logger.error(`createSubWindow failed: ${e.message}`);
    });
  }

  /* SubWindow.onLoad 调用：把自己的 surfaceId 关联到最近创建、尚未认领
   * 的窗口。创建与页面加载是按序的（create → setUIContent → onLoad）。 */
  claimWindow(surfaceId: string): void {
    if (surfaceId.length === 0 || this.surfaceWindows.has(surfaceId)) {
      return;
    }
    const win = this.pending.shift();
    if (!win) {
      this.logger.error(`claimWindow: no pending window for ${surfaceId}`);
      return;
    }
    this.surfaceWindows.set(surfaceId, win);
    this.logger.info(`surface claimed: ${surfaceId} (pending=${this.pending.length})`);
  }

  /* 标题栏拖拽：读取当前窗口位置 (px)。 */
  getWindowPosition(surfaceId: string): WinPos | null {
    const win = this.surfaceWindows.get(surfaceId);
    if (!win) {
      return null;
    }
    try {
      const r = win.getWindowProperties().windowRect;
      return { x: r.left, y: r.top };
    } catch (e) {
      this.logger.error(`getWindowPosition failed: ${(e as Error).message}`);
      return null;
    }
  }

  /* 标题栏最大化/还原：读取完整窗口矩形 (px)。 */
  getWindowRect(surfaceId: string): WinRect | null {
    const win = this.surfaceWindows.get(surfaceId);
    if (!win) {
      return null;
    }
    try {
      const r = win.getWindowProperties().windowRect;
      return { x: r.left, y: r.top, w: r.width, h: r.height };
    } catch (e) {
      this.logger.error(`getWindowRect failed: ${(e as Error).message}`);
      return null;
    }
  }

  resizeWindow(surfaceId: string, w: number, h: number): void {
    const win = this.surfaceWindows.get(surfaceId);
    if (!win) {
      return;
    }
    win.resize(Math.round(w), Math.round(h)).catch((e: Error) => {
      this.logger.error(`resizeWindow failed: ${e.message}`);
    });
  }

  /* 标题栏最大化/还原：先移动再改尺寸。 */
  setWindowRect(surfaceId: string, x: number, y: number,
                w: number, h: number): void {
    const win = this.surfaceWindows.get(surfaceId);
    if (!win) {
      return;
    }
    win.moveWindowTo(Math.round(x), Math.round(y)).then(() => {
      win.resize(Math.round(w), Math.round(h)).catch((e: Error) => {
        this.logger.error(`resize failed: ${e.message}`);
      });
    }).catch((e: Error) => {
      this.logger.error(`moveWindowTo failed: ${e.message}`);
    });
  }

  /* 屏幕尺寸 (px)，用于最大化；失败时回退本机分辨率。 */
  getScreenSize(): WinPos {
    try {
      const d = display.getDefaultDisplaySync();
      return { x: d.width, y: d.height };
    } catch (e) {
      this.logger.error(`getScreenSize failed: ${(e as Error).message}`);
      return { x: 1920, y: 1080 };
    }
  }

  /* 标题栏拖拽：移动到目标位置 (px)。 */
  moveWindow(surfaceId: string, x: number, y: number): void {
    const win = this.surfaceWindows.get(surfaceId);
    if (!win) {
      return;
    }
    win.moveWindowTo(Math.round(x), Math.round(y)).catch((e: Error) => {
      this.logger.error(`moveWindow failed: ${e.message}`);
    });
  }

  releaseSurface(surfaceId: string): void {
    if (this.surfaceWindows.delete(surfaceId)) {
      this.logger.info(`surface released: ${surfaceId}`);
    }
  }

  /* Gecko 关闭次窗口（最后一个标签页关闭 / window.close）→ 销毁对应
   * OHOS 子窗口，避免留下冻结画面。 */
  closeSubWindow(surfaceId: string): void {
    const win = this.surfaceWindows.get(surfaceId);
    this.logger.info(`closeSubWindow: ${surfaceId} found=${win ? 'yes' : 'no'}`);
    if (!win) {
      return;
    }
    this.surfaceWindows.delete(surfaceId);
    win.destroy().then(() => {
      this.logger.info(`subwindow destroyed: ${surfaceId}`);
    }).catch((e: Error) => {
      this.logger.error(`destroy failed: ${e.message}`);
    });
  }
}

export default new WindowUtil();
