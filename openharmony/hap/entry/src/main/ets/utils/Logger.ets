/**
 * Lightweight Logger util wrapping hilog with a fixed tag prefix.
 */
import hilog from '@ohos.hilog';

const DOMAIN = 0xC0DE;
const TAG_PREFIX = 'ffx';

export default class Logger {
  private tag: string;

  constructor(tag: string) {
    this.tag = `${TAG_PREFIX}_${tag}`;
  }

  info(msg: string): void {
    hilog.info(DOMAIN, this.tag, '%{public}s', msg);
  }

  error(msg: string): void {
    hilog.error(DOMAIN, this.tag, '%{public}s', msg);
  }

  debug(msg: string): void {
    hilog.debug(DOMAIN, this.tag, '%{public}s', msg);
  }
}
