const COLORS = ['#95dfd9', '#1b9ee0', '#66c3f1', '#15a6e2', '#8f75df'];
// mt19937(7), uniform_real_distribution<float>(4, 20), in stroke-width units.
const DASHES = [[5.220933, 7.637425, 16.478701, 9.103556], [11.014548, 19.651566, 15.575443, 11.289359],
  [19.647832, 8.928204, 12.615934, 8.221933], [12.017927, 5.387895, 5.152818, 10.709955],
  [8.295024, 4.254566, 11.99812, 12.444237]];

interface OpeningCover {
  image?: string;
  title?: string;
  author?: string;
  ratio?: number;
  rect?: { left: number; top: number; width: number; height: number };
  /** The reader's reading area (viewport coordinates); 翻开封面 fills its height. */
  area?: () => DOMRect | undefined;
  /** The reading paper is dark; 翻开书本 uses dark pages. */
  dark?: boolean;
}

type Rect = { left: number; top: number; width: number; height: number };

/** 关书动画样式, or for settings saved before it existed, the opening style it used to follow. */
export function closingStyle(settings?: { bookClosingAnimation?: string; bookOpeningAnimation?: string }): string {
  if (settings?.bookClosingAnimation) return settings.bookClosingAnimation;
  const opening = settings?.bookOpeningAnimation;
  return opening === 'book' || opening === 'cover' || opening === 'board' ? opening : 'cover';
}

/** The book's own cover (or its title and author) on a face; `first` puts them before its other children. */
function coverFace(face: HTMLElement, source: OpeningCover, first = false): void {
  const title = document.createElement('strong');
  title.textContent = source.title || 'DR Reader';
  const author = document.createElement('small');
  author.textContent = source.author || '';
  const parts: HTMLElement[] = [title, author];
  if (source.image) {
    const image = document.createElement('img');
    image.alt = '';
    image.src = source.image;
    image.addEventListener('error', () => image.remove(), { once: true });
    if (first) parts.unshift(image); else parts.push(image);
  }
  if (first) face.prepend(...parts); else face.append(...parts);
}

// 翻开书本: the cover and six papers, each turning with its own angle, delay and duration.
const BOOK_ANGLES = [180, 180, 180, -150, -30, -55, -180];
const BOOK_DELAYS = [0, 60, 120, 180, 240, 280, 0];
const bookDuration = (index: number) => index < 3 || index === 6 ? 900 : 700;
const BOOK_TURNS = Math.max(...BOOK_DELAYS.map((delay, index) => delay + bookDuration(index)));
const bookTurn = (index: number): Keyframe[] => [
  { transform: 'rotateY(0deg)', zIndex: 2 },
  { transform: `rotateY(${BOOK_ANGLES[index] * .3}deg)`, zIndex: 20, offset: .3 },
  { transform: `rotateY(${BOOK_ANGLES[index]}deg)`, zIndex: index === 6 ? 1 : 20 },
];
const BOOK_FADE = 450;

function buildBook(source: OpeningCover): HTMLDivElement {
  const book = document.createElement('div');
  book.className = 'book-opening book-opening-book';
  book.setAttribute('aria-hidden', 'true');
  book.dataset.tone = source.dark ? 'dark' : 'light';
  // Each half of the open spread is one cover; keep odd ratios from making a sliver or a slab.
  const ratio = Math.min(.9, Math.max(.5, source.ratio || .74));
  book.style.setProperty('--opening-book-ratio', String(ratio * 2));
  book.innerHTML = `<div class="opening-book-scene"><span class="opening-book-cover"></span>
    <span class="opening-book-paper"></span>
    ${Array.from({ length: 6 }, () => '<span class="opening-book-paper opening-book-turn"></span>').join('')}
    <span class="opening-book-cover opening-book-front opening-book-turn"><span class="opening-book-face opening-book-outside"></span>
    <span class="opening-book-face opening-book-inside"></span></span></div>`;
  coverFace(book.querySelector<HTMLElement>('.opening-book-outside')!, source);
  return book;
}

