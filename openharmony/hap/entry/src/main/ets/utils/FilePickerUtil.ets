/**
 * OpenHarmony FilePicker 桥 (BUG-158-28)。
 *
 * Gecko nsFilePicker(__OHOS__) 经 libxul FFXBridgeGlue → libffxbridge(napi
 * 线程安全函数) 投递到这里; 本侧用 DocumentViewPicker 完成 系统选择 UX:
 *   open  (mode 0/1): picker.open → fileIo.openSync(uri, READ_ONLY) 借 fd,
 *         以 /proc/self/fd/N 路径回传 (fd 保活, Gecko 直接读);
 *   save  (mode 2)  : picker.save 返回目标 URI; Gecko 写入沙箱暂存文件后,
 *         原生侧发 "written" 事件, 此处拷出暂存文件到目标 URI 并清理。
 * 结果经 ffxbridge.resolveFilePicker(id, ok, paths) 回传 Gecko
 * (paths: open = '\n' 分隔 fd 路径; save = 目标 URI; 取消为空)。
 */
import { picker, fileIo } from '@kit.CoreFileKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { promptAction } from '@kit.ArkUI';
import util from '@ohos.util';
import common from '@ohos.app.ability.common';
import Want from '@ohos.app.ability.Want';
import * as ffxbridge from 'libffxbridge.so';
import Logger from './Logger';
import WindowUtil from './WindowUtil';
import emitter from '@ohos.events.emitter';

interface PickerRequest {
  id: number;
  mode: number; // 0=open 1=save 2=getFolder 3=openMultiple(Gecko 枚举)
  title: string;
  defaultName: string;
  stagingPath?: string; // save 模式: 暂存文件全路径(ArkTS 轮询拷出用)
  filters?: string[];   // open 模式: <input accept> 抽取的后缀, 如 [".png"]
}

interface OpenEvent {
  event: string;
  path: string;
}

interface CloseSubEvent {
  event: string; // 'closesub'
  id: string;    // surfaceId
}

interface TitleEvent {
  event: string; // 'title'
  id: string;    // surfaceId
  title: string;
}

interface FullscreenEvent {
  event: string; // 'fullscreen'
  id: string;    // surfaceId or 'main'
  full: number;  // 1 = enter, 0 = exit
}

interface ToggleMaxEvent {
  event: string; // 'togglemax'
  id: string;    // surfaceId or 'main'
}

interface MinimizeEvent {
  event: string; // 'minimize'
  id: string;    // surfaceId or 'main'
}

interface QuitEvent {
  event: string; // 'quit'
}

const TITLE_EVENT_ID: number = 1001;
const QUIT_EVENT_ID: number = 1005;

interface StagingEvent {
  id: number;
  event: string; // 'staging'
  stagingPath: string;
  targetUri: string;
  targetIsDir?: boolean; // DOWNLOAD 模式返回应用专属系统下载目录 URI
}

class FilePickerUtil {
  private logger: Logger = new Logger('FilePicker');
  // open 模式 fd 保活: Gecko 异步读取 fd 路径, 过早 close 会让 /proc 路径失效;
  // 下一轮请求时统一释放上一批。
  private openFiles: fileIo.File[] = [];
  // BUG-158-61: 暂存路径 → 用户确认的系统目标 URI。Downloads 面板条目的
  // target 仍是暂存路径（拷出后删除），"打开"经 C++ 发 open 事件进来，
  // 本表把请求映射回系统 URI 并用 viewData 拉起查看器。
  // BUG-158-63: 映射需跨进程持久化——about:downloads 的下载历史来自
  // Places，重启后条目仍在，但内存表为空会让双击只能报
  // "open: no copied target"。持久化到 cache，暂存文件本身也在 cache。
  private copiedTargets: Map<string, string> = new Map();
  private targetsFile = '';
  private context: common.UIAbilityContext | null = null;

  register(): void {
    ffxbridge.setFilePickerHandler((json: string) => {
      this.onEvent(json);
    });
    this.logger.info('handler registered');
  }

  setContext(ctx: common.UIAbilityContext): void {
    this.context = ctx;
    this.targetsFile = ctx.cacheDir + '/copied-targets.json';
    this.loadTargets();
  }

