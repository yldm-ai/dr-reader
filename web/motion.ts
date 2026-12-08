import { copyCanvases, copyHighlights } from './highlight-copy.ts';
import { PAGE_EASING, PageStrip } from './page-strip.ts';
import { MotionTiming } from './motion-performance.ts';
import { planFold } from './fold-planner.ts';
import { preparePageImages } from './page-images.ts';
import { PageReservoir } from './page-reservoir.ts';
import type { PageFlip } from './vendor/page-flip/PageFlip.ts';

/** A loaded copy of the page on show, kept so the next transition can cover the live page at once. */
type Standby = {
  key: string; revision: number; doc: Document | null; x: number; y: number;
  overlay: HTMLDivElement; controller: AbortController; pane: HTMLDivElement | null;
  /** Further loaded copies of the chapter for the turn to place where it needs them (see place). */
  pool: HTMLDivElement[];
  filling?: boolean;
};

/** Ready copies of the chapter a transition places instead of loading (see place). */
type Pool = { doc: Document | null; panes: HTMLDivElement[] };

/** A fully initialized, empty StPageFlip scene waiting for page documents at the next turn. */
type FlipScene = {
  key: string;
  effect: string;
  spread: boolean;
  direction: number;
  width: number;
  height: number;
  pageWidth: number;
  host: HTMLDivElement;
  buffer: HTMLDivElement;
  pages: HTMLDivElement[];
  flip: PageFlip;
};

/**
 * How many copies of the chapter a transition places besides the one covering the live page: each
 * StPageFlip page has its own (a spread four; a single soft page three, a hard one two), a fold its
 * uncovered page, a spread's facing page's face, and the flat copy of the destination or, turning
 * back on a single page, the arriving page.
 */
export function poolSize(effect: string, spread: boolean): number {
  // StPageFlip turns also lay one more copy flat over the pages (see turnPage).
  if (effect === 'turn') return spread ? 5 : 4;
  if (effect === 'turn-hard') return spread ? 5 : 3;
  if (effect === 'turn-fold' || effect === 'turn-fold-edge') return spread ? 3 : 2;
  return effect === 'none' ? 0 : 1;
}

/** Waits for the main thread to be idle, so background copies do not hold up reading. */
const idle = () => new Promise<void>(resolve => 'requestIdleCallback' in window
  ? requestIdleCallback(() => resolve(), { timeout: 600 }) : setTimeout(resolve, 50));

type Transition = {
  controller: AbortController;
  overlay: HTMLDivElement;
  frame: HTMLIFrameElement;
  visibility: string;
  animations: Animation[];
  moving?: Animation[];
  cleaned: boolean;
  disposeFlip?: () => void;
  pool?: Pool;
  revision: number;
  key: string;
  timing: MotionTiming;
  release?: () => void;
};

// Geometry is independent of publication content. Share foreground and background preparation,
// and retain every encountered recipe for this session instead of evicting useful sizes/speeds.
const poses = new Map<string, { parts: Part[]; reveal: Point[] | null }[]>();

/** Distance (CSS px) over which the spread spine fades as a soft flap's corner reaches it. */
const SPINE_FADE = 36;
/**
 * Share of a StPageFlip turn's path over which the sheet slows to rest (see settle). The library
 * moves the sheet at one speed and stops it dead on the page; the last stretch now eases down.
 */
const SETTLE = .22;

/**
 * Replays a turn's frames at the library's pace and then slows smoothly to rest over the last
 * SETTLE of the path, ending at zero speed. The middle keeps its speed, so the turn takes SETTLE
 * longer. The frames are one per pixel or so of the path, so picking the nearest stays smooth
 * even at the slow end.
 */
export function settle<T>(frames: T[], time: number): { frames: T[]; time: number } {
  const count = frames.length;
  if (count < 3) return { frames, time };
  const total = Math.round((count - 1) * (1 + SETTLE)) + 1;
  // Normalised to the longer turn: the original pace, then a constant deceleration.
  const speed = 1 + SETTLE, cruise = (1 - SETTLE) / (1 + SETTLE);
  const braking = speed / (2 * (1 - cruise));
  return { time: time * (1 + SETTLE), frames: Array.from({ length: total }, (_, index) => {
    const at = index / (total - 1);
    const share = at <= cruise ? speed * at : 1 - braking * (1 - at) ** 2;
    return frames[Math.min(count - 1, Math.round(share * (count - 1)))];
  }) };
}

/** Milliseconds over which a landed page turn fades into the live page (see turnPage). */
const LANDING_FADE = 160;

type Point = { x: number; y: number };

/** CSS pixels a sheet may still have to travel and count as at rest: half a device pixel. */
const restTolerance = () => .5 / (globalThis.devicePixelRatio || 1);

/** Farthest any vertex of a lies from the nearest vertex of b, and the other way round. */
function outlineDistance(a: Point[], b: Point[]): number {
  const near = (from: Point[], to: Point[]) =>
    Math.max(...from.map(p => Math.min(...to.map(q => Math.hypot(p.x - q.x, p.y - q.y)))));
  return Math.max(near(a, b), near(b, a));
}

/** One moving part in one sample: its outline when it can be measured, and its style otherwise. */
export type Part = { outline: Point[] | null; style: string };

/**
 * The first sample from which every later one stays within the rest tolerance of the last: the
 * sheet has visibly stopped. Parts without an outline (hidden, or turning in 3D) must keep their
 * style exactly.
 */
export function restIndex(samples: Part[][], tolerance = restTolerance()): number {
  const last = samples.at(-1)!;
  let index = samples.length - 1;
  while (index > 0 && samples[index - 1].length === last.length && samples[index - 1].every((part, at) => {
    const final = last[at];
    return part.outline && final.outline ? outlineDistance(part.outline, final.outline) <= tolerance : part.style === final.style;
  })) index--;
  return index;
}

/** A clip-path polygon; padded to `count` vertices (by repeating the last) so polygons interpolate. */
function polygon(points: Point[], count = points.length): string {
  const padded = points.length ? [...points] : [{ x: 0, y: 0 }];
  while (padded.length < count) padded.push(padded.at(-1)!);
  return `polygon(${padded.map(p => `${p.x.toFixed(3)}px ${p.y.toFixed(3)}px`).join(', ')})`;
}

/**
 * Keyframes for the flat copy of the destination (see turnPage and foldPage). Moving pages are seen
 * through windows turned with the fold: Chromium can only clip along a slanting line by drawing the
 * window into an intermediate surface and turning it back, so the text in it is resampled twice and
 * blurred, then jumped to sharp when the live page returned. The copy is never transformed. Until
 * the sheet rests it shows, between the windowed destination and the sheet above, the part of the
 * destination the turn has uncovered (`reveal`); from the sample at rest (`rest`) it shows the whole
 * page above the sheet (`over`), which then only differs from it in sharpness.
 *
 * The clip is animated on the main thread. A busy main thread can only leave it behind the windows
 * the compositor moves, never ahead of them: the copy then uncovers less and the windowed page under
 * it shows the rest, so it can make the page blurrier for a moment but never show the wrong page.
 */
export function revealFrames(reveal: (Point[] | null)[], rest: number, box: { width: number; height: number },
  below: number, over: number): Keyframe[] {
  const whole = [{ x: 0, y: 0 }, { x: box.width, y: 0 }, { x: box.width, y: box.height }, { x: 0, y: box.height }];
  const shapes = reveal.map((shape, index) => index >= rest ? whole : shape ?? []);
  const count = Math.max(4, ...shapes.map(shape => shape.length));
  const offset = (index: number) => reveal.length > 1 ? index / (reveal.length - 1) : 0;
  const frames: Keyframe[] = [];
  shapes.forEach((shape, index) => {
    // Rising above the sheet is a step: z-index would otherwise interpolate through it.
    if (index === rest && index > 0)
      frames.push({ offset: offset(index), clipPath: polygon(shapes[index - 1], count), zIndex: String(below) });
    frames.push({ offset: offset(index), clipPath: polygon(shape, count), zIndex: String(index >= rest ? over : below) });
  });
  return frames;
}

/**
 * An StPageFlip item's visible outline in its block's coordinates: its clip polygon (or its box)
 * carried by its transform; null when it is not drawn or turns in 3D (a hard page), where only an
 * unchanged style counts as at rest.
 */
function itemOutline(item: HTMLElement): Point[] | null {
  const style = item.style;
  if (style.display === 'none') return null;
  const width = parseFloat(style.width) || item.offsetWidth, height = parseFloat(style.height) || item.offsetHeight;
  const body = /^polygon\((.*)\)$/.exec(style.clipPath.trim())?.[1];
  const points = body ? body.split(',').map(pair => {
    const [x, y] = pair.trim().split(/\s+/).map(value => parseFloat(value));
    return { x, y };
  }) : [{ x: 0, y: 0 }, { x: width, y: 0 }, { x: width, y: height }, { x: 0, y: height }];
  if (points.some(point => !Number.isFinite(point.x) || !Number.isFinite(point.y))) return null;
  const [ox = 0, oy = 0] = (style.transformOrigin || '0 0').split(/\s+/).map(value => parseFloat(value) || 0);
  const matrix = new DOMMatrix().translate(ox, oy).multiply(new DOMMatrix(style.transform || 'none')).translate(-ox, -oy);
  if (!matrix.is2D) return null;
  const left = parseFloat(style.left) || 0, top = parseFloat(style.top) || 0;
  return points.map(point => {
    const moved = matrix.transformPoint(new DOMPoint(point.x, point.y));
    return { x: moved.x + left, y: moved.y + top };
  });
}