// 封面展开右移: the cover flies in from the library, then slides off to the right.
const COVER_FLIGHT = 600;
const COVER_SLIDE = 700;
const SLIDE_EASING = 'cubic-bezier(.65, 0, .35, 1)';
const FLIGHT_EASING = 'cubic-bezier(.16, 1, .3, 1)';
/** The desk gives way to the page beneath while the cover slides off. */
const COVER_REVEAL = { delay: 100, duration: 600, easing: 'ease-in-out' };
const coverSlide = (host: HTMLElement, card: HTMLElement): Keyframe[] => [{ transform: 'none' },
  { transform: `translateX(${(host.clientWidth || innerWidth) / 2 + card.offsetWidth / 2 + 32}px)` }];

function buildCover(source: OpeningCover): HTMLDivElement {
  const root = document.createElement('div');
  root.className = 'book-opening book-opening-cover';
  root.setAttribute('aria-hidden', 'true');
  root.innerHTML = '<div class="opening-cover-backdrop"></div><div class="opening-cover-card"></div>';
  coverFace(root.querySelector<HTMLElement>('.opening-cover-card')!, source);
  return root;
}

/** The full-height cover, centred in the host (which starts below the caption). */
function placeCover(host: HTMLElement, root: HTMLElement, source: OpeningCover): Rect {
  const box = host.getBoundingClientRect();
  const height = box.height || innerHeight, width = height * (source.ratio || 2 / 3);
  const left = ((box.width || innerWidth) - width) / 2;
  const card = root.querySelector<HTMLElement>('.opening-cover-card')!;
  card.style.width = `${width}px`;
  card.style.left = `${left}px`;
  return { left, top: 0, width, height };
}

/**
 * The transform that lays a placed element (host coordinates) over a library cover (viewport
 * coordinates), or the small drop it rises from when there is no cover to come from.
 */
function fromLibrary(host: HTMLElement, placed: Rect, from: Rect | undefined): string {
  if (!from) return 'translateY(18px) scale(.88)';
  const box = host.getBoundingClientRect();
  return `translate(${from.left - box.left - placed.left}px, ${from.top - box.top - placed.top}px) ` +
    `scale(${from.width / placed.width}, ${from.height / placed.height})`;
}

// 翻开封面: the closed hardback flies in, then its board swings open about the spine.
const BOARD_SWING = 900;

function buildBoard(source: OpeningCover): HTMLDivElement {
  const root = document.createElement('div');
  root.className = 'book-opening book-opening-cover book-opening-board';
  root.setAttribute('aria-hidden', 'true');
  root.innerHTML = `<div class="opening-cover-backdrop"></div><div class="opening-board">
    <div class="opening-board-shift"><div class="opening-board-page"><span class="opening-board-cast"></span></div>
    <div class="opening-board-leaf"><div class="opening-board-face opening-board-front"><span class="opening-board-shade"></span></div>
    <div class="opening-board-face opening-board-back"><span class="opening-board-shade"></span></div></div></div></div>`;
  coverFace(root.querySelector<HTMLElement>('.opening-board-front')!, source, true);
  return root;
}

/**
 * Closed, the book is as tall as the reading area and centred in it; it is a cover wide, at most
 * half the area, so the open spread (two covers) lands inside the area — on the reader's two
 * pages in double-page mode.
 */
function placeBoard(host: HTMLElement, root: HTMLElement, source: OpeningCover): Rect {
  const box = host.getBoundingClientRect();
  const measured = source.area?.();
  const area = measured && measured.width > 0 && measured.height > 0
    ? { left: measured.left - box.left, top: measured.top - box.top, width: measured.width, height: measured.height }
    : { left: 0, top: box.height * .1, width: box.width, height: box.height * .8 };
  const height = area.height, width = Math.min(height * (source.ratio || 2 / 3), area.width / 2);
  root.style.setProperty('--board-width', `${width}px`);
  root.style.setProperty('--board-height', `${height}px`);
  // Swinging towards the viewer, the cover's free edge grows by d / (d - width) about the middle
  // of the spine. grabfold's six widths (x1.2) would push a full-height cover past the window,
  // so the eye moves back until the edge stays within the room above and below the area.
  const room = Math.max(0, Math.min(area.top, box.height - area.top - height));
  const growth = 1 + 2 * room / height;
  const distance = Math.min(16, Math.max(6, growth / (growth - 1)));
  root.style.setProperty('--board-perspective', `${(width * distance).toFixed(1)}px`);
  const left = area.left + (area.width - width) / 2, top = area.top;
  const book = root.querySelector<HTMLElement>('.opening-board')!;
  book.style.left = `${left}px`;
  book.style.top = `${top}px`;
  return { left, top, width, height };
}