  private loadTargets(): void {
    if (!this.targetsFile) {
      return;
    }
    try {
      const text = fileIo.readTextSync(this.targetsFile);
      const entries = JSON.parse(text) as string[][];
      if (Array.isArray(entries)) {
        for (const pair of entries) {
          if (Array.isArray(pair) && pair.length === 2 &&
              typeof pair[0] === 'string' && typeof pair[1] === 'string') {
            this.copiedTargets.set(pair[0], pair[1]);
          }
        }
      }
      this.logger.info(`targets loaded: ${this.copiedTargets.size}`);
    } catch (e) {
      // 首次启动或 cache 被系统清理时没有该文件，属正常。
    }
  }

  private saveTargets(): void {
    if (!this.targetsFile) {
      return;
    }
    try {
      const f = fileIo.openSync(this.targetsFile,
        fileIo.OpenMode.CREATE | fileIo.OpenMode.READ_WRITE |
        fileIo.OpenMode.TRUNC);
      fileIo.writeSync(f.fd,
        JSON.stringify(Array.from(this.copiedTargets.entries())));
      fileIo.closeSync(f);
    } catch (e) {
      this.logger.error(`targets save failed: ${(e as Error).message}`);
    }
  }

  private onEvent(json: string): void {
    this.logger.info(`event: ${json}`);
    let obj: object | null = null;
    try {
      obj = JSON.parse(json) as object;
    } catch (e) {
      this.logger.error(`parse failed: ${(e as Error).message}`);
      return;
    }
    if (obj === null) {
      return;
    }
    if ((obj as StagingEvent).event === 'staging') {
      this.onStaging(obj as StagingEvent);
    } else if ((obj as OpenEvent).event === 'open') {
      this.onOpen((obj as OpenEvent).path);
    } else if ((obj as OpenEvent).event === 'newwindow') {
      // 多 Surface 阶段 2：Gecko 第二个 toplevel → 创建 OHOS 子窗口。
      WindowUtil.createWindow();
    } else if ((obj as CloseSubEvent).event === 'closesub') {
      // 多 Surface 阶段 4d：Gecko 关闭次窗口 → 销毁对应 OHOS 子窗口。
      WindowUtil.closeSubWindow((obj as CloseSubEvent).id);
    } else if ((obj as TitleEvent).event === 'title') {
      // 多 Surface 阶段 9：窗口标题变化 → 转发给 SubWindow 标题栏。
      const t = obj as TitleEvent;
      if (t.id === 'main') {
        // 主窗口：更新系统装饰标题，不经过 SubWindow。
        WindowUtil.setMainWindowTitle(t.title);
      } else {
        const event: emitter.InnerEvent = { eventId: TITLE_EVENT_ID };
        const data: emitter.EventData = { data: { id: t.id, title: t.title } };
        emitter.emit(event, data);
      }
    } else if ((obj as FullscreenEvent).event === 'fullscreen') {
      // 多 Surface 阶段 11：浏览器全屏 → 调整 OHOS 宿主窗口。
      const f = obj as FullscreenEvent;
      WindowUtil.setWindowFullscreen(f.id, f.full === 1);
    } else if ((obj as ToggleMaxEvent).event === 'togglemax') {
      // 多 Surface 阶段 14：Alt+F10 最大化/还原。
      WindowUtil.toggleWindowMaximize((obj as ToggleMaxEvent).id);
    } else if ((obj as MinimizeEvent).event === 'minimize') {
      // 多 Surface 阶段 21：Alt+F9 最小化目标窗口。
      WindowUtil.minimizeWindow((obj as MinimizeEvent).id);
    } else if ((obj as QuitEvent).event === 'quit') {
      // 多 Surface 阶段 17：Ctrl+Q → EntryAbility.terminateSelf。
      const ev: emitter.InnerEvent = { eventId: QUIT_EVENT_ID };
      emitter.emit(ev);
    } else {
      this.onRequest(obj as PickerRequest);
    }
  }