/** Two read-only EPUB snapshots; the live document commits exactly once underneath. */
export class ReaderMotion {
  private allowed = true;
  private active: Transition | null = null;
  private readonly strip = new PageStrip();
  private stripKey = '';
  private revision = 0;
  private speed = 1;
  private standby: Standby | null = null;
  private standbyTimer = 0;
  private motionKey = '';
  private surface: HTMLElement | null = null;
  private poolSize = 0;
  private readonly origins = new WeakMap<Document, Document>();
  private readonly paneDocuments = new WeakMap<HTMLDivElement, Document>();
  private readonly poses = poses;
  private completion: Promise<void> = Promise.resolve();
  private geometryOnly = false;
  private geometryTimer = 0;
  private geometryWarmer?: ReaderMotion;
  private geometryHost?: HTMLDivElement;
  private preparation?: { effect: string; spread: boolean; duration: number };
  private readonly warmed = new Set<string>();
  private readonly flipScenes = new Map<string, FlipScene[]>();
  private sceneTimer = 0;
  private preparingScenes = false;
  private sceneRevision = 0;
  private readonly reservoir = new PageReservoir();
  private lastDirection = 1;

  /** Wheel input keeps every page transition, speeding up when more turns are waiting. */
  setSpeed(speed: number) {
    this.speed = speed;
    this.strip.setSpeed(speed);
    for (const animation of new Set([...(this.active?.animations ?? []), ...(this.active?.moving ?? [])]))
      animation.updatePlaybackRate(speed);
  }

  get busy(): boolean { return this.active !== null || this.strip.active; }
  async finished() { await Promise.all([this.strip.finished(), this.completion]); }

  setAllowed(value: boolean) { this.allowed = value; if (!value) this.cancel(); }
  enabled(effect: string) { return this.allowed && effect !== 'none'; }

  /**
   * Called once the live chapter's layout has settled. Slides and covers keep loaded copies of
   * it so in-chapter turns start immediately; `key` changes with chapter, layout or highlights.
   */
  prepare(element: HTMLElement, effect: string, key: string, spread = false, duration = 800) {
    const frame = element.querySelector<HTMLIFrameElement>('#book-frame');
    const size = poolSize(effect, spread);
    const changed = key !== this.motionKey || size !== this.poolSize;
    if (key !== this.motionKey || size !== this.poolSize || effect === 'none' || !this.allowed) this.dropStandby();
    if (changed || effect === 'none' || !this.allowed) this.reservoir.clear();
    this.motionKey = key; this.surface = element; this.poolSize = size;
    this.preparation = this.allowed && effect.startsWith('turn') ? { effect, spread, duration } : undefined;
    if (changed || !this.preparation) {
      this.stopGeometryPreparation();
      this.clearFlipScenes();
    }
    if (this.preparation && effect !== 'turn-fold' && effect !== 'turn-fold-edge') this.scheduleGeometryPreparation();
    if (this.preparation && (effect === 'turn' || effect === 'turn-hard')) this.scheduleFlipScenes();
    if (frame?.contentDocument && this.allowed && effect !== 'none') void preparePageImages(frame.contentDocument);
    if (frame && this.allowed && effect.startsWith('turn')) this.preparePageReserve(frame);
    if (changed && frame && this.allowed && (effect === 'turn-fold' || effect === 'turn-fold-edge')) {
      const width = frame.clientWidth / (spread ? 2 : 1), height = frame.clientHeight;
      void idle().then(() => {
        if (key !== this.motionKey || !this.allowed || !frame.isConnected) return;
        for (const forward of [true, false]) for (const corner of ['top', 'bottom'] as const)
          void planFold({ width, height, spread, forward, corner, edge: effect === 'turn-fold-edge', duration }).frames;
      });
    }
    // In-chapter slides and covers keep their own loaded copies (the strip below).
    if (frame && this.allowed && effect !== 'none' && effect !== 'slide' && effect !== 'cover') this.scheduleStandby();
    if (!frame || !this.allowed || (effect !== 'slide' && effect !== 'cover')) { this.strip.invalidate(); return; }
    if (key !== this.stripKey && !this.strip.active) this.strip.invalidate();
    this.stripKey = key;
    this.strip.prepare(element, frame, key);
  }
  private cleanup(transaction: Transition) {
    if (transaction.cleaned) return;
    transaction.cleaned = true;
    for (const animation of new Set([...transaction.animations, ...(transaction.moving ?? [])])) animation.cancel();
    // Preserve connected iframe documents BEFORE the engine removes its page shells.
    this.recycle(transaction);
    transaction.disposeFlip?.();
    transaction.overlay.remove();
    transaction.frame.style.visibility = transaction.visibility;
    if (this.active === transaction) this.active = null;
    transaction.release?.();
    if (!this.geometryOnly && !transaction.controller.signal.aborted && this.allowed &&
      transaction.key === this.motionKey && transaction.revision === this.revision) {
      this.scheduleGeometryPreparation(); this.scheduleFlipScenes();
      this.preparePageReserve(transaction.frame);
    }
  }

  private preparePageReserve(frame: HTMLIFrameElement): void {
    if (this.geometryOnly || !this.surface || !this.preparation || !this.allowed) return;
    this.reservoir.prepare(this.surface, frame, this.motionKey, this.poolSize + 1,
      (source, parent, signal, shown) => this.snapshot(source, parent, signal, shown), () => this.busy, this.lastDirection);
  }

  private flipSceneKey(effect: string, spread: boolean, direction: number, width: number, height: number) {
    return JSON.stringify([effect, spread, direction < 0 ? -1 : 1, width, height, devicePixelRatio]);
  }

  private clearFlipScenes(): void {
    clearTimeout(this.sceneTimer);
    this.sceneRevision++;
    for (const scenes of this.flipScenes.values()) for (const scene of scenes) {
      scene.flip.destroy();
      scene.buffer.remove();
    }
    this.flipScenes.clear();
  }

  private async createFlipScene(effect: string, spread: boolean, direction: number,
    width: number, height: number, buffer: HTMLDivElement): Promise<FlipScene> {
    const { PageFlip } = await import('./vendor/page-flip/PageFlip.ts');
    const density = effect === 'turn-hard' ? 'hard' : 'soft';
    const copied = !spread && density === 'soft';
    const pageWidth = spread ? width / 2 : width;
    const host = document.createElement('div');
    host.className = 'stpageflip-host stpageflip-buffered'; host.dataset.scene = 'buffer';
    const pages = Array.from({ length: spread ? 4 : copied ? 3 : 2 }, () => {
      const page = document.createElement('div');
      page.className = 'stpageflip-page';
      page.dataset.density = density;
      page.style.width = `${pageWidth}px`;
      page.style.height = `${height}px`;
      return page;
    });
    const forward = direction > 0;
    const unturn = !spread && !forward && density === 'soft';
    const ahead = forward || unturn;
    const startPage = spread ? (forward ? 0 : 2) : ahead ? 0 : 1;
    const flip = new PageFlip(host, {
      width: pageWidth, height, size: 'fixed',
      usePortrait: !spread, autoSize: false, startPage,
      drawShadow: true, maxShadowOpacity: .32, flippingTime: 800,
      showCover: false, useMouseEvents: false, showPageCorners: false,
      mobileScrollSupport: false, clickEventForward: false,
    });
    try {
      buffer.append(host);
      await new Promise<void>((resolve, reject) => {
        flip.on('init', () => resolve());
        try { flip.loadFromHTML(pages); } catch (error) { reject(error); }
      });
      if (flip.getOrientation() !== (spread ? 'landscape' : 'portrait')) throw new Error('无法初始化翻页场景');
      // A resident scene stays laid out but does not run a no-op animation loop until selected.
      flip.getRender().stop();
      return {
        key: this.flipSceneKey(effect, spread, direction, width, height),
        effect, spread, direction, width, height, pageWidth,
        host, buffer, pages, flip,
      };
    } catch (error) {
      flip.destroy();
      throw error;
    }
  }

  private takeFlipScene(effect: string, spread: boolean, direction: number,
    width: number, height: number, overlay: HTMLElement): FlipScene | null {
    const key = this.flipSceneKey(effect, spread, direction, width, height);
    const scenes = this.flipScenes.get(key);
    while (scenes?.length) {
      const scene = scenes.pop()!;
      if (!scene.buffer.isConnected) {
        scene.flip.destroy();
        continue;
      }
      overlay.prepend(scene.host);
      scene.buffer.remove();
      scene.host.classList.remove('stpageflip-buffered');
      scene.host.classList.add('stpageflip-engaged');
      scene.host.dataset.scene = 'active';
      scene.flip.getRender().start();
      return scene;
    }
    if (scenes?.length === 0) this.flipScenes.delete(key);
    return null;
  }

