import { PAGE_EASING, spring, springEasing } from './page-strip.ts';

export type PdfStripMode = 'slide' | 'cover' | 'fade';

/** A page's motion from `from` to `to`, starting at `velocity` (px per ms of effect time). */
type Motion = { from: number; to: number; velocity: number; duration: number; animation: Animation };
type Pane = { element: HTMLElement; order: number; x: number; motion?: Motion };

/** Pictures kept at once: the page on show, the ones it turned from and one arriving. */
const PANES = 4;

/**
 * Interruptible slides, covers and fades of PDF pages, with the motion of the chapters' resident
 * strip (page-strip.ts): pages in reading order, `slide` side by side, `cover` with earlier pages on
 * top, every page following a critically damped spring, and a turn taken mid-turn picking each page
 * up from where it is, at the speed it has. A chapter's strip moves loaded copies of its frame; a
 * PDF page is a picture (pdf-view.ts picture), drawn in this document as the turn needs it, so a
 * turn starts in the frame it is asked for. Pictures are the rendered pixels, without the live text
 * the chapter copies fade into, so a page at rest is swapped for the live one at once.
 */
export class PdfStrip {
  private layer: HTMLElement | null = null;
  private panes: Pane[] = [];
  private current = 0;
  private mode: PdfStripMode = 'slide';
  private token = 0;
  private completion: Promise<void> = Promise.resolve();
  private speed = 1;
  private rest?: () => void;

  /** True while pages are moving over the live ones. */
  get active(): boolean { return this.panes.length > 0; }

  /** Resolves once the pages come to rest, following turns that start while it waits. */
  async finished(): Promise<void> {
    for (let completion = this.completion; ; completion = this.completion) {
      await completion;
      if (completion === this.completion) return;
    }
  }

  setSpeed(speed: number): void {
    this.speed = speed;
    for (const pane of this.panes) pane.motion?.animation.updatePlaybackRate(speed);
  }

  /**
   * Turns one page or spread over `layer`. `shown` pictures the pages on show, asked only when no
   * turn is under way; `update` turns the live view underneath and pictures where it landed, or gives
   * null when there was nothing that way. `rest` runs once the pages have come to rest (or are
   * reset). Resolves as soon as the motion has started, so the next turn can take it over.
   */
  async turn(layer: HTMLElement, mode: PdfStripMode, direction: number, duration: number,
    shown: () => HTMLElement, update: () => Promise<HTMLElement | null>, rest: () => void): Promise<void> {
    // A fade has no place to carry on from: the next one starts from the page it was fading to.
    if (this.active && (mode === 'fade' || this.mode !== mode || this.layer !== layer)) this.reset();
    if (!this.active) {
      this.layer = layer;
      this.mode = mode;
      this.current = 0;
      layer.dataset.mode = mode;
      this.panes = [this.add({ element: shown(), order: 0, x: 0 })];
    }
    this.rest = rest;
    const previous = this.completion;
    let begun!: (value: Promise<void>) => void;
    this.completion = new Promise<void>(resolve => { begun = resolve as (value: Promise<void>) => void; });
    let picture: HTMLElement | null;
    try {
      picture = await update();
    } catch (error) {
      this.reset();
      begun(Promise.resolve());
      throw error;
    }
    if (!picture || !this.layer) {
      // Nothing that way: pages already moving carry on; a page at rest gives the live one back.
      if (!this.panes.some(pane => pane.motion)) this.reset();
      begun(previous);
      return;
    }
    const width = this.layer.clientWidth;
    const order = this.current + (direction < 0 ? -1 : 1);
    if (mode === 'fade') {
      const pane = this.add({ element: picture, order, x: 0 });
      this.panes.push(pane);
      this.current = order;
      const animation = pane.element.animate([{ opacity: 0 }, { opacity: 1 }], { duration, easing: PAGE_EASING });
      animation.updatePlaybackRate(this.speed);
      pane.motion = { from: 0, to: 0, velocity: 0, duration, animation };
      const token = ++this.token;
      this.completion = animation.finished.then(() => { if (token === this.token) this.clear(); }, () => { /* reset */ });
      begun(this.completion);
      return;
    }
    const previousPane = this.panes.find(pane => pane.order === this.current)!;
    // A page still leaving is the one turned back to: a new picture of it stands in for the old,
    // which may show what the page looked like before (a mark drawn since).
    const back = this.panes.find(pane => pane.order === order);
    let joined: { pane: Pane; velocity: number } | undefined;
    if (back) {
      back.element.replaceWith(picture);
      back.element = picture;
      this.style(back);
    } else {
      // A new slide page starts beside the page it follows, moving with it; a cover page starts under
      // the current page, or off to the left when it is an earlier page sliding back over it.
      const now = this.state(previousPane);
      const start = mode === 'slide' ? now.x + (order - previousPane.order) * width : order < this.current ? -width : 0;
      const pane = this.add({ element: picture, order, x: start });
      this.panes.push(pane);
      if (mode === 'slide') joined = { pane, velocity: now.velocity };
    }
    this.current = order;
    while (this.panes.length > PANES) {
      const far = this.panes.reduce((a, b) => Math.abs(a.order - this.current) >= Math.abs(b.order - this.current) ? a : b);
      this.drop(far);
    }
    this.retarget(width, duration, joined);
    begun(this.completion);
  }