  private async onRequest(req: PickerRequest): Promise<void> {
    this.logger.info(`onRequest mode=${req.mode} name=${req.defaultName}`);
    const dvPicker = new picker.DocumentViewPicker();
    try {
      if (req.mode === 1) {
        // Gecko nsIFilePicker: modeOpen=0, modeSave=1, modeGetFolder=2,
        // modeOpenMultiple=3 (nsIFilePicker.idl:21-24) —— save 是 1 不是 2!
        // save: 返回可写目标 URI (文件名冲突由 picker 自身覆盖确认处理)
        const opts = new picker.DocumentSaveOptions();
        opts.newFileNames = [req.defaultName && req.defaultName.length > 0
          ? req.defaultName : 'download'];
        // BUG-158-51: 默认定位到系统 Download 下的应用专属目录。
        // 注意不能用 DocumentPickerMode.DOWNLOAD: 该模式无 UI 返回目录
        // URI, 但本设备 FileAccessFramework 不允许应用构造子 URI 创建
        // 文件 (copyFile 到目录 / open 子 URI 均 ENOENT, 2026-12-08 实测)。
        // DEFAULT 模式 + defaultFilePathUri 预定位目录, 返回可写文件 URI,
        // 系统一次确认后由本侧暂存拷出落盘。
        try {
          opts.defaultFilePathUri =
            'file://docs/storage/Users/currentUser/Download/com.ohos.firefox';
        } catch (e) { /* 低版本忽略 */ }
        let uris: string[];
        try {
          uris = await dvPicker.save(opts);
        } catch (eSave) {
          // defaultFilePathUri 在部分版本/目录不存在时可能非法:
          // 去掉后二次尝试，避免保存直接失败。
          this.logger.error(`save with default uri failed: ${(eSave as Error).message}`);
          opts.defaultFilePathUri = undefined;
          uris = await dvPicker.save(opts);
        }
        if (!uris || uris.length === 0) {
          ffxbridge.resolveFilePicker(req.id, false, '');
          return;
        }
        this.logger.info(`save picked: ${uris[0]}`);
        ffxbridge.resolveFilePicker(req.id, true, uris[0]);
        // BUG-158-28: 暂存路径随 request 下发(native→JS 事件投递在真机上
        // 不可达), 此处直接启动轮询——暂存文件尺寸连续两次采样稳定且 >0
        // 视为打印/下载引擎写入完成, 拷出到目标 URI 并清理暂存。
        if (req.stagingPath && req.stagingPath.length > 0) {
          this.onStaging({
            id: req.id, event: 'staging',
            stagingPath: req.stagingPath, targetUri: uris[0],
            targetIsDir: opts.pickerMode === picker.DocumentPickerMode.DOWNLOAD
          });
        }
      } else {
        // open / openMultiple / getFolder(按 open 处理)
        // BUG-158-62: nsIFilePicker 模式: open=0/save=1/getFolder=2/
        // openMultiple=3。原条件误写成 mode===1(save), 该分支永远拿不到 1,
        // 导致 <input type=file multiple> 只能选一个文件。
        // BUG-158-65: webkitdirectory(modeGetFolder) 曾尝试
        // DocumentSelectMode.FOLDER, 本设备系统 FilePicker 立即返回
        // errorcode=-1（不支持目录模式）, 故仍按 open 处理并在文档记录限制。
        const opts = new picker.DocumentSelectOptions();
        opts.maxSelectNumber = req.mode === 3 ? 10 : 1;
        // BUG-158-64: <input accept> 的后缀过滤（native 已把
        // "*.png; *.jpg" 转成 [".png", ".jpg"]）。getFolder 不套用。
        if (req.mode !== 2 && req.filters && req.filters.length > 0) {
          opts.fileSuffixFilters = req.filters;
          this.logger.info(`open filters: ${req.filters.join(',')}`);
        }
        const uris: string[] = await dvPicker.select(opts);
        if (!uris || uris.length === 0) {
          ffxbridge.resolveFilePicker(req.id, false, '');
          return;
        }
        this.releaseOpenFiles();
        const paths: string[] = [];
        for (const uri of uris) {
          const f = fileIo.openSync(uri, fileIo.OpenMode.READ_ONLY);
          this.openFiles.push(f);
          // BUG-158-56: 同时回传原始 URI —— native 侧据此取真实文件名并在
          // $HOME 建同名符号链接指向 /proc/self/fd/N，否则 File.name 会变成
          // fd 号、上传时扩展名与 MIME 全错。
          paths.push('/proc/self/fd/' + f.fd + '\t' + uri);
        }
        this.logger.info(`open picked: ${paths.length} file(s)`);
        ffxbridge.resolveFilePicker(req.id, true, paths.join('\n'));
      }
    } catch (e) {
      this.logger.error(`onRequest failed: ${(e as Error).message}`);
      ffxbridge.resolveFilePicker(req.id, false, '');
    }
  }