  private scheduleFlipScenes(): void {
    clearTimeout(this.sceneTimer);
    const settings = this.preparation;
    if (this.geometryOnly || !this.allowed || !this.surface ||
      !settings || !['turn', 'turn-hard'].includes(settings.effect)) return;
    // Refill as soon as the previous landing has released the GPU; a wheel queue resumes in about
    // one paint, so a 250 ms idle delay would miss the next turn.
    this.sceneTimer = window.setTimeout(() => { void this.prepareFlipScenes(); }, 50);
  }

  private async prepareFlipScenes(): Promise<void> {
    const surface = this.surface, settings = this.preparation;
    if (this.preparingScenes || !surface || !settings || this.active ||
      !this.allowed || !['turn', 'turn-hard'].includes(settings.effect)) return;
    this.preparingScenes = true;
    const revision = this.sceneRevision;
    try {
      const width = surface.clientWidth, height = surface.clientHeight;
      // One scene plays while the second is ready for the next turn in the same direction;
      // one scene in the opposite direction covers an immediate reversal.
      for (const [direction, wanted] of [[this.lastDirection, 2], [-this.lastDirection, 1]] as const) {
        const key = this.flipSceneKey(settings.effect, settings.spread, direction, width, height);
        const scenes = this.flipScenes.get(key) ?? [];
        this.flipScenes.set(key, scenes);
        while (scenes.length < wanted) {
          await idle();
          if (revision !== this.sceneRevision || this.active || !this.allowed ||
            !this.preparation || this.preparation.effect !== settings.effect ||
            this.preparation.spread !== settings.spread || !surface.isConnected) return;
          const buffer = document.createElement('div');
          buffer.className = 'flip-scene-buffer';
          buffer.style.cssText = `position:absolute;inset:0;width:${width}px;height:${height}px;` +
            'overflow:hidden;opacity:0;pointer-events:none;contain:strict;z-index:-2';
          buffer.setAttribute('aria-hidden', 'true');
          surface.append(buffer);
          try {
            const scene = await this.createFlipScene(settings.effect, settings.spread,
              direction, width, height, buffer);
            if (revision !== this.sceneRevision || this.active || !this.allowed ||
              !this.preparation || this.preparation.effect !== settings.effect ||
              this.preparation.spread !== settings.spread) {
              scene.flip.destroy(); buffer.remove(); return;
            }
            scenes.push(scene);
          } catch {
            buffer.remove();
            // A failed scene construction is deterministic for this environment. Stop rather
            // than spinning through idle callbacks forever; a later turn can still use the cold
            // fallback and a settings or viewport change will retry the buffer.
            break;
          }
        }
      }
    } finally {
      this.preparingScenes = false;
    }
  }

  private stopGeometryPreparation(): void {
    clearTimeout(this.geometryTimer);
    this.geometryWarmer?.cancel(); this.geometryWarmer = undefined;
    this.geometryHost?.remove(); this.geometryHost = undefined;
  }

  private scheduleGeometryPreparation(): void {
    clearTimeout(this.geometryTimer);
    if (this.geometryOnly || !this.preparation || !['turn', 'turn-hard'].includes(this.preparation.effect)) return;
    this.geometryTimer = window.setTimeout(() => { void this.prepareGeometry(); }, 100);
  }

  /** Pre-record all four click-turn recipes on blank documents, never scrolling the live book. */
  private async prepareGeometry(): Promise<void> {
    const surface = this.surface, settings = this.preparation;
    if (!surface || !settings || this.busy || this.geometryHost || !surface.isConnected) return;
    const width = surface.clientWidth, height = surface.clientHeight;
    const key = JSON.stringify([width, height, settings, devicePixelRatio]);
    if (this.warmed.has(key)) return;
    const host = document.createElement('div');
    host.style.cssText = `position:absolute;inset:0;opacity:0;pointer-events:none;overflow:hidden;`;
    host.setAttribute('aria-hidden', 'true'); surface.append(host); this.geometryHost = host;
    // Shadow isolation keeps these invisible engine shells out of reader queries and observers.
    const shadow = host.attachShadow({ mode: 'closed' });
    const warmer = new ReaderMotion(); warmer.geometryOnly = true; this.geometryWarmer = warmer;
    try {
      await import('./vendor/page-flip/PageFlip.ts');
      if (this.geometryHost !== host) return;
      for (const sheet of document.styleSheets) {
        if (sheet.href) {
          const link = document.createElement('link'); link.rel = 'stylesheet'; link.href = sheet.href; shadow.append(link);
          await new Promise<void>(resolve => { link.onload = () => resolve(); link.onerror = () => resolve(); });
        } else {
          const style = document.createElement('style');
          try { style.textContent = [...sheet.cssRules].map(rule => rule.cssText).join('\n'); } catch { continue; }
          shadow.append(style);
        }
      }
      if (this.geometryHost !== host) return;
      const stage = document.createElement('div'); stage.className = 'page-surface';
      stage.style.cssText = `position:relative;width:${width}px;height:${height}px;max-width:none`;
      const frame = document.createElement('iframe'); frame.id = 'book-frame';
      frame.setAttribute('sandbox', 'allow-same-origin'); frame.style.cssText = 'width:100%;height:100%;border:0';
      stage.append(frame); shadow.append(stage);
      await new Promise<void>(resolve => {
        frame.onload = () => resolve();
        frame.srcdoc = `<style>html{overflow:hidden}body{margin:0;width:${width * 3}px;height:${height}px}</style>`;
      });
      for (const direction of [1, -1]) for (const corner of ['top', 'bottom'] as const) {
        await idle();
        if (this.geometryHost !== host || this.busy || !host.isConnected) return;
        frame.contentWindow!.scrollTo(direction > 0 ? 0 : width, 0);
        await warmer.change(stage, settings.effect, settings.duration, direction,
          () => frame.contentWindow!.scrollTo(direction > 0 ? width : 0, 0), false, corner, settings.spread);
      }
      this.warmed.add(key);
    } catch { /* Preparation is optional; foreground turns retain their normal fallback. */ }
    finally {
      warmer.cancel(); host.remove();
      if (this.geometryHost === host) { this.geometryHost = undefined; this.geometryWarmer = undefined; }
    }
  }

  private recycle(transaction: Transition): void {
    const doc = transaction.frame.contentDocument;
    if (!('moveBefore' in Element.prototype) || !this.allowed || !this.poolSize || !doc ||
      transaction.key !== this.motionKey || transaction.revision !== this.revision ||
      !transaction.frame.isConnected || !this.surface || this.standby) return;
    const overlay = document.createElement('div');
    overlay.className = 'page-motion-standby'; overlay.setAttribute('aria-hidden', 'true');
    overlay.style.opacity = '0';
    this.surface.append(overlay);
    const recovered: HTMLDivElement[] = [];
    for (const pane of transaction.overlay.querySelectorAll<HTMLDivElement>('.motion-page')) {
      if (this.paneDocuments.get(pane) !== doc) continue;
      try {
        const source = pane.querySelector('iframe')!.contentWindow!;
        const x = source.scrollX, y = source.scrollY;
        if (recovered.length >= this.poolSize + 1 && this.reservoir.matches(doc, this.motionKey)) {
          this.reservoir.retain(pane, x, y);
          continue;
        }
        overlay.moveBefore(pane, null);
        pane.style.cssText = 'visibility: hidden';
        pane.querySelector('iframe')!.style.cssText = '';
        recovered.push(pane);
      } catch { /* Older WebView2 builds use the existing snapshot fallback. */ }
    }
    if (!recovered.length) { overlay.remove(); return; }
    const view = transaction.frame.contentWindow!;
    // The next turn's cover is shown at once. Prefer the copy already at the page on show (the
    // one that just landed): another copy scrolled there inside this invisible overlay kept
    // showing its previous page for a frame or two once shown, when a picture in it had its own
    // compositor layer, so the page left behind flashed at the start of the next turn.
    const at = recovered.findIndex(candidate => {
      const window = candidate.querySelector('iframe')!.contentWindow!;
      return Math.abs(window.scrollX - view.scrollX) < .5 && Math.abs(window.scrollY - view.scrollY) < .5;
    });
    const pane = recovered.splice(Math.max(0, at), 1)[0];
    pane.querySelector('iframe')!.contentWindow!.scrollTo(view.scrollX, view.scrollY);
    pane.style.visibility = 'visible';
    this.standby = { key: this.motionKey, revision: this.revision, doc, x: view.scrollX, y: view.scrollY,
      overlay, controller: new AbortController(), pane, pool: recovered };
  }
  /**
   * Every transition first covers the live page with a copy of it, and loading that copy (the whole
   * chapter again, its images decoded) was most of the pause between a click and the page moving.
   * Once the page has settled, a copy of it is loaded in the background into an invisible overlay;
   * the next transition takes it over if the page has not changed since.
   */
  private scheduleStandby() {
    clearTimeout(this.standbyTimer);
    this.standbyTimer = window.setTimeout(() => this.buildStandby(), 150);
  }
  private buildStandby() {
    const surface = this.surface, frame = surface?.querySelector<HTMLIFrameElement>('#book-frame');
    if (!surface || !frame || !this.allowed || this.active || !frame.isConnected) return;
    const view = frame.contentWindow, doc = frame.contentDocument;
    if (!view || !doc?.body) return;
    const current = this.standby;
    if (current && current.key === this.motionKey && current.revision === this.revision && current.doc === doc) {
      this.fillStandby(current, frame);
      return;
    }
    this.dropStandby();
    const overlay = document.createElement('div');
    overlay.className = 'page-motion-standby'; overlay.setAttribute('aria-hidden', 'true');
    // Invisible but laid out: hidden visibility would not hold, the loaded pane opts back in.
    overlay.style.opacity = '0';
    surface.append(overlay);
    const standby: Standby = { key: this.motionKey, revision: this.revision, doc, x: view.scrollX, y: view.scrollY,
      overlay, controller: new AbortController(), pane: null, pool: [] };
    this.standby = standby;
    this.fillStandby(standby, frame);
  }