/** One element's part of the board swing: its keyframes and timing within BOARD_SWING. */
interface Track { selector: string; keyframes: Keyframe[]; delay?: number; duration: number; easing: string }

/**
 * grabfold's settle: a cubic ease-out (src/model.ts easeOut), sampled per 60 Hz frame so the
 * shading, which follows sin(pi * progress), stays exact. As the board lifts, the desk and the
 * blank page under it give way to the reader's real page, and the board's inside fades as it
 * comes down.
 */
function boardSwing(width: number): Track[] {
  const count = Math.round(BOARD_SWING / (1000 / 60)) + 1;
  const leaf: Keyframe[] = [], shift: Keyframe[] = [], shade: Keyframe[] = [], cast: Keyframe[] = [];
  for (let index = 0; index < count; index++) {
    const progress = 1 - (1 - index / (count - 1)) ** 3, standing = Math.sin(Math.PI * progress);
    leaf.push({ transform: `rotateY(${(-180 * progress).toFixed(2)}deg)` });
    shift.push({ transform: `translateX(${(width / 2 * progress).toFixed(2)}px)` });
    shade.push({ opacity: (.4 * .9 * standing).toFixed(4) });
    // Only while the board is over the page it lifts off (grabfold switches it off at half way;
    // it fades over the last few degrees here so it does not blink out).
    cast.push({ opacity: (standing * Math.min(1, Math.max(0, (.5 - progress) / .06))).toFixed(4),
      transform: `scaleX(${Math.max(standing, 1e-4).toFixed(4)})` });
  }
  const fade = [{ opacity: 1 }, { opacity: 0 }];
  const linear = { duration: BOARD_SWING, easing: 'linear' };
  return [
    { selector: '.opening-cover-backdrop', keyframes: fade, duration: BOARD_SWING * .4, easing: 'ease-out' },
    { selector: '.opening-board-page', keyframes: fade, duration: BOARD_SWING * .4, easing: 'ease-out' },
    // Past upright only the cover's blank inside faces the reader; it fades on its way down and
    // is gone by the time it would lie flat beside the text. (On the faces: opacity on the
    // swinging board itself would flatten its 3D faces.)
    { selector: '.opening-board-back', keyframes: fade, delay: BOARD_SWING * .35, duration: BOARD_SWING * .65, easing: 'ease-in' },
    { selector: '.opening-board-leaf', keyframes: leaf, ...linear },
    { selector: '.opening-board-shift', keyframes: shift, ...linear },
    { selector: '.opening-board-cast', keyframes: cast, ...linear },
    { selector: '.opening-board-shade', keyframes: shade, ...linear },
  ];
}

/** Resolves once every animation has finished or been cancelled. */
const settle = async (animations: Animation[]): Promise<void> => {
  await Promise.all(animations.map(animation => animation.finished.catch(() => {})));
};

/** UIAnimation's accelerate/decelerate profile, with a constant-speed middle if needed. */
function transition(time: number, acceleration: number, deceleration: number): number {
  const t = Math.max(0, Math.min(1, time));
  const velocity = 2 / (2 - acceleration - deceleration);
  if (t < acceleration) return velocity * t * t / (2 * acceleration);
  if (t > 1 - deceleration) return 1 - velocity * (1 - t) ** 2 / (2 * deceleration);
  return velocity * (t - acceleration / 2);
}

/** Five overlapping circles from the supplied SoundControlAnimation, drawn in the app's layer. */
export class BookOpening {
  private cover?: HTMLDivElement;
  private board?: HTMLDivElement;
  private boardPlaced?: Promise<void>;
  private coverIntro?: Animation;
  private book?: HTMLDivElement;
  private sheets: Animation[] = [];
  private fade?: Animation;
  private finishing = false;
  private canvas?: HTMLCanvasElement;
  private context?: CanvasRenderingContext2D;
  private resize?: ResizeObserver;
  private frame = 0;
  private readonly created = performance.now();
  private started = this.created;
  /** The clock starts once frames arrive steadily (see draw). */
  private running = false;
  private steadyFrames = 0;
  private lastFrame?: number;
  private closeRequested = false;
  private endingAt?: number;
  private resolve?: () => void;
  private completion: Promise<void>;
  private reduced = matchMedia('(prefers-reduced-motion: reduce)');
  private stopOnReduced = () => { if (this.reduced.matches) this.cancel(); };

  private host: HTMLElement;