  // save 流程: Gecko 打印/下载引擎异步写暂存文件, 本侧轮询其尺寸——
  // 连续两次采样相同且 >0 视为写入完成, 拷出到目标 URI。
  // (原 inotify watcher 在 native 侧不可靠, 改由 ArkTS 轮询, 2s 间隔/90s 上限)
  // BUG-158-61: 暂存文件必须保留——它就是 Gecko Download 对象的 target
  // (DoneOHOS 把 staging 路径交回 SaveDestinationAvailable)。删掉会让
  // Downloads 面板显示 "文件已被移动或移除", launch() 直接拒绝, 走不到
  // nsMIMEInfoBase::LaunchWithFile 的 open 事件。暂存消耗 cache 空间,
  // 由系统缓存清理策略回收。
  private onStaging(ev: StagingEvent): void {
    this.logger.info(`staging: ${ev.stagingPath} -> ${ev.targetUri}`);
    let lastSize = -1;
    let tries = 0;
    this.logger.info(`staging poll start: ${ev.stagingPath}`);
    const timer = setInterval(() => {
      tries++;
      if (tries > 45) {
        clearInterval(timer);
        this.logger.error('staging poll timeout');
        return;
      }
      try {
        const st = fileIo.statSync(ev.stagingPath);
        if (st.size > 0 && st.size === lastSize) {
          clearInterval(timer);
          // BUG-158-51: DocumentPickerMode.DOWNLOAD 下 picker 返回的是
          // 应用专属系统下载目录 URI (file://docs/.../Download/com.ohos.firefox,
          // 无 UI), 而不是文件 URI。需要拼上暂存文件名再打开；普通文件 URI
          // (Save As 其它模式) 仍按原逻辑直接打开。
          let targetUri = ev.targetUri;
          if (ev.targetIsDir) {
            // DOWNLOAD 模式: picker 返回应用专属系统下载目录 URI。
            // 先尝试直接 copyFile 到目录 URI (由系统按源文件名落地)；
            // 失败则拼子文件名 + CREATE 打开。
            try {
              fileIo.copyFileSync(ev.stagingPath, targetUri);
              this.logger.info(`copyOut dir done: ${st.size}B -> ${targetUri}`);
              const dirSlash = ev.stagingPath.lastIndexOf('/');
              const dirName = dirSlash >= 0
                ? ev.stagingPath.substring(dirSlash + 1) : 'download';
              this.rememberTarget(ev.stagingPath,
                targetUri.replace(/\/+$/, '') + '/' + encodeURIComponent(dirName));
              return;
            } catch (eDir) {
              this.logger.error(`copy to dir failed: ${(eDir as Error).message}`);
            }
            const slash = ev.stagingPath.lastIndexOf('/');
            const name = slash >= 0
              ? ev.stagingPath.substring(slash + 1) : 'download';
            targetUri = targetUri.replace(/\/+$/, '') + '/' +
              encodeURIComponent(name);
          }
          const f = fileIo.openSync(targetUri,
            fileIo.OpenMode.CREATE | fileIo.OpenMode.READ_WRITE |
            fileIo.OpenMode.TRUNC);
          fileIo.copyFileSync(ev.stagingPath, f.fd);
          fileIo.closeSync(f);
          // 暂存文件保留 (BUG-158-61): 它是 Download.target, 见 onStaging 头注释。
          this.rememberTarget(ev.stagingPath, targetUri);
          this.logger.info(`copyOut done: ${st.size}B -> ${targetUri}`);
          return;
        }
        lastSize = st.size;
      } catch (e) {
        // 暂存文件尚未创建时也会走到这里；仅在已进入拷贝阶段时打印，
        // 避免刷屏 (tries 从 1 开始, 稳定尺寸后进入拷贝的尝试通常 >1)。
        if (tries <= 3 || tries % 10 === 0) {
          this.logger.error(`staging poll: ${(e as Error).message}`);
        }
        lastSize = -1; // 继续等
      }
    }, 2000);
  }

  // BUG-158-61: Downloads 面板 "打开" 复用 file picker 事件通道:
  // C++ 在 launch 时对 $HOME 内文件发 {"event":"open","path":...}。
  private rememberTarget(stagingPath: string, targetUri: string): void {
    if (this.copiedTargets.size > 100) {
      this.copiedTargets.clear();
    }
    this.copiedTargets.set(stagingPath, targetUri);
    this.saveTargets();
  }

