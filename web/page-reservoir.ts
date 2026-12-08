import { preparePageImages } from './page-images.ts';

type Entry = { pane: HTMLDivElement; x: number; y: number };
type Capture = (source: HTMLIFrameElement, parent: HTMLElement, signal: AbortSignal, shown: boolean) => Promise<HTMLDivElement>;
const nextPaint = () => new Promise<void>(resolve =>
  requestAnimationFrame(() => requestAnimationFrame(() => resolve())));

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
    const at = (step: number) => Math.min(max, Math.max(0, x + step * width));
    // Fill the pages visible in the next two turns first. Far positions continue in idle time.
    const near = [...new Set([direction, 0, -direction].map(at))];
    const far = [...new Set([2 * direction, -2 * direction, 3 * direction, -3 * direction].map(at))]
      .filter(offset => !near.includes(offset));
    const phases = [
      { offsets: near, copies: 1 },
      { offsets: near, copies: Math.min(2, quota) },
      { offsets: far, copies: 1 },
      { offsets: near, copies: quota },
      { offsets: far, copies: quota },
    ];
    const count = (offset: number) =>
      this.entries.filter(entry => Math.abs(entry.x - offset) < .5 && Math.abs(entry.y - y) < .5).length;
    this.timer = window.setTimeout(() => {
      void (async () => {
        // Progressive capture: adjacent pages first, then enough copies for both directions, then
        // distant positions. Every captured document is laid out and committed before the next idle
        // task so a foreground turn never inherits a pile of half-committed page layouts.
        for (;;) {
          let added = false;
          for (const phase of phases) for (const offset of phase.offsets) {
            // A copy whose scroll clamps elsewhere than the live page never counts for its offset;
            // without a cap the loop kept loading whole-chapter copies, growing memory without end.
            for (let attempts = 0; count(offset) < phase.copies && count(offset) < quota; attempts++) {
              if (attempts >= quota + 2) break;
              if (signal.aborted || busy() || live.contentDocument !== doc) return;
              await new Promise<void>(resolve => 'requestIdleCallback' in window
                ? requestIdleCallback(() => resolve()) : setTimeout(resolve, 20));
              if (signal.aborted || busy()) return;
              const pane = await capture(live, layer, signal, false);
              if (signal.aborted || live.contentDocument !== doc) { pane.remove(); return; }
              const target = pane.querySelector('iframe')!.contentWindow!;
              target.scrollTo(offset, y);
              await preparePageImages(target.document, signal, true);
              target.document.documentElement.getBoundingClientRect();
              await nextPaint();
              if (signal.aborted || busy()) { pane.remove(); return; }
              // Offsets are already clamped to the chapter; a copy that lands elsewhere cannot serve
              // a turn, so it is dropped, and only a copy on its offset counts as progress.
              if (Math.abs(target.scrollX - offset) >= .5 || Math.abs(target.scrollY - y) >= .5) { pane.remove(); continue; }
              this.entries.push({ pane, x: target.scrollX, y: target.scrollY });
              added = true;
            }
          }
          if (!added) return;
        }
      })().catch(() => { /* A foreground turn or chapter change cancels just the pending capture. */ });
    }, 200);
  }
}