  private fillStandby(standby: Standby, frame: HTMLIFrameElement): void {
    if (standby.filling) return;
    standby.filling = true;
    const signal = standby.controller.signal, size = this.poolSize;
    // The covering copy first; the rest one at a time when the reader is idle. A turn takes whatever
    // is ready and loads the remainder itself.
    void (async () => {
      if (!standby.pane) standby.pane = await this.snapshot(frame, standby.overlay, signal);
      while (standby.pool.length < size && this.standby === standby) {
        await idle();
        if (this.standby !== standby) return;
        const pane = await this.snapshot(frame, standby.overlay, signal, false);
        standby.pool.push(pane);
      }
    })().catch(() => { if (this.standby === standby) this.dropStandby(); })
      .finally(() => { standby.filling = false; });
  }
  /** The ready copy, if it still shows exactly what the live frame does; it then belongs to the caller. */
  private takeStandby(frame: HTMLIFrameElement): Standby | null {
    const standby = this.standby, view = frame.contentWindow;
    const fresh = standby?.pane && view && standby.key === this.motionKey && standby.revision === this.revision &&
      standby.doc === frame.contentDocument;
    if (!fresh) { this.dropStandby(); return null; }
    // Stop only pending background loads; already loaded frames keep their documents.
    standby.controller.abort();
    standby.pane!.querySelector('iframe')!.contentWindow!.scrollTo(view!.scrollX, view!.scrollY);
    standby.x = view!.scrollX; standby.y = view!.scrollY;
    this.standby = null;
    return standby;
  }
  private dropStandby() {
    clearTimeout(this.standbyTimer);
    this.standby?.controller.abort();
    this.standby?.overlay.remove();
    this.standby = null;
  }
  /**
   * Puts a copy of source (the live frame, or the snapshot of the page turned from) into parent.
   * Within a chapter every copy is of the same document at another scroll position, so a ready copy
   * from the pool is moved there and scrolled, instead of loading the chapter again. moveBefore keeps
   * the moved frame's document; appending would reload it. Otherwise it loads a fresh snapshot.
   * A copy that must wait for its moment (`shown` false) stays hidden: a turn awaits all its copies,
   * and one shown at once (a ready copy) showed for as long as the others took to load.
   */
  private async place(transaction: Transition, source: HTMLIFrameElement, parent: HTMLElement, signal: AbortSignal,
    shown = true) {
    const pool = transaction.pool, from = source.contentWindow;
    // The live frame qualifies only if the turn stayed in the chapter the copies were made of.
    const same = source !== transaction.frame || source.contentDocument === pool?.doc;
    const origin = source.contentDocument && (this.origins.get(source.contentDocument) ?? source.contentDocument);
    const reserved = origin && this.reservoir.matches(origin, this.motionKey) && from
      ? this.reservoir.take(from.scrollX, from.scrollY) : undefined;
    const matched = pool?.panes.findIndex(pane => {
      const view = pane.querySelector('iframe')!.contentWindow!;
      return from && Math.abs(view.scrollX - from.scrollX) < .5 && Math.abs(view.scrollY - from.scrollY) < .5;
    }) ?? -1;
    const pane = reserved || (same && from && 'moveBefore' in Element.prototype
      ? matched >= 0 ? pool!.panes.splice(matched, 1)[0] : pool?.panes.pop() : undefined);
    if (pane) {
      try {
        pane.style.visibility = shown ? 'visible' : 'hidden';
        // Scroll while the copy is still laid out where it was made. A page shell StPageFlip has not
        // shown yet is display: none, and a frame without layout ignores scrollTo: the copy kept the
        // page it was made of, so turning back to a chapter's first page showed the page being left
        // under the turning sheet until it landed.
        pane.querySelector('iframe')!.contentWindow!.scrollTo(from!.scrollX, from!.scrollY);
        parent.moveBefore(pane, null);
        transaction.timing.record.poolHits++;
        if (reserved) transaction.timing.record.positionCacheHits++;
        return pane;
      } catch { pane.remove(); }
    }
    transaction.timing.record.snapshots++;
    return this.snapshot(source, parent, signal, shown);
  }
  cancel(preservePages = false) {
    if (!this.geometryOnly) this.stopGeometryPreparation();
    if (preservePages) this.reservoir.stop(); else this.reservoir.clear();
    if (!preservePages) this.clearFlipScenes();
    this.dropStandby();
    this.revision++;
    this.strip.reset();
    if (this.active) {
      this.active.controller.abort();
      this.cleanup(this.active);
    }
  }
  private snapshot(source: HTMLIFrameElement, parent: HTMLElement, signal: AbortSignal, shown = true): Promise<HTMLDivElement> {
    const doc = source.contentDocument;
    if (!doc?.body) return Promise.reject(new DOMException('No page to capture', 'SnapshotError'));
    const html = '<!doctype html>' + doc.documentElement.outerHTML;
    const x = doc.defaultView!.scrollX, y = doc.defaultView!.scrollY;
    const pane = document.createElement('div'); pane.className = 'motion-page'; pane.style.visibility = 'hidden';
    const frame = document.createElement('iframe');
    // Sandboxed as the page it copies: a chapter's copies run no scripts, as the chapter does not. The
    // PDF turn stage (pdf-view.ts) is not sandboxed: WebView2 never shows what is drawn into a canvas
    // in a sandboxed frame, so its copies would turn blank sheets.
    const sandbox = source.getAttribute('sandbox');
    if (sandbox !== null) frame.setAttribute('sandbox', sandbox);
    frame.setAttribute('aria-hidden', 'true'); frame.tabIndex = -1;
    pane.append(frame);
    return new Promise((resolve, reject) => {
      let settled = false;
      const finish = (error?: Error) => {
        if (settled) return;
        settled = true; clearTimeout(timer); signal.removeEventListener('abort', abort);
        frame.onload = null; frame.onerror = null;
        if (error) { pane.remove(); reject(error); }
        else {
          this.paneDocuments.set(pane, this.origins.get(doc) ?? doc);
          if (shown) pane.style.visibility = 'visible'; resolve(pane);
        }
      };
      const abort = () => finish(new DOMException('Animation canceled', 'AbortError'));
      const timer = setTimeout(() => finish(new DOMException('Page snapshot timed out', 'SnapshotError')), 15000);
      signal.addEventListener('abort', abort, { once: true });
      frame.onerror = () => finish(new DOMException('Page snapshot failed', 'SnapshotError'));
      frame.onload = async () => {
        const target = frame.contentDocument;
        if (!target) return finish(new DOMException('Page snapshot failed', 'SnapshotError'));
        this.origins.set(target, this.origins.get(doc) ?? doc);
        try {
          await target.fonts.ready;
          target.defaultView!.scrollTo(x, y);
          await preparePageImages(target, signal, true, true);
          if (signal.aborted) return abort();
          target.defaultView!.scrollTo(x, y);
          copyHighlights(doc, target);
          copyCanvases(doc, target);
          requestAnimationFrame(() => finish());
        } catch { finish(new DOMException('Page snapshot failed', 'SnapshotError')); }
      };
      frame.srcdoc = html;
      parent.append(pane);
      if (signal.aborted) abort();
    });
  }