  private onOpen(path: string): void {
    const target = this.copiedTargets.get(path);
    if (!target) {
      this.logger.error(`open: no copied target for ${path}`);
      this.toast('文件已被移动或移除');
      return;
    }
    this.logger.info(`open: ${path} -> ${target}`);
    const ctx = this.context;
    if (!ctx) {
      this.logger.error('open: no ability context');
      this.toast('无法打开文件');
      return;
    }
    const type = this.mimeForFile(target);
    const want: Want = {
      action: 'ohos.want.action.viewData',
      uri: target,
      type: type
    };
    ctx.startAbility(want).then(() => {
      this.logger.info('open: startAbility ok');
    }).catch((e: BusinessError) => {
      // BUG-158-63: 未知扩展名/octet-stream 往往没有显式 handler。去掉
      // type 再试一次，让系统从 FAF URI 自行判断（文件预览/文件管理器可能
      // 仍能承接）；两次都失败只留日志。
      this.logger.error(`open: startAbility failed (type=${type}): ${e.message}`);
      const bare: Want = {
        action: 'ohos.want.action.viewData',
        uri: target
      };
      ctx.startAbility(bare).then(() => {
        this.logger.info('open: startAbility ok (no type)');
      }).catch((e2: BusinessError) => {
        this.logger.error(`open: startAbility failed (no type): ${e2.message}`);
        // BUG-158-97/101: 未知类型无系统接收方时，先尝试应用内文本预览
        // （暂存文件在应用 cache，Gecko 可 file:// 读取），二进制/失败再 toast。
        if (!this.openTextPreview(path)) {
          this.toast('无法打开此类型的文件');
        }
      });
    });
  }

  /* BUG-158-101: 未知类型文件文本预览（方案 A）。
   * 读取暂存文件（上限 512KB），做二进制检测；文本类生成转义后的 HTML
   * 预览页写入 cache/ffx-preview/，经 bridge 在新标签页打开（file://），
   * 不覆盖当前页面。二进制/读取失败返回 false 由调用方 toast。 */
  private openTextPreview(path: string): boolean {
    const ctx = this.context;
    if (!ctx) {
      return false;
    }
    const MAX_BYTES = 512 * 1024;
    let fd = -1;
    try {
      const st = fileIo.statSync(path);
      if (!st.isFile()) {
        return false;
      }
      const totalSize = st.size;
      const toRead = Math.min(totalSize, MAX_BYTES);
      const buf = new ArrayBuffer(toRead);
      const u8 = new Uint8Array(buf);
      fd = fileIo.openSync(path, fileIo.OpenMode.READ_ONLY).fd;
      let read = 0;
      while (read < toRead) {
        const chunk = new ArrayBuffer(toRead - read);
        const n = fileIo.readSync(fd, chunk,
          { offset: read, length: toRead - read });
        if (n <= 0) {
          break;
        }
        u8.set(new Uint8Array(chunk, 0, n), read);
        read += n;
      }
      if (read === 0 && totalSize > 0) {
        return false;
      }
      const data = u8.subarray(0, read);
      // 二进制检测：NUL 字节或控制字符占比 > 5%
      let ctrl = 0;
      for (let i = 0; i < data.length; i++) {
        const b = data[i];
        if (b === 0) {
          this.logger.info(`preview: binary (NUL) ${path}`);
          this.toast('该文件为二进制类型，无法文本预览');
          return true;
        }
        if (b < 0x09 || (b > 0x0d && b < 0x20)) {
          ctrl++;
        }
      }
      if (data.length > 0 && ctrl / data.length > 0.05) {
        this.logger.info(`preview: binary (ctrl=${ctrl}/${data.length}) ${path}`);
        this.toast('该文件为二进制类型，无法文本预览');
        return true;
      }
      const decoder = util.TextDecoder.create('utf-8',
        { fatal: false, ignoreBOM: true });
      const text = decoder.decodeToString(data);
      const name = this.fileNameOf(path);
      const truncated = totalSize > MAX_BYTES;
      const html = this.buildPreviewHtml(name, totalSize, text, truncated);

      const dir = `${ctx.cacheDir}/ffx-preview`;
      try {
        fileIo.mkdirSync(dir, true);
      } catch (eDir) {
        // 目录已存在
      }
      try {
        const olds = fileIo.listFileSync(dir);
        for (const old of olds) {
          fileIo.unlinkSync(`${dir}/${old}`);
        }
      } catch (eClean) {
        // 清理旧预览失败不影响本次
      }
      const previewPath = `${dir}/preview-${Date.now()}.html`;
      const out = fileIo.openSync(previewPath,
        fileIo.OpenMode.CREATE | fileIo.OpenMode.READ_WRITE |
        fileIo.OpenMode.TRUNC);
      try {
        fileIo.writeSync(out.fd, html);
      } finally {
        fileIo.closeSync(out);
      }
      this.logger.info(`preview: ${path} -> ${previewPath} (${read}/${totalSize}B)`);
      ffxbridge.openUrlNewTab(`file://${previewPath}`);
      return true;
    } catch (e) {
      this.logger.error(`preview failed: ${(e as Error).message}`);
      return false;
    } finally {
      if (fd >= 0) {
        try {
          fileIo.closeSync(fd);
        } catch (eClose) {
          // ignore
        }
      }
    }
  }

