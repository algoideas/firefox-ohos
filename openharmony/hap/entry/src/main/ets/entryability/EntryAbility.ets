import UIAbility from '@ohos.app.ability.UIAbility';
import Want from '@ohos.app.ability.Want';
import AbilityConstant from '@ohos.app.ability.AbilityConstant';
import window from '@ohos.window';
import resourceManager from '@ohos.resourceManager';
import fs from '@ohos.file.fs';
import bundleManager from '@ohos.bundle.bundleManager';
import hilog from '@ohos.hilog';
import Logger from '../utils/Logger';
import FilePickerUtil from '../utils/FilePickerUtil';
import WindowUtil from '../utils/WindowUtil';
import * as ffxbridge from 'libffxbridge.so';
import emitter from '@ohos.events.emitter';

const DOMAIN = 0xC0DE;
const TAG = 'EntryAbility';

// rawfile 下 firefox-distro 的根路径(相对 rawfile 目录)
const RAWFILE_DISTRO_ROOT = 'firefox-distro';
const QUIT_EVENT_ID: number = 1005;

export default class EntryAbility extends UIAbility {
  private logger: Logger = new Logger('EntryAbility');
  private copyCount: number = 0;

  onCreate(want: Want, launchParam: AbilityConstant.LaunchParam): void {
    this.logger.info('onCreate: Firefox browser starting');
    // BUG-158-61: Downloads 面板 "打开" → viewData 需要 UIAbilityContext。
    try {
      FilePickerUtil.setContext(this.context);
    } catch (e) {
      this.logger.error(`setContext failed: ${(e as Error).message}`);
    }
    this.stageFirefoxDistro();
  }

  // 将 rawfile/firefox-distro 递归解压到沙箱 cacheDir/firefox-distro。
  // rawfile 在 HAP 内只读,Gecko 需可读写的 GRE 目录,故先落到沙箱。
  // 参考项目 VNC 的模式:getRawFd + copyFileSync,这里用 getRawFileListSync
  // 递归遍历目录 + getRawFileContentSync 逐文件写入沙箱。
  private stageFirefoxDistro(): void {
    try {
      const ctx = this.context;
      if (!ctx) {
        hilog.error(DOMAIN, TAG, 'context is null, cannot stage distro');
        return;
      }
      const cacheDir = ctx.cacheDir;
      const dest = `${cacheDir}/firefox-distro`;
      const rm = ctx.resourceManager;

      hilog.info(DOMAIN, TAG, 'staging firefox-distro to %{public}s', dest);

      // 0. 性能：distro 内容随 HAP 版本更新；版本一致时跳过 103MB/22 文件
      //    的重复拷贝（实测每次启动 ~300ms）。
      let stamp = '';
      try {
        const info = bundleManager.getBundleInfoForSelfSync(
          bundleManager.BundleFlag.GET_BUNDLE_INFO_DEFAULT);
        let rawLen = 0;
        try {
          const fd = rm.getRawFdSync(`${RAWFILE_DISTRO_ROOT}/omni.ja`);
          rawLen = fd.length;
          rm.closeRawFdSync(`${RAWFILE_DISTRO_ROOT}/omni.ja`);
        } catch (e) {
          hilog.warn(DOMAIN, TAG, 'raw omni.ja size failed: %{public}s', `${e}`);
        }
        // browser/omni.ja 是 chrome UI 资源（browser.xhtml 等），与根 omni.ja
        // 独立构建；只统计根 omni.ja 会在 chrome 变化时误判为未更新。
        let browserRawLen = 0;
        try {
          const fd2 = rm.getRawFdSync(`${RAWFILE_DISTRO_ROOT}/browser/omni.ja`);
          browserRawLen = fd2.length;
          rm.closeRawFdSync(`${RAWFILE_DISTRO_ROOT}/browser/omni.ja`);
        } catch (e) {
          hilog.warn(DOMAIN, TAG, 'raw browser/omni.ja size failed: %{public}s', `${e}`);
        }
        /* 版本 + 关键资源长度：开发构建版本号不变但 omni.ja 变化时也能
         * 触发重新拷贝，避免运行过期 chrome。 */
        stamp = `${info.versionCode}.${info.versionName}.${rawLen}.${browserRawLen}`;
      } catch (e) {
        hilog.warn(DOMAIN, TAG, 'bundle info failed: %{public}s', `${e}`);
      }
      const stampPath = `${dest}/.ffx-distro-stamp`;
      if (stamp.length > 0 && fs.accessSync(stampPath) &&
          fs.accessSync(`${dest}/omni.ja`)) {
        try {
          if (fs.readTextSync(stampPath) === stamp) {
            hilog.info(DOMAIN, TAG,
                       'distro unchanged (%{public}s), skip staging', stamp);
            ffxbridge.setGrePath(dest);
            return;
          }
        } catch (e) {
          hilog.warn(DOMAIN, TAG, 'read stamp failed: %{public}s', `${e}`);
        }
      }

      // 1. 确保沙箱目标根目录存在
      this.ensureDir(dest);

      // 2. 递归遍历 rawfile/firefox-distro 并逐文件拷贝
      this.copyCount = 0;
      this.copyRawfileTree(rm, RAWFILE_DISTRO_ROOT, dest);

      hilog.info(DOMAIN, TAG, 'staging done: copied=%{public}d', this.copyCount);

      // 写入版本标记，下次启动内容未变时跳过复制。
      if (stamp.length > 0) {
        try {
          const st = fs.createStreamSync(stampPath, 'w');
          st.writeSync(stamp);
          st.closeSync();
        } catch (e) {
          hilog.warn(DOMAIN, TAG, 'write stamp failed: %{public}s', `${e}`);
        }
      }

      // 3. 通知 native 侧 GRE 路径(沙箱 cacheDir/firefox-distro)
      try {
        ffxbridge.setGrePath(dest);
        hilog.info(DOMAIN, TAG, 'setGrePath(%{public}s) done', dest);
      } catch (e) {
        hilog.error(DOMAIN, TAG, 'setGrePath failed: %{public}s', `${e}`);
      }
    } catch (e) {
      hilog.error(DOMAIN, TAG, 'stageFirefoxDistro exception: %{public}s', `${e}`);
    }
  }