  private async turnPage(transaction: Transition, oldPage: HTMLDivElement,
    effect: string, duration: number, direction: number, corner: 'top' | 'bottom', spread = false) {
    const { overlay, controller } = transaction;
    const signal = controller.signal;
    const width = overlay.clientWidth;
    let scene = this.takeFlipScene(effect, spread, direction, width, overlay.clientHeight, overlay);
    if (scene) transaction.timing.record.sceneHits++;
    else {
      // Keep the browser-only engine out of Node-side tests and non-turn loads. A cold fallback
      // remains available while the idle scene buffers are still being constructed.
      const buffer = document.createElement('div');
      buffer.className = 'flip-scene-active';
      buffer.style.cssText = `position:absolute;inset:0;width:${width}px;height:${overlay.clientHeight}px;` +
        'overflow:hidden;contain:strict';
      overlay.prepend(buffer);
      scene = await this.createFlipScene(effect, spread, direction, width, overlay.clientHeight, buffer);
      scene.host.classList.remove('stpageflip-buffered');
      scene.host.classList.add('stpageflip-engaged');
      scene.host.dataset.scene = 'active';
    }
    const aborted = () => new DOMException('Page turn canceled', 'AbortError');
    if (signal.aborted) {
      scene.flip.destroy(); scene.buffer.remove();
      throw aborted();
    }
    const { host, pages, flip, pageWidth } = scene;
    transaction.disposeFlip = () => flip.destroy();
    const forward = direction > 0;
    const density = effect === 'turn-hard' ? 'hard' : 'soft';
    // In single-page mode StPageFlip turns back by sliding a flat sheet in from the
    // hidden left half. A real previous page instead uncurls from the edge, which
    // is a forward curl played backwards: previous page -> current page, reversed.
    // A two-page spread uses StPageFlip's own landscape book, which already turns both ways.
    const unturn = !spread && !forward && density === 'soft';
    const ahead = forward || unturn;
    const startPage = flip.getCurrentPageIndex();
    host.dataset.layout = spread ? 'double' : 'single';
    host.dataset.density = density;
    host.dataset.corner = corner;
    host.dataset.direction = forward ? 'forward' : 'backward';
    flip.getSettings().flippingTime = duration;
    // Only a single-page soft curl needs a separate copy of the curling page for its flap.
    const copied = !spread && density === 'soft';
    host.dataset.orientation = flip.getOrientation() ?? '';
    // Single: [resting page, page revealed under the curl, copy of the resting page for the flap].
    // Spread: book order, so a backward turn starts on the second spread and flips back.
    // The new page is copied straight from the live frame, which already shows it; the old one only
    // survives in its snapshot.
    const old = oldPage.querySelector('iframe')!, live = transaction.frame;
    const sources = spread ? (forward ? [old, old, live, live] : [live, live, old, old])
      : (forward ? [old, live, old] : [live, old, live]).slice(0, pages.length);
    // Load snapshots after StPageFlip has reparented the shells: moving an iframe resets its document.
    // The destination as it will look landed, laid flat over the engine and shown when it lands.
    const [landing, ...panes] = await Promise.all([this.place(transaction, live, overlay, signal, false),
      ...pages.map((page, index) => this.place(transaction, sources[index], page, signal))]);
    transaction.timing.stage('snapshotsReady');
    landing.style.visibility = 'hidden'; landing.style.zIndex = '2';
    if (signal.aborted) throw aborted();
    // Each half of a spread shows the whole spread snapshot, cropped by its half-width shell.
    if (spread) panes.forEach((pane, index) => {
      pane.style.right = 'auto';
      pane.style.width = `${width}px`;
      pane.style.left = index % 2 ? `${-pageWidth}px` : '0';
    });
    for (let index = 0; index < pages.length; index++) {
      const page = flip.getPage(index);
      page.setDensity(density);
      page.setDrawingDensity(density);
    }
    // StPageFlip shows the resting item with an inline display rule. Keep each
    // snapshot document at the real page viewport while hidden items are laid out.
    for (const frame of host.querySelectorAll<HTMLIFrameElement>('.motion-page iframe')) {
      // PageFlip temporarily collapses inactive page shells while it changes
      // spreads. Keep each captured document at the real viewport size so its
      // layout and horizontal scroll offset remain stable during the turn.
      frame.style.width = `${overlay.clientWidth}px`;
      frame.style.height = `${overlay.clientHeight}px`;
      frame.style.visibility = 'visible';
      frame.contentWindow?.dispatchEvent(new Event('resize'));
    }
    host.dataset.pageCount = String(flip.getPageCount());
    // Pages that will move (all but the resting page or spread at startPage) get their
    // own compositor layer now, while the old snapshot still covers the engine, so it is
    // rasterized before the first frame. Otherwise each one is promoted (and its page-sized
    // snapshot rasterized, ~25 ms in WebView2) mid-turn, or repainted on every frame,
    // dropping frames. The resting pages stay in the root layer and keep ClearType text.
    // StPageFlip rewrites each page's cssText as it draws, so drawFrame reapplies the hint.
    const resting = spread ? (forward ? [0, 1] : [2, 3]) : [startPage];
    const moving = [...host.querySelectorAll<HTMLElement>('.stf__item')].filter((_, index) => !resting.includes(index));
    const promote = () => { for (const item of moving) item.style.willChange = 'transform'; };
    promote();
    // Portrait soft flips normally clone a page synchronously. A ready copy preserves
    // the actual column offset, fonts and highlights instead of flashing a fresh iframe.
    // A hard page must keep the library's own copy (the page itself): a separate
    // copy swings back flat over the single visible page and then snaps away.
    if (copied) flip.getPage(0).newTemporaryCopy = () => flip.getPage(2);
    // StPageFlip picks frames by elapsed time and ends as soon as it passes the
    // last one, so the landing pose is never painted. A backward sheet then jumps
    // the last ~40px when the live page returns. Hold the final pose briefly.
    const render = flip.getRender();
    let landingShadowOpacity = 1;
    // A soft spread lands a fraction of a pixel short of the spine (see startAnimation): the page
    // being turned still stood there as a hairline, a white line down the middle when that page was
    // an illustration on a dark theme. The flat copy of the destination covers it from the moment the
    // sheet rests (see reveal). It used to fade out instead, and its opacity animation took that page
    // off ClearType for the whole turn: the page on show thinned as soon as a turn started.
    // The spine copy that covered the old snapshot stays above the engine (change gives it z-index 6),
    // as the live spine is above the page, and above the flat copy that ends the turn.
    const spine = overlay.querySelector<HTMLElement>(':scope > .stpageflip-spine');
    // Each sample the engine records for the compositor (see startAnimation): every page's outline,
    // to find when the sheet rests, and the part of the destination the turn has uncovered.
    let recording: { parts: Part[]; reveal: Point[] | null }[] | null = null;
    const bottomZ = String(flip.getSettings().startZIndex + 3);
    // The engine records each frame's styles for the compositor; the spine fade is one of them.
    if (spine) render.track(spine);
    // StPageFlip positions pages and shadows with 3D transforms even when nothing
    // is rotated. Any 3D layer under a page drops its text from ClearType to
    // grayscale, so it thins as the turn starts and sharpens again when the live
    // page returns. Keep everything 2D except a page that is visibly turning.
    const drawFrame = render.drawFrame.bind(render);
    render.drawFrame = () => {
      drawFrame();
      promote();
      for (const item of host.querySelectorAll<HTMLElement>('.stf__item')) {
        const pose = /^translate3d\((\S+)px, (\S+)px, 0px\)(?: rotate\((\S+)rad\)| rotateY\((\S+)deg\))?$/
          .exec(item.style.transform);
        if (!pose) continue;
        // Tilts this small are invisible but still cost ClearType.
        const hinge = Number(pose[4] ?? 0) % 360;
        if (Math.abs(Number(pose[3] ?? 0)) > 1e-3 || Math.min(Math.abs(hinge), 360 - Math.abs(hinge)) > .5) continue;
        let x = Number(pose[1]), y = Number(pose[2]);
        // The landing pose stops a fraction of a pixel short; settle it on the page.
        if (Math.abs(x) < 1.5 && Math.abs(y) < 1.5) x = y = 0;
        item.style.transform = `translate(${x}px, ${y}px)`;
        // A hidden backface also forces a layer; a page facing forward does not need it.
        item.style.backfaceVisibility = 'visible';
      }
      // Shadows only ever mirror (rotateY 180deg) around their own edge.
      for (const shadow of host.querySelectorAll<HTMLElement>(
        '.stf__outerShadow, .stf__innerShadow, .stf__hardShadow, .stf__hardInnerShadow')) {
        if (spread && density === 'soft') shadow.style.opacity = String(landingShadowOpacity);
        shadow.style.transform = shadow.style.transform
          .replace(/translate3d\((\S+), (\S+), 0px\)/, 'translate($1, $2)').replace('rotateY(180deg)', 'scaleX(-1)');
      }
      if (recording) {
        const items = [...host.querySelectorAll<HTMLElement>('.stf__item')];
        // The page the turn uncovers (StPageFlip's bottom page) lies flat; the flat copy may stand in
        // for it only where it shows the destination. An uncurl uncovers the page being left.
        const bottom = items.find(item => item.style.zIndex === bottomZ && item.style.display !== 'none');
        const uncovers = bottom && sources[pages.indexOf(bottom as HTMLDivElement)] === live;
        recording.push({
          parts: items.map(item => ({ outline: itemOutline(item),
            style: `${item.style.display}|${item.style.transform}|${item.style.clipPath}` })),
          reveal: uncovers ? itemOutline(bottom) : null,
        });
      }
    };
    // The flat copy of the destination (see revealFrames), placed among the engine's pages: in its
    // block, just above the bottom page (same z-index, later in the block) and below the sheet.
    const block = host.querySelector<HTMLElement>('.stf__block');
    let revealing: Animation | null = null;
    const reveal = (samples: NonNullable<typeof recording>, total: number) => {
      if (!block || !('moveBefore' in Element.prototype)) return;
      try { block.moveBefore(landing, null); } catch { return; }
      // Laid exactly over the live page, whatever box the pages are positioned in.
      landing.style.left = landing.style.top = '0';
      landing.style.width = `${overlay.clientWidth}px`; landing.style.height = `${overlay.clientHeight}px`;
      landing.style.right = landing.style.bottom = 'auto';
      const at = landing.getBoundingClientRect(), origin = overlay.getBoundingClientRect();
      const dx = at.left - origin.left - overlay.clientLeft, dy = at.top - origin.top - overlay.clientTop;
      landing.style.left = `${-dx}px`; landing.style.top = `${-dy}px`;
      const shapes = samples.map(sample => sample.reveal?.map(point => ({ x: point.x + dx, y: point.y + dy })) ?? null);
      revealing = landing.animate(revealFrames(shapes, restIndex(samples.map(sample => sample.parts)),
        { width: overlay.clientWidth, height: overlay.clientHeight }, Number(bottomZ), 6),
      { duration: total, easing: 'linear', fill: 'both' });
      landing.style.visibility = 'visible';
    };
    const dispose = transaction.disposeFlip;
    transaction.disposeFlip = () => { revealing?.cancel(); dispose?.(); };
    const startAnimation = render.startAnimation.bind(render);
    let first: (() => void) | undefined;
    render.startAnimation = (frames, time, done) => {
      if (spread && density === 'soft') {
        // StPageFlip's exact edge endpoint degenerates its line intersections and
        // leaves the previous valid curl on screen. Land just inside the edge;
        // the flat-pose normalization above then aligns it with the live spread.
        const { pageWidth, height } = render.getRect();
        const margin = height / 10, inset = .1;
        const flipper = flip.getFlipController();
        frames = frames.map((_, index) => {
          const t = index / Math.max(1, frames.length - 1);
          return () => {
            const edge = margin + (inset - margin) * t;
            const x = pageWidth - margin + (inset - 2 * pageWidth + margin) * t;
            flipper.do({ x, y: corner === 'bottom' ? height - edge : edge });
            // The inner gradient has fixed opacity stops even when the library's
            // shadow strength reaches zero. Fade the whole shadow before cleanup.
            landingShadowOpacity = Math.min(1, (1 - t) / .1);
            // The soft flap slides over the spine instead of hinging on it. The crease
            // fades as the flap's free corner (x, relative to the spine) closes in, stays
            // hidden under it, and returns as the sheet settles, so it never pops.
            if (spine) spine.style.opacity = String(Math.max(0, Math.min(1, Math.max(x / SPINE_FADE, (t - .9) / .1))));
          };
        });
      }
      if (unturn) {
        // Retrace the library's forward path backwards. Its corner is held height/10
        // inside the page, which tilts the fold toward the chosen corner; a corner
        // sliding along the edge would fold straight down for top and bottom alike.
        // A last short leg settles the lifted corner onto the page instead of snapping.
        const { pageWidth, height } = render.getRect();
        const bottom = corner === 'bottom', margin = height / 10;
        const edge = (inset: number) => bottom ? height - inset : inset;
        // The fold calculation rejects points exactly on the page edge; such a frame
        // draws nothing and lets the resting previous page flash through.
        const path = [{ x: 1 - pageWidth, y: edge(1) }, { x: pageWidth - margin, y: edge(margin) },
          { x: pageWidth - 1, y: edge(1) }];
        const legs = [Math.hypot(path[1].x - path[0].x, path[1].y - path[0].y),
          Math.hypot(path[2].x - path[1].x, path[2].y - path[1].y)];
        const flipper = flip.getFlipController();
        frames = frames.map((_, index) => {
          let distance = index / Math.max(1, frames.length - 1) * (legs[0] + legs[1]);
          const leg = distance <= legs[0] ? 0 : 1;
          if (leg) distance -= legs[0];
          const t = legs[leg] ? distance / legs[leg] : 1;
          const point = { x: path[leg].x + (path[leg + 1].x - path[leg].x) * t,
            y: path[leg].y + (path[leg + 1].y - path[leg].y) * t };
          return () => flipper.do(point);
        });
      }
      ({ frames, time } = settle(frames, time));
      first = frames[0];
      const hold = Math.ceil(frames.length * 34 / Math.max(time, 1));
      // The flat copy covers the held pose (see reveal), so it is no longer seen through the layers.
      const pose = frames.at(-1)!, total = time * (frames.length + hold) / frames.length;
      // Geometry only: no chapter contents, theme or DOM references are cached. Duration is part
      // of the key because it determines the original engine's exact sample count and pace.
      const cacheKey = JSON.stringify([width, overlay.clientHeight, effect, forward, corner, spread,
        devicePixelRatio, total, frames.length, hold]);
      render.setPlaybackCacheKey(cacheKey, this.poses.has(cacheKey));
      // The engine draws every sample it plays in this call (Render.playOnCompositor), in order.
      recording = [];
      try {
        startAnimation([...frames.slice(0, -1), pose, ...Array(hold).fill(pose)], total, done);
      } finally {
        const samples = recording;
        recording = null;
        const cached = render.playbackCacheHit ? this.poses.get(cacheKey) : undefined;
        if (!render.playbackCacheHit && render.getAnimations().length) {
          this.poses.set(cacheKey, samples);
        }
        transaction.timing.record.keyframesCached = render.playbackCacheHit;
        transaction.timing.stage('keyframesReady');
        // Only a compositor playback runs on the same timeline as the copy's animation.
        const showing = cached ?? samples;
        if (render.getAnimations().length && showing.length > 1) reveal(showing, total);
      }
    };
    await new Promise(resolve => requestAnimationFrame(resolve));
    if (signal.aborted) throw aborted();
    await new Promise<void>((resolve, reject) => {
      const onAbort = () => finish(aborted());
      const timer = setTimeout(() => finish(new Error('翻页动画超时')), Math.max(2500, duration * 4));
      const finish = (error?: Error) => {
        clearTimeout(timer);
        signal.removeEventListener('abort', onAbort);
        flip.off('changeState');
        if (error) reject(error); else resolve();
      };
      signal.addEventListener('abort', onAbort, { once: true });
      flip.on('changeState', event => {
        host.dataset.state = String(event.data);
        if (event.data !== 'read') return;
        // The flip has landed and the engine's last frame shows the landing pose. Stop drawing:
        // its next frame would show the book's resting spread, which after an uncurl (a forward
        // flip replayed backwards) is the page being left. That page then showed through the
        // landing fade, flashing the old page after every backward single-page turn.
        render.stop();
        finish();
      });
      if (ahead) flip.flipNext(corner); else flip.flipPrev(corner);
      // The resting spread of an uncurl is the previous page. Pose the fully turned
      // first frame now so the paint that reveals the engine still shows the old page.
      if (unturn) { first?.(); render.drawFrame(); }
      // A newly created cut window is a new compositor surface, even with cached keyframes.
      // Pause at the first pose until decoded pictures and those surfaces have been prepared.
      const moving = [...render.getAnimations(), ...revealing ? [revealing] : []];
      if (moving.length) {
        host.dataset.state = 'preparing';
        void this.startPrepared(transaction, oldPage, moving, spread).then(() => {
          if (!signal.aborted && !transaction.cleaned) host.dataset.state = 'flipping';
        }).catch(error => finish(error));
      } else {
        oldPage.style.visibility = 'hidden'; oldPage.style.display = 'none';
        transaction.timing.stage('animationScheduled');
      }
      if (signal.aborted) onAbort();
    });
    // The landed pages still sit in the engine's layers, resampled and soft. The flat copy of the
    // destination already covers them from the sheet's rest (see reveal); without a compositor
    // playback it takes their place now. The spine copy stays above it, as the live spine is above
    // the page.
    // Set by reveal, inside the engine's call; the compiler cannot see that.
    const revealed = revealing as Animation | null;
    if (revealed) {
      revealed.cancel();
      landing.style.clipPath = 'none';
      landing.style.zIndex = '6';
    } else {
      landing.style.visibility = 'visible';
      host.style.display = 'none';
    }
    this.land(transaction);
  }