  private fileNameOf(path: string): string {
    const idx = path.lastIndexOf('/');
    return idx >= 0 ? path.substring(idx + 1) : path;
  }

  private escapeHtml(s: string): string {
    return s.replace(/&/g, '&amp;')
      .replace(/</g, '&lt;')
      .replace(/>/g, '&gt;')
      .replace(/"/g, '&quot;');
  }

  private buildPreviewHtml(name: string, size: number, text: string,
                           truncated: boolean): string {
    const safeName = this.escapeHtml(name);
    const note = truncated ? '（文件较大，仅显示前 512 KB）' : '';
    return '<!doctype html>\n<html><head><meta charset="utf-8">' +
      `<title>文件预览: ${safeName}</title>\n` +
      '<style>html,body{margin:0;padding:0;background:#fff;color:#111}' +
      '.hdr{padding:10px 16px;background:#f3f3f5;border-bottom:1px solid #ddd;' +
      'font:13px sans-serif;color:#444}' +
      'pre{margin:0;padding:16px;font:13px/1.5 monospace;' +
      'white-space:pre-wrap;word-break:break-all}</style></head><body>\n' +
      `<div class="hdr">文件文本预览：${safeName}（${size} 字节）${note}</div>\n` +
      `<pre>${this.escapeHtml(text)}</pre>\n</body></html>\n`;
  }

  private toast(message: string): void {
    try {
      promptAction.showToast({ message: message, duration: 2000 });
    } catch (e) {
      this.logger.error(`toast failed: ${(e as Error).message}`);
    }
  }

  // BUG-158-63: 常见类型显式给出 MIME；系统 viewData 按 type 匹配 ability，
  // 只有 application/octet-stream 时多数文件没有接收方。
  private mimeForFile(target: string): string {
    const lower = target.toLowerCase();
    const ext = lower.substring(lower.lastIndexOf('.') + 1);
    switch (ext) {
      case 'html':
      case 'htm':
        return 'text/html';
      case 'txt':
      case 'log':
      case 'md':
        return 'text/plain';
      case 'pdf':
        return 'application/pdf';
      case 'png':
        return 'image/png';
      case 'jpg':
      case 'jpeg':
        return 'image/jpeg';
      case 'gif':
        return 'image/gif';
      case 'webp':
        return 'image/webp';
      case 'svg':
        return 'image/svg+xml';
      case 'mp4':
      case 'm4v':
        return 'video/mp4';
      case 'mov':
        return 'video/quicktime';
      case 'mp3':
        return 'audio/mpeg';
      case 'm4a':
        return 'audio/mp4';
      case 'wav':
        return 'audio/wav';
      case 'ogg':
        return 'audio/ogg';
      case 'zip':
        return 'application/zip';
      case 'json':
        return 'application/json';
      case 'xml':
        return 'text/xml';
      case 'csv':
        return 'text/csv';
      case 'doc':
        return 'application/msword';
      case 'docx':
        return 'application/vnd.openxmlformats-officedocument.wordprocessingml.document';
      case 'xls':
        return 'application/vnd.ms-excel';
      case 'xlsx':
        return 'application/vnd.openxmlformats-officedocument.spreadsheetml.sheet';
      case 'ppt':
        return 'application/vnd.ms-powerpoint';
      case 'pptx':
        return 'application/vnd.openxmlformats-officedocument.presentationml.presentation';
      default:
        return 'application/octet-stream';
    }
  }

  private releaseOpenFiles(): void {
    for (const f of this.openFiles) {
      try {
        fileIo.closeSync(f);
      } catch (e) { /* 已关闭 */ }
    }
    this.openFiles = [];
  }
}

export default new FilePickerUtil();