  constructor(host: HTMLElement, enabled: boolean, effect = 'circles', cover: OpeningCover = {}) {
    this.host = host;
    this.completion = new Promise(resolve => { this.resolve = resolve; });
    if (!enabled || effect === 'none' || this.reduced.matches) { this.resolve?.(); return; }
    if (effect === 'cover') { this.openCover(cover); return; }
    if (effect === 'board') { this.closedBoard(cover); return; }
    if (effect === 'book') { this.openBook(cover); return; }
    const canvas = document.createElement('canvas');
    canvas.className = 'book-opening';
    canvas.setAttribute('aria-hidden', 'true');
    const context = canvas.getContext('2d');
    if (!context) { this.resolve?.(); return; }
    this.canvas = canvas;
    this.context = context;
    host.classList.add('book-opening-active');
    host.prepend(canvas);
    this.resize = new ResizeObserver(() => this.fit());
    this.resize.observe(canvas);
    this.reduced.addEventListener('change', this.stopOnReduced);
    this.fit();
    this.draw(this.started);
  }

  /** Let the fill expand even for cached books, then collapse when the chapter is ready. */
  finish(): Promise<void> {
    if (this.cover && !this.finishing) {
      this.finishing = true;
      void this.slideCover(this.cover);
    }
    if (this.board && !this.finishing) {
      this.finishing = true;
      void this.swingBoard(this.board);
    }
    if (this.book && !this.finishing) {
      this.finishing = true;
      void this.fadeBook(this.book);
    }
    // The collapse time is fixed in draw, once the clock has started.
    if (this.canvas) this.closeRequested = true;
    return this.completion;
  }

  /** Whether an opaque opening animation covers the window (so views can switch beneath it). */
  get covering(): boolean {
    return Boolean(this.canvas || this.cover || this.book || this.board);
  }

  cancel(): void {
    cancelAnimationFrame(this.frame);
    this.resize?.disconnect();
    this.reduced.removeEventListener('change', this.stopOnReduced);
    this.canvas?.remove();
    this.canvas = undefined;
    for (const animation of this.sheets) animation.cancel();
    this.sheets = [];
    this.fade?.cancel();
    this.book?.remove();
    this.book = undefined;
    this.cover?.remove();
    this.cover = undefined;
    this.board?.remove();
    this.board = undefined;
    this.host.style.removeProperty('background-color');
    this.host.style.removeProperty('opacity');
    this.host.classList.remove('book-opening-active', 'book-opening-cover-active');
    this.resolve?.();
  }

  /**
   * Layered cover and paper turns inspired by missarray's CodePen oQmgzW. The front board carries
   * the book's own cover (or its title and author) outside and a plain endpaper inside; the book
   * takes the cover's proportions, and its pages are light or dark after the reading paper.
   */
  private openBook(source: OpeningCover): void {
    const book = buildBook(source);
    this.book = book;
    this.host.classList.add('book-opening-active');
    this.host.prepend(book);
    this.reduced.addEventListener('change', this.stopOnReduced);
    book.querySelectorAll<HTMLElement>('.opening-book-turn').forEach((sheet, index) => {
      const animation = sheet.animate(bookTurn(index),
        { duration: bookDuration(index), delay: BOOK_DELAYS[index], fill: 'both', easing: 'ease' });
      // Cancellation is also possible before finish() is called (failed loading/reduced motion).
      void animation.finished.catch(() => {});
      this.sheets.push(animation);
    });
  }

  private async fadeBook(book: HTMLDivElement): Promise<void> {
    if (this.book !== book) return;
    // The ready document can interrupt the paper turns; keep moving while fading out.
    this.fade = this.host.animate([{ opacity: 1 }, { opacity: 0 }], {
      duration: BOOK_FADE, easing: 'ease-in-out', fill: 'forwards',
    });
    await this.fade.finished.catch(() => {});
    if (this.book === book) this.cancel();
  }

  private openCover(source: OpeningCover): void {
    const root = buildCover(source);
    this.cover = root;
    this.host.classList.add('book-opening-active', 'book-opening-cover-active');
    this.host.prepend(root);
    this.reduced.addEventListener('change', this.stopOnReduced);
    const placed = placeCover(this.host, root, source);
    const card = root.querySelector<HTMLElement>('.opening-cover-card')!;
    const transform = fromLibrary(this.host, placed, source.rect);
    this.coverIntro = card.animate([{ transform, opacity: source.rect ? 1 : 0 }, { transform: 'none', opacity: 1 }], {
      duration: COVER_FLIGHT, easing: FLIGHT_EASING, fill: 'forwards',
    });
    void this.coverIntro.finished.catch(() => {});
    this.sheets.push(this.coverIntro);
  }