  /**
   * Landing: the turned pages are compositor layers, whose text Chromium draws in grayscale,
   * while the live page underneath has ClearType. Show the live page and fade the landed
   * sheet out over it, so the text eases into ClearType instead of jumping in stroke weight.
   */
  private land(transaction: Transition) {
    transaction.timing.stage('landed');
    transaction.frame.style.visibility = transaction.visibility;
    const fade = transaction.overlay.animate([{ opacity: 1 }, { opacity: 0 }], { duration: LANDING_FADE, easing: 'ease-out', fill: 'forwards' });
    fade.updatePlaybackRate(this.speed);
    transaction.animations.push(fade);
  }

  /** Prime the real layer tree under an opaque old-page cover, without advancing visible time. */
  private async startPrepared(transaction: Transition, cover: HTMLDivElement, animations: Animation[], spread: boolean, hideCover = true): Promise<void> {
    const { overlay, controller, timing } = transaction;
    transaction.moving = animations;
    if (this.geometryOnly) {
      for (const animation of animations) animation.finish();
      return;
    }
    overlay.dataset.playback = 'preparing';
    for (const animation of animations) { animation.pause(); animation.currentTime = 0; }
    const priorZ = cover.style.zIndex;
    const priorVisibility = cover.style.visibility, priorDisplay = cover.style.display;
    cover.style.zIndex = '100'; cover.style.visibility = 'visible';
    const spine = spread ? document.createElement('div') : null;
    if (spine) { spine.className = 'stpageflip-spine'; cover.append(spine); }
    try {
      const docs = new Set([...overlay.querySelectorAll('iframe')]
        .filter(frame => frame.closest<HTMLElement>('.motion-page')?.style.visibility !== 'hidden')
        .map(frame => frame.contentDocument).filter(doc => !!doc));
      const ready = await Promise.all([...docs].map(doc => preparePageImages(doc, controller.signal, true)));
      timing.record.decodedImages = ready.reduce((count, entry) => count + entry.images, 0);
      timing.record.imageLayers = ready.reduce((count, entry) => count + entry.promoted, 0);
      timing.stage('imagesReady');
      // Photograph and shadow layers must be exposed to the middle of the fold before visible
      // playback, rather than uploading/rasterizing their newly uncovered tiles mid-animation.
      for (const progress of [.5, 0]) {
        for (const animation of animations) animation.currentTime = Number(animation.effect!.getTiming().duration) * progress;
        if (!document.hidden) await new Promise<void>(resolve => requestAnimationFrame(() => requestAnimationFrame(() => resolve())));
        if (controller.signal.aborted || transaction.cleaned) throw new DOMException('Page preparation cancelled', 'AbortError');
      }
      timing.stage('layersReady');
      cover.style.visibility = hideCover ? 'hidden' : priorVisibility;
      cover.style.display = hideCover ? 'none' : priorDisplay;
      const start = document.timeline.currentTime;
      for (const animation of animations) {
        animation.updatePlaybackRate(this.speed);
        animation.play();
        animation.startTime = start;
      }
      overlay.dataset.playback = 'playing';
      timing.stage('animationScheduled');
      requestAnimationFrame(() => { if (!controller.signal.aborted) timing.stage('firstAnimationFrame'); });
    } finally { cover.style.zIndex = priorZ; spine?.remove(); }
  }