  /**
   * Every page springs from where it is, at the speed it has, to where the new current page puts it,
   * as page-strip.ts retarget does.
   */
  private retarget(width: number, duration: number, joined?: { pane: Pane; velocity: number }): void {
    const token = ++this.token;
    const animations: Animation[] = [];
    for (const pane of this.panes) {
      const now = pane === joined?.pane ? { x: pane.x, velocity: joined.velocity } : this.state(pane);
      pane.motion?.animation.cancel();
      pane.motion = undefined;
      const to = this.mode === 'slide' ? (pane.order - this.current) * width : pane.order < this.current ? -width : 0;
      pane.x = to;
      this.style(pane);
      if (Math.abs(to - now.x) < .5) continue;
      const animation = pane.element.animate(
        [{ transform: `translate(${now.x}px, 0)` }, { transform: `translate(${to}px, 0)` }],
        { duration, easing: springEasing(now.x, to, now.velocity, duration) });
      animation.updatePlaybackRate(this.speed);
      pane.motion = { from: now.x, to, velocity: now.velocity, duration, animation };
      animations.push(animation);
    }
    this.completion = Promise.all(animations.map(animation => animation.finished)).then(
      () => { if (token === this.token) this.clear(); }, () => { /* superseded */ });
  }

  /** Where a page is and how fast it moves (px per ms at the present speed), from its spring. */
  private state(pane: Pane): { x: number; velocity: number } {
    const motion = pane.motion;
    const time = Number(motion?.animation.currentTime ?? NaN);
    if (!motion || !Number.isFinite(time) || time >= motion.duration) return { x: pane.x, velocity: 0 };
    const { x, velocity } = spring(motion.from, motion.to, motion.velocity, motion.duration, time);
    return { x, velocity: velocity * motion.animation.playbackRate / this.speed };
  }

  private add(pane: Pane): Pane {
    this.layer!.append(pane.element);
    this.style(pane);
    return pane;
  }

  private style(pane: Pane): void {
    pane.element.style.transform = `translate(${pane.x}px, 0)`;
    // Earlier pages lie on top of a cover stack. A fading page comes later in the layer than the one
    // it replaces, so it is drawn over it either way.
    pane.element.style.zIndex = this.mode === 'cover' ? String(1000 - pane.order) : '';
  }

  private drop(pane: Pane): void {
    pane.motion?.animation.cancel();
    pane.element.remove();
    this.panes = this.panes.filter(item => item !== pane);
  }

  private clear(): void {
    for (const pane of [...this.panes]) this.drop(pane);
    const rest = this.rest;
    this.rest = undefined;
    this.layer = null;
    rest?.();
  }

  /** Stops any motion at once and shows the live pages. */
  reset(): void {
    this.token++;
    if (this.active) this.clear();
  }
}