  private async slideCover(root: HTMLDivElement): Promise<void> {
    await this.coverIntro?.finished.catch(() => {});
    if (this.cover !== root) return;
    const card = root.querySelector<HTMLElement>('.opening-cover-card')!;
    const slide = card.animate(coverSlide(this.host, card), { duration: COVER_SLIDE, easing: SLIDE_EASING, fill: 'forwards' });
    this.host.style.backgroundColor = 'transparent';
    const backdrop = root.querySelector('.opening-cover-backdrop')!;
    const reveal = backdrop.animate([{ opacity: 1 }, { opacity: 0 }], { ...COVER_REVEAL, fill: 'forwards' });
    this.sheets.push(slide, reveal);
    await Promise.all([slide.finished.catch(() => {}), reveal.finished.catch(() => {})]);
    if (this.cover === root) this.cancel();
  }

  /**
   * A closed hardback that opens like grabfold's cover (https://github.com/javocsoft/grabfold, MIT;
   * see web/vendor/grabfold/README.md). The library cover flies to a closed book centred in the
   * window. Once the chapter is ready the cover swings open about the spine as a rigid board
   * (grabfold src/board.ts RigidSheet: perspective six page widths away, each face darkening as
   * it turns edge-on, a shadow thrown on the page it lifts off), while the book slides from
   * centred-closed to centred-open (src/physics.ts closedShift). As it lifts, the desk and the
   * blank page under it fade to the reader's real page, and the cover fades as it comes down.
   */
  private closedBoard(source: OpeningCover): void {
    const root = buildBoard(source);
    this.board = root;
    this.host.classList.add('book-opening-active', 'book-opening-cover-active');
    this.host.prepend(root);
    this.reduced.addEventListener('change', this.stopOnReduced);
    // The reader is shown beneath the opening in the same task (app.ts openBook), so its reading
    // area can be measured in the next frame, before anything is painted.
    this.boardPlaced = new Promise(resolve => requestAnimationFrame(() => {
      if (this.board === root) {
        const placed = placeBoard(this.host, root, source);
        const transform = fromLibrary(this.host, placed, source.rect);
        this.coverIntro = root.querySelector('.opening-board')!.animate(
          [{ transform, opacity: source.rect ? 1 : 0 }, { transform: 'none', opacity: 1 }],
          { duration: COVER_FLIGHT, easing: FLIGHT_EASING, fill: 'forwards' });
        void this.coverIntro.finished.catch(() => {});
        this.sheets.push(this.coverIntro);
      }
      resolve();
    }));
  }

  private async swingBoard(root: HTMLDivElement): Promise<void> {
    await this.boardPlaced;
    await this.coverIntro?.finished.catch(() => {});
    if (this.board !== root) return;
    // The text is ready: the desk and the blank first page give way to it as the cover lifts, so
    // the cover opens onto the book's real page rather than onto an empty spread.
    this.host.style.backgroundColor = 'transparent';
    const width = root.querySelector<HTMLElement>('.opening-board')!.offsetWidth;
    const animations = boardSwing(width).flatMap(track => [...root.querySelectorAll(track.selector)].map(element =>
      element.animate(track.keyframes, { delay: track.delay ?? 0, duration: track.duration, easing: track.easing, fill: 'both' })));
    this.sheets.push(...animations);
    await settle(animations);
    if (this.board !== root) return;
    // Nothing is left over the text.
    this.cancel();
  }

  private fit(): void {
    if (!this.canvas) return;
    const size = Math.max(1, Math.round(this.canvas.getBoundingClientRect().width * devicePixelRatio));
    if (this.canvas.width !== size) this.canvas.width = this.canvas.height = size;
  }