  /**
   * grabfold's fold (web/fold-turn.ts): the sheet folds along the perpendicular bisector of where
   * it was taken and where it is, and its other face is carried over the crease. The sheet's face
   * stays where it is, at the bottom. The page the fold uncovers and the folded face are each seen
   * through a window that turns with the crease (see fold-turn.ts), so both are fresh copies made
   * inside their windows: moving an iframe resets its document.
   * Single page: forward folds the page off over its left edge onto a blank back; backward
   * brings the previous page in over the spine and lays it flat, the fold run backwards.
   * Spread: the turning half carries a copy of the facing page it lands as. A corner turn takes the
   * sheet by the corner the pointer is nearest; an edge turn (`edge`) by the middle of its free edge.
   */
  private async foldPage(transaction: Transition, oldPage: HTMLDivElement,
    duration: number, direction: number, corner: 'top' | 'bottom', spread: boolean, edge: boolean) {
    const { overlay, controller, frame: live } = transaction;
    const signal = controller.signal;
    const aborted = () => new DOMException('Page turn canceled', 'AbortError');
    const forward = direction > 0;
    const width = overlay.clientWidth, height = overlay.clientHeight, pageWidth = spread ? width / 2 : width;
    // turnPage receives the duration at the current wheel speed. The keyframes run at speed 1 and the
    // playback rate carries the speed, so a later setSpeed retimes them like the other animations.
    const time = duration;
    const planned = planFold({ width: pageWidth, height, spread, forward, corner, edge, duration: time });
    const plan = await planned.frames;
    if (signal.aborted) throw aborted();
    transaction.timing.record.keyframesCached = planned.cached;
    transaction.timing.stage('keyframesReady');
    overlay.dataset.fold = spread ? 'spread' : plan.arriving ? 'arriving' : 'single';
    // Single backwards the arriving page is the sheet and the page on show is the one uncovered.
    // The live frame already shows the new page; the old one survives only in its snapshot.
    const oldSource = oldPage.querySelector('iframe')!;
    const underSource = plan.arriving ? oldSource : live;
    const layer = (className: string, parent: HTMLElement = overlay) => {
      const element = document.createElement('div');
      element.className = className;
      parent.append(element);
      return element;
    };
    const window = (parent: HTMLElement) => {
      const half = layer('fold-half', parent);
      half.style.width = half.style.height = `${plan.reach}px`;
      return { half, plane: layer('fold-plane', half) };
    };
    const box = (className: string) => {
      const element = layer(className);
      element.style.left = `${plan.left}px`; element.style.width = `${pageWidth}px`;
      // Until the animations hold them, the windows would show their pages unturned.
      element.style.opacity = '0';
      return element;
    };
    // The uncovered page, kept to the cell.
    const uncoveredCell = box('fold-uncovered');
    const uncovered = window(uncoveredCell);
    const page = layer('fold-page', uncovered.plane);
    page.style.left = `${-plan.left}px`; page.style.width = `${width}px`; page.style.height = `${height}px`;
    // The folded face, carried over the crease by a translate and a rotate.
    const cell = box('fold-cell');
    const folded = window(cell);
    const flap = layer('fold-flap', folded.plane);
    flap.style.width = `${pageWidth}px`; flap.style.height = `${height}px`;
    let lift: HTMLElement | null = null;
    let face: HTMLElement | null = null;
    if (spread) {
      // The face of the facing page the half lands as: the new spread's left half going forward,
      // its right half going back. The copy is the whole spread, cropped by the flap.
      face = layer('fold-face', flap);
      face.style.width = `${width}px`;
      face.style.left = forward ? '0' : `${-pageWidth}px`;
    } else {
      // A single page has no facing page: its back is blank paper, lightened as it lifts off the table.
      layer('motion-page fold-back', flap);
      lift = layer('fold-lift', flap);
    }
    const roll = layer('fold-band', flap);
    roll.style.width = `${plan.rollSpan}px`; roll.style.height = `${plan.reach}px`;
    roll.style.backgroundImage = plan.rollGradient;
    // Arriving, the sheet at the bottom is the new page, under the old one until the turn starts.
    // Otherwise the uncovered page is the destination, and a flat copy of it (see revealFrames) lies
    // over its window, where the turn has uncovered it, so it stays sharp; from the sheet's rest it
    // lies over the folded face too (z-index 5), below the spine.
    const loads = await Promise.all([this.place(transaction, underSource, page, signal),
      face && this.place(transaction, live, face, signal), this.place(transaction, live, overlay, signal, false)]);
    transaction.timing.stage('snapshotsReady');
    if (signal.aborted) throw aborted();
    const [, , copy] = loads;
    const sheet = plan.arriving ? copy : null, flat = plan.arriving ? null : copy;
    if (sheet) { sheet.style.zIndex = '1'; sheet.style.visibility = 'hidden'; }
    oldPage.style.zIndex = '1';
    // The shadow the standing fold throws on the uncovered page, in a window turned like the
    // uncovered one: above the flat copy (later, at the same z-index), so the copy does not hide it.
    const shadowCell = box('fold-uncovered');
    shadowCell.style.zIndex = '3';
    const shadowHalf = layer('fold-half', shadowCell);
    shadowHalf.style.width = shadowHalf.style.height = `${plan.reach}px`;
    const shadow = layer('fold-band fold-shadow', shadowHalf);
    shadow.style.width = `${plan.castSpan}px`; shadow.style.height = `${plan.reach}px`;
    shadow.style.backgroundImage = plan.castGradient;
    // The spine copy stays above the pages, as the live spine does over the landed spread.
    overlay.querySelector<HTMLElement>(':scope > .stpageflip-spine')?.style.setProperty('z-index', '6');
    // Created in one task, the animations start on the same frame; their first keyframe is the
    // page on show (forward, the fold has not started; backward, the arriving page is folded away),
    // so the windows can replace the panes in the same task.
    const options: KeyframeAnimationOptions = { duration: time, easing: 'linear', fill: 'both' };
    const animations = [
      uncovered.half.animate(plan.uncoveredHalf, options), uncovered.plane.animate(plan.uncoveredPlane, options),
      shadowHalf.animate(plan.uncoveredHalf, options),
      shadow.animate(plan.cast, options), folded.half.animate(plan.flapHalf, options),
      folded.plane.animate(plan.flapPlane, options), flap.animate(plan.flap, options), roll.animate(plan.roll, options),
      ...lift ? [lift.animate(plan.lift, options)] : [],
    ];
    if (flat) {
      // Each sample's uncovered part and folded face, in overlay coordinates, find the rest.
      const shift = (points: Point[]) => points.map(point => ({ x: point.x + plan.left, y: point.y }));
      const placed = (sample: typeof plan.samples[number]) => sample.flap.map(({ x, y }) => {
        const { x: px, y: py, angle } = sample.place, cos = Math.cos(angle), sin = Math.sin(angle);
        return { x: plan.left + px + x * cos - y * sin, y: py + x * sin + y * cos };
      });
      const rest = restIndex(plan.samples.map(sample => [
        { outline: shift(sample.uncovered), style: '' }, { outline: sample.flap.length ? placed(sample) : null, style: String(sample.flap.length) }]));
      flat.style.visibility = 'visible';
      animations.push(flat.animate(revealFrames(plan.samples.map(sample => shift(sample.uncovered)), rest,
        { width, height }, 3, 5), options));
    }
    for (const animation of animations) animation.updatePlaybackRate(this.speed);
    transaction.animations.push(...animations);
    uncoveredCell.style.opacity = cell.style.opacity = shadowCell.style.opacity = '';
    // Arriving, the window now shows the old page and the new one lies under it; otherwise the old
    // page stays where it is as the sheet.
    if (sheet) { sheet.style.visibility = 'visible'; oldPage.style.visibility = 'hidden'; }
    await this.startPrepared(transaction, oldPage, animations, spread, false);
    await Promise.all(animations.map(animation => animation.finished));
    if (signal.aborted) throw aborted();
    // Landed, the flat copy shows the whole destination over the turning parts (its animation holds
    // its last frame); turning back on a single page, the destination is the flat sheet underneath.
    // Take the turning parts away.
    // Retire the windows while keeping their documents connected for cleanup's resident pool.
    if ('moveBefore' in Element.prototype) {
      const retired = document.createElement('div');
      retired.style.display = 'none'; overlay.append(retired);
      for (const box of [uncoveredCell, cell]) for (const pane of box.querySelectorAll<HTMLElement>('.motion-page')) {
        if (pane.querySelector('iframe')) retired.moveBefore(pane, null);
      }
    }
    uncoveredCell.remove(); cell.remove(); shadowCell.remove();
    this.land(transaction);
  }
  async change(element: HTMLElement, effect: string, duration: number, direction: number, update: () => void | Promise<void>, retainPage = false,
    corner: 'top' | 'bottom' = 'top', spread = false, requestedAt?: number) {
    const timing = new MotionTiming(effect, direction, spread, requestedAt);
    let finishLater = false;
    let outcome: 'completed' | 'cancelled' | 'failed' = 'completed';
    try {
    if (!this.geometryOnly) this.stopGeometryPreparation();
    const animated = this.enabled(effect);
    if (!animated && !retainPage) { await update(); return; }
    const frame = element.querySelector<HTMLIFrameElement>('#book-frame');
    if (!frame) { await update(); return; }
    // In-chapter slides and covers run on the resident strip: they start in the same frame and
    // a further turn retargets them instead of waiting for them to finish.
    const revision = this.revision, key = this.stripKey;
    // A spread slides and covers as one sheet, the whole reading width, like a single page does.
    const resident = (effect === 'slide' || effect === 'cover') && animated && !retainPage &&
      await this.strip.readyForTurn(element, frame, key);
    if (revision !== this.revision || key !== this.stripKey) { outcome = 'cancelled'; return; }
    if (resident) {
      if (this.active) { this.active.controller.abort(); this.cleanup(this.active); }
      timing.stage('coverReady');
      await this.strip.turn(frame, effect, direction, duration, async () => { await update(); timing.stage('committed'); }, spread);
      timing.stage('animationScheduled');
      requestAnimationFrame(() => timing.stage('firstAnimationFrame'));
      // Preserve the strip's interruptible return semantics while measuring through its landing.
      finishLater = true;
      void this.strip.finished().then(() => { timing.stage('landed'); timing.finish('completed'); });
      return;
    }
    const ready = this.takeStandby(frame);
    this.lastDirection = direction < 0 ? -1 : 1;
    this.cancel(true);
    const overlay = ready?.overlay ?? document.createElement('div'); overlay.className = `page-motion page-motion-${effect}`;
    // Sliding, covering or fading spreads each carry their own spine (styles.css); page turns keep
    // one spine copy of their own (see below).
    overlay.dataset.spread = String(spread && !effect.startsWith('turn'));
    overlay.setAttribute('aria-hidden', 'true'); overlay.style.visibility = 'hidden'; overlay.style.opacity = '';
    if (!ready) element.append(overlay);
    const transaction: Transition = { controller: new AbortController(), overlay, frame,
      visibility: frame.style.visibility, animations: [], cleaned: false, pool: ready ? { doc: ready.doc, panes: ready.pool } : undefined,
      revision: this.revision, key: this.motionKey, timing };
    this.active = transaction;
    this.completion = new Promise(resolve => { transaction.release = resolve; });
    let committed: Promise<void> | undefined;
    const commit = () => committed ??= Promise.resolve().then(update);
    // A spread turn keeps one spine copy above everything it shows: the old snapshot, the turning
    // pages and the flat copy of the destination that ends the turn.
    if (spread && effect.startsWith('turn')) {
      const spine = document.createElement('div');
      spine.className = 'stpageflip-spine';
      spine.style.zIndex = '6';
      overlay.append(spine);
    }
    try {
      if (ready) timing.record.poolHits++;
      else timing.record.snapshots++;
      const oldPage = ready?.pane ?? await this.snapshot(frame, overlay, transaction.controller.signal);
      timing.stage('coverReady');
      overlay.style.visibility = 'visible';
      frame.style.visibility = 'hidden';
      await commit();
      timing.stage('committed');
      if (transaction.controller.signal.aborted) return;
      // Document replacement must stay covered even when turn animations are off.
      if (!animated) return;
      // Page turns copy the new page straight from the live frame into wherever they show it.
      if (effect.startsWith('turn')) {
        if (effect === 'turn-fold' || effect === 'turn-fold-edge')
          await this.foldPage(transaction, oldPage, duration, direction, corner, spread, effect === 'turn-fold-edge');
        else await this.turnPage(transaction, oldPage, effect, duration, direction, corner, spread);
        await Promise.all(transaction.animations.map(animation => animation.finished));
        return;
      }
      const newPage = await this.place(transaction, frame, overlay, transaction.controller.signal);
      timing.stage('snapshotsReady');
      if (transaction.controller.signal.aborted) return;
      const sign = direction < 0 ? -1 : 1;
      const options: KeyframeAnimationOptions = { duration, fill: 'both', easing: PAGE_EASING };
      const animate = (node: HTMLElement, keyframes: Keyframe[]) => {
        const animation = node.animate(keyframes, options);
        animation.updatePlaybackRate(this.speed);
        transaction.animations.push(animation); return animation;
      };
      if (effect === 'slide') {
        animate(oldPage, [{ transform: 'translateX(0)' }, { transform: `translateX(${-sign * 100}%)` }]);
        animate(newPage, [{ transform: `translateX(${sign * 100}%)` }, { transform: 'translateX(0)' }]);
      } else if (effect === 'cover') {
        // Earlier pages lie on top: forward slides the old page off, back slides the previous one in.
        const top = sign > 0 ? oldPage : newPage;
        top.style.zIndex = '1';
        animate(top, sign > 0 ? [{ transform: 'translateX(0)' }, { transform: 'translateX(-100%)' }]
          : [{ transform: 'translateX(-100%)' }, { transform: 'translateX(0)' }]);
      } else {
        animate(newPage, [{ opacity: 0 }, { opacity: 1 }]);
      }
      timing.stage('animationScheduled');
      requestAnimationFrame(() => { if (!transaction.controller.signal.aborted) timing.stage('firstAnimationFrame'); });
      await Promise.all(transaction.animations.map(animation => animation.finished));
    } catch (error) {
      outcome = error instanceof DOMException && error.name === 'AbortError' ? 'cancelled' : 'failed';
      if (!committed) await commit();
      else await committed;
      if (!(error instanceof DOMException && ['AbortError', 'SnapshotError'].includes(error.name))) throw error;
    } finally {
      if (transaction.controller.signal.aborted) outcome = 'cancelled';
      this.cleanup(transaction);
      // Ready for the next one once this page has settled.
      if (this.allowed && this.revision === revision + 1) this.scheduleStandby();
    }
    } catch (error) {
      outcome = 'failed';
      throw error;
    } finally {
      if (!finishLater && !this.geometryOnly) timing.finish(outcome);
    }
  }
}
