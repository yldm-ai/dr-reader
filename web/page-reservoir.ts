import { preparePageImages } from './page-images.ts';

type Entry = { pane: HTMLDivElement; x: number; y: number };
type Capture = (source: HTMLIFrameElement, parent: HTMLElement, signal: AbortSignal, shown: boolean) => Promise<HTMLDivElement>;

/**
 * Keep separate, decoded documents at neighbouring page offsets, without scrolling the live book.
 * Like grabfold src/book.ts RenderPage's resident-page design, loaded images stay with their DOM.
 * Implemented here independently for scroll-positioned EPUB iframe copies and cancellable prefetch.
 */
export class PageReservoir {
  private layer?: HTMLDivElement;
  private doc: Document | null = null;
  private key = '';
  private entries: Entry[] = [];
  private controller = new AbortController();
  private timer = 0;

  matches(doc: Document, key: string): boolean { return this.doc === doc && this.key === key; }

  stop(): void { clearTimeout(this.timer); this.controller.abort(); }

  clear(): void {
    this.stop(); this.layer?.remove(); this.layer = undefined;
    this.doc = null; this.entries = []; this.key = '';
  }

  take(x: number, y: number): HTMLDivElement | undefined {
    const at = this.entries.findIndex(entry => Math.abs(entry.x - x) < .5 && Math.abs(entry.y - y) < .5);
    if (at < 0) return;
    return this.entries.splice(at, 1)[0].pane;
  }

  retain(pane: HTMLDivElement, x: number, y: number): void {
    if (!this.layer?.isConnected || !('moveBefore' in Element.prototype)) return;
    this.layer.moveBefore(pane, null);
    pane.style.cssText = 'visibility:hidden';
    const frame = pane.querySelector('iframe')!;
    frame.style.cssText = '';
    frame.contentWindow!.scrollTo(x, y);
    this.entries.push({ pane, x: frame.contentWindow!.scrollX, y: frame.contentWindow!.scrollY });
  }

  prepare(host: HTMLElement, live: HTMLIFrameElement, key: string, quota: number, capture: Capture, busy: () => boolean, direction = 1): void {
    if (!('moveBefore' in Element.prototype) || !live.contentDocument?.body || !quota) return;
    if (!this.matches(live.contentDocument, key) || this.layer?.parentElement !== host) {
      this.clear();
      this.doc = live.contentDocument; this.key = key;
      this.layer = document.createElement('div'); this.layer.className = 'motion-reservoir';
      this.layer.style.cssText = 'position:absolute;inset:0;overflow:hidden;opacity:0;pointer-events:none';
      this.layer.setAttribute('aria-hidden', 'true'); host.append(this.layer);
    }
    this.stop(); this.controller = new AbortController();
    const signal = this.controller.signal, doc = this.doc, layer = this.layer!;
    const view = live.contentWindow!, width = view.innerWidth, x = view.scrollX, y = view.scrollY;
    const max = Math.max(0, doc!.documentElement.scrollWidth - width);
    const offsets = [...new Set([direction, 0, -direction, 2 * direction, -2 * direction, 3 * direction, -3 * direction]
      .map(step => Math.min(max, Math.max(0, x + step * width))))];
    this.timer = window.setTimeout(() => {
      void (async () => {
        // Round-robin neighbouring offsets: a single copy of every page is useful sooner than
        // six copies of just one. Retain all visited positions until the chapter/layout changes.
        for (;;) {
          let added = false;
          for (const offset of offsets) {
            if (signal.aborted || busy() || live.contentDocument !== doc) return;
            if (this.entries.filter(entry => Math.abs(entry.x - offset) < .5 && Math.abs(entry.y - y) < .5).length >= quota) continue;
            await new Promise<void>(resolve => 'requestIdleCallback' in window
              ? requestIdleCallback(() => resolve()) : setTimeout(resolve, 20));
            if (signal.aborted || busy()) return;
            const pane = await capture(live, layer, signal, false);
            if (signal.aborted || live.contentDocument !== doc) { pane.remove(); return; }
            pane.querySelector('iframe')!.contentWindow!.scrollTo(offset, y);
            await preparePageImages(pane.querySelector('iframe')!.contentDocument!, signal, true);
            const target = pane.querySelector('iframe')!.contentWindow!;
            this.entries.push({ pane, x: target.scrollX, y: target.scrollY });
            added = true;
          }
          if (!added) return;
        }
      })().catch(() => { /* A foreground turn or chapter change cancels just the pending capture. */ });
    }, 200);
  }
}