  private draw = (now: number): void => {
    const canvas = this.canvas, ctx = this.context;
    if (!canvas || !ctx) return;
    // Hold the first pose until three frames in a row arrive on time (at most 400 ms).
    // With a cold GPU shader cache (first run, or after a WebView2 or driver update) the
    // first frames compile the canvas, drop-shadow and reader programs and stall for
    // 60–120 ms; a running clock would freeze the expanding circles and then jump ahead.
    if (!this.running) {
      this.steadyFrames = this.lastFrame !== undefined && now - this.lastFrame < 25 ? this.steadyFrames + 1 : 0;
      this.lastFrame = now;
      if (this.steadyFrames >= 3 || now - this.created > 400) { this.running = true; this.started = now; }
    }
    if (this.running && this.closeRequested && this.endingAt === undefined)
      this.endingAt = Math.max(now, this.started + 900);
    const elapsed = this.running ? (now - this.started) / 1000 : 0;
    const closing = this.endingAt !== undefined && now >= this.endingAt;
    const exit = closing ? 1 - transition((now - this.endingAt!) / 650, .3, .7) : 1;
    if (closing) this.host.style.opacity = String(exit);
    if (exit <= 0) { this.cancel(); return; }
    const fill = .4 + .6 * transition(elapsed / .45, .2, .8);
    const angle = elapsed * 6 * transition(elapsed / 10, .2, .8);
    ctx.resetTransform();
    ctx.clearRect(0, 0, canvas.width, canvas.height);
    ctx.scale(canvas.width / 600, canvas.height / 600);
    for (let i = 0; i < COLORS.length; i++) {
      const radius = (250 - 25 * i) * exit;
      ctx.save();
      ctx.translate(300, 300);
      ctx.rotate(angle * (1.7 + .5 * i) * Math.PI / 180);
      ctx.globalAlpha = closing ? exit : .98;
      ctx.fillStyle = ctx.strokeStyle = COLORS[i];
      // Keep stroke and dash widths fixed during collapse, as in the native reference.
      ctx.lineWidth = 12.5;
      ctx.setLineDash(DASHES[i].map(value => value * 12.5));
      ctx.beginPath(); ctx.arc(0, 0, radius, 0, 2 * Math.PI); ctx.stroke();
      ctx.beginPath(); ctx.arc(0, 0, radius * fill, 0, 2 * Math.PI); ctx.fill();
      ctx.restore();
    }
    this.frame = requestAnimationFrame(this.draw);
  };
}

/** Closing plays a little quicker than opening: leaving a book should not keep the reader waiting. */
const CLOSING_PACE = .8;
/** The closed book settles onto its library cover rather than rushing into it. */
const LANDING_EASING = 'cubic-bezier(.4, 0, .2, 1)';

/**
 * Part of an opening played backwards: the same keyframes and easing, mirrored in time within a
 * sequence `total` ms long, which begins `start` ms into the closing.
 */
function rewind(element: Element, keyframes: Keyframe[], timing: { delay?: number; duration: number; easing: string },
  total: number, start = 0): Animation {
  return element.animate(keyframes, {
    delay: start + (total - (timing.delay ?? 0) - timing.duration) * CLOSING_PACE,
    duration: timing.duration * CLOSING_PACE, easing: timing.easing, direction: 'reverse', fill: 'both',
  });
}

/**
 * Returning to the library plays the chosen opening backwards (彩色圆环 has none). The overlay
 * first comes back over the reader — the pages fall shut, the cover slides back in from the
 * right, or the board swings shut — and `covered` resolves once the reader is hidden, so the app
 * can switch to the library beneath it. `land` then fades the book away (翻开书本) or flies the
 * closed book back onto its cover in the library, as the opening flew it out.
 */
export class BookClosing {
  readonly covered: Promise<void> = Promise.resolve();
  private root?: HTMLElement;
  private placed?: Rect;
  private animations: Animation[] = [];
  private readonly host: HTMLElement;
  private readonly effect: string;
  private reduced = matchMedia('(prefers-reduced-motion: reduce)');
  private stopOnReduced = () => { if (this.reduced.matches) this.cancel(); };

  constructor(host: HTMLElement, enabled: boolean, effect = 'circles', source: OpeningCover = {}) {
    this.host = host;
    this.effect = effect;
    if (!enabled || !['book', 'cover', 'board'].includes(effect) || this.reduced.matches) return;
    this.reduced.addEventListener('change', this.stopOnReduced);
    host.classList.add('book-opening-active', 'book-closing-active');
    this.covered = effect === 'book' ? this.shutBook(source) : effect === 'cover' ? this.returnCover(source) : this.shutBoard(source);
  }

  /** Whether an overlay is playing (callers switch views beneath it only then). */
  get playing(): boolean {
    return Boolean(this.root);
  }