  // 递归拷贝 rawfile 子树到沙箱。
  // rm: resourceManager; rawRel: rawfile 内相对路径(如 'firefox-distro' 或
  // 'firefox-distro/browser'); sandboxDir: 沙箱内对应目录绝对路径。
  private copyRawfileTree(rm: resourceManager.ResourceManager,
                          rawRel: string,
                          sandboxDir: string): void {
    let entries: string[] = [];
    try {
      entries = rm.getRawFileListSync(rawRel);
    } catch (e) {
      hilog.error(DOMAIN, TAG, 'getRawFileListSync(%{public}s) failed: %{public}s',
                  rawRel, `${e}`);
      return;
    }

    for (const name of entries) {
      const rawChildRel = `${rawRel}/${name}`;
      const sandboxChild = `${sandboxDir}/${name}`;

      // 判断是子目录还是文件:getRawFileContentSync 对目录会抛 9001005,
      // 对文件返回内容。先尝试读取,成功则为文件,失败则为目录。
      let isDir = false;
      try {
        const content: Uint8Array = rm.getRawFileContentSync(rawChildRel);
        // 是文件:写入沙箱
        this.writeBytesToFile(sandboxChild, content);
        this.copyCount++;
      } catch (e) {
        // 是子目录(getRawFileContentSync 对目录条目会失败)
        isDir = true;
      }

      if (isDir) {
        this.ensureDir(sandboxChild);
        this.copyRawfileTree(rm, rawChildRel, sandboxChild);
      }
    }
  }

  // 确保目录存在(递归创建)
  private ensureDir(dirPath: string): void {
    try {
      fs.mkdirSync(dirPath, true);
    } catch (e) {
      // 目录已存在或创建失败,后续操作会报错
      hilog.warn(DOMAIN, TAG, 'mkdir %{public}s: %{public}s', dirPath, `${e}`);
    }
  }

  // 写入二进制到沙箱文件(覆盖)
  private writeBytesToFile(absPath: string, content: Uint8Array): void {
    try {
      const stream = fs.createStreamSync(absPath, 'w');
      // Uint8Array -> ArrayBuffer slice,避免共享 buffer 偏移问题
      const buf = content.buffer.slice(content.byteOffset,
                                       content.byteOffset + content.byteLength);
      stream.writeSync(buf as ArrayBuffer);
      stream.closeSync();
    } catch (e) {
      hilog.error(DOMAIN, TAG, 'write %{public}s failed: %{public}s',
                  absPath, `${e}`);
    }
  }