  /** Finishes the closing over the library; `target` is the book's cover there, if shown. */
  async land(target?: () => Rect | undefined): Promise<void> {
    const root = this.root;
    if (!root) return;
    await this.covered;
    if (this.root !== root) return;
    if (this.effect === 'book') {
      await settle(this.animations);
      if (this.root !== root) return;
      const fade = this.host.animate([{ opacity: 1 }, { opacity: 0 }], { duration: 200, easing: 'ease-out', fill: 'forwards' });
      this.animations.push(fade);
      await settle([fade]);
    } else {
      const measured = target?.();
      const rect = measured && measured.width > 0 && measured.height > 0 ? measured : undefined;
      const transform = fromLibrary(this.host, this.placed!, rect);
      const timing: KeyframeAnimationOptions = { duration: COVER_FLIGHT * CLOSING_PACE, fill: 'forwards' };
      // The library shows through the desk as the book flies home (opening keeps the desk opaque
      // while the cover flies out, as the reader is not ready yet).
      const flight = [
        root.querySelector(this.effect === 'cover' ? '.opening-cover-card' : '.opening-board')!.animate(
          [{ transform: 'none', opacity: 1 }, { transform, opacity: rect ? 1 : 0 }], { ...timing, easing: LANDING_EASING }),
        root.querySelector('.opening-cover-backdrop')!.animate([{ opacity: 1 }, { opacity: 0 }], { ...timing, easing: 'ease-in-out' }),
      ];
      this.animations.push(...flight);
      await settle(flight);
    }
    if (this.root === root) this.cancel();
  }

  cancel(): void {
    this.reduced.removeEventListener('change', this.stopOnReduced);
    for (const animation of this.animations) animation.cancel();
    this.animations = [];
    this.root?.remove();
    this.root = undefined;
    this.host.style.removeProperty('background-color');
    this.host.classList.remove('book-opening-active', 'book-opening-cover-active', 'book-closing-active');
  }

  /** 翻开书本 backwards: the overlay fades in over the open spread, then the pages fall shut. */
  private shutBook(source: OpeningCover): Promise<void> {
    const book = buildBook(source);
    this.root = book;
    this.host.prepend(book);
    const fade = rewind(this.host, [{ opacity: 1 }, { opacity: 0 }], { duration: BOOK_FADE, easing: 'ease-in-out' }, BOOK_FADE);
    this.animations.push(fade);
    book.querySelectorAll<HTMLElement>('.opening-book-turn').forEach((sheet, index) => this.animations.push(
      rewind(sheet, bookTurn(index), { delay: BOOK_DELAYS[index], duration: bookDuration(index), easing: 'ease' },
        BOOK_TURNS, BOOK_FADE * CLOSING_PACE)));
    return settle([fade]);
  }

  /** 封面展开右移 backwards: the cover slides back in from the right as the desk returns. */
  private returnCover(source: OpeningCover): Promise<void> {
    const root = buildCover(source);
    this.root = root;
    this.host.classList.add('book-opening-cover-active');
    this.host.prepend(root);
    this.placed = placeCover(this.host, root, source);
    this.host.style.backgroundColor = 'transparent';
    const card = root.querySelector<HTMLElement>('.opening-cover-card')!;
    const animations = [
      rewind(card, coverSlide(this.host, card), { duration: COVER_SLIDE, easing: SLIDE_EASING }, COVER_SLIDE),
      rewind(root.querySelector('.opening-cover-backdrop')!, [{ opacity: 1 }, { opacity: 0 }], COVER_REVEAL, COVER_SLIDE),
    ];
    this.animations.push(...animations);
    return settle(animations);
  }

  /** 翻开封面 backwards: the open board swings shut over the reader's pages and the desk returns. */
  private shutBoard(source: OpeningCover): Promise<void> {
    const root = buildBoard(source);
    this.root = root;
    this.host.classList.add('book-opening-cover-active');
    this.host.prepend(root);
    // The reader is still on screen, so its reading area is where the book lies open.
    this.placed = placeBoard(this.host, root, source);
    this.host.style.backgroundColor = 'transparent';
    const animations = boardSwing(this.placed.width).flatMap(track =>
      [...root.querySelectorAll(track.selector)].map(element => rewind(element, track.keyframes, track, BOARD_SWING)));
    this.animations.push(...animations);
    return settle(animations);
  }
}