  onDestroy(): void {
    this.logger.info('onDestroy: Firefox browser stopping');
  }

  onWindowStageCreate(windowStage: window.WindowStage): void {
    /* 阶段 17: Ctrl+Q（bridge → emitter）→ 正常结束 Ability。 */
    const quitEvent: emitter.InnerEvent = { eventId: QUIT_EVENT_ID };
    emitter.on(quitEvent, (data: emitter.EventData) => {
      this.logger.info('quit requested (Ctrl+Q)');
      this.context.terminateSelf().catch((e: Error) => {
        this.logger.error(`terminateSelf failed: ${e.message}`);
      });
    });
    // 多 Surface 阶段 2：后续 native 请求通过它创建子窗口。
    try {
      WindowUtil.setStage(windowStage);
    } catch (e) {
      this.logger.error(`setStage failed: ${(e as Error).message}`);
    }
    this.logger.info('onWindowStageCreate: loading Index page');
    windowStage.loadContent('pages/Index', (err) => {
      if (err.code) {
        this.logger.error(`loadContent failed: ${err.message}`);
        return;
      }
      this.logger.info('loadContent success');

      // 软键盘 (native IME) attach: 必须在 windowStage 就绪后。
      // 旧实现在 Index.aboutToAppear 用 getLastWindow —— 该时机 windowStage
      // 尚未创建, 异步回调报空错误, attach 从未发生 (日志 "getLastWindow
      // failed:")。这里用同步 getMainWindowSync (API 11+) 直接取主窗口 id。
      try {
        const win: window.Window = windowStage.getMainWindowSync();
        const wid: number = win.getWindowProperties().id;
        const ok: boolean = ffxbridge.setImeConfig(wid);
        this.logger.info(`setImeConfig windowId=${wid} ok=${ok}`);
        // 屏幕旋转 / 折叠屏展开折叠 / 自由窗口缩放 → 通知页面重算手机/桌面形态
        win.on('windowSizeChange', (_size: window.Size) => {
          emitter.emit({ eventId: 1007 }, { data: { reason: 'resize' } });
        });
        // BUG-158-33: 点击窗口外 (桌面/他窗) 本窗口失焦时, GTK 侧收不到
        // focus-out 事件, 打开的菜单 (popup) 永远保持映射, "菜单焦点"
        // 一直显示; 且菜单窗口错位到左上角覆盖输入框区域, 点击被菜单
        // 吞掉 → 软键盘不弹。失焦 → bridge → GDK 合成 focus-out 关菜单。
        // (SDK 18 的 Window.on 无 windowFocusChange 重载, 改用
        // windowStageEvent: INACTIVE=失焦仍在屏, HIDDEN=退后台/隐藏,
        // 两种都需关菜单。枚举: SHOWN/ACTIVE/INACTIVE/HIDDEN/RESUMED/PAUSED)
        windowStage.on('windowStageEvent', (event: window.WindowStageEventType) => {
          this.logger.info(`windowStageEvent → ${event}`);
          // BUG-158-33 (症状1): 窗口失焦/隐藏时主动关闭所有 Gecko popup,
          // 否则菜单 (TEMP toplevel) 永远保持映射 — "菜单焦点" 一直显示在
          // 屏幕上, 且其 (0,0) 区域的 hit-test 会吞掉落在该处的点击 (症状2)。
          // 获焦 (ACTIVE) 无需处理: 软键盘由 Gecko 焦点钩子驱动, 失焦后
          // 会话失效由 show 失败自动 re-attach 重试兜底 (BUG-158-33 修复)。
          if (event === window.WindowStageEventType.INACTIVE ||
              event === window.WindowStageEventType.HIDDEN) {
            try {
              ffxbridge.onWindowFocusChanged(false);
            } catch (e) {
              this.logger.error(`onWindowFocusChanged failed: ${`${e}`}`);
            }
          }
        });
      } catch (e) {
        this.logger.error(`setImeConfig failed: ${`${e}`}`);
      }
    });
  }

  onWindowStageDestroy(): void {
    this.logger.info('onWindowStageDestroy');
  }

  onForeground(): void {
    this.logger.info('onForeground');
  }

  onBackground(): void {
    this.logger.info('onBackground');
  }
}
