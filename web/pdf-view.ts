// The reader's PDF view: pdf.js's own PDFViewer (Mozilla, Apache-2.0) with its text layer, link
// service and find controller, used as in pdf.js's examples/components/simpleviewer.mjs. Pages
// keep their original layout; the reading settings choose continuous scrolling, one page or a
// two-page spread. Positions use the engine's model: chapter = page index, ratio = how far down
// that page the view is.
import type { PDFDocumentProxy } from 'pdfjs-dist';
import { EventBus, PDFFindController, PDFLinkService, PDFViewer, ScrollMode, SpreadMode } from 'pdfjs-dist/web/pdf_viewer.mjs';
import viewerStyles from 'pdfjs-dist/web/pdf_viewer.css?inline';
import { installScopedStylesheet } from './scoped-css.ts';

// pdf.js's viewer styles apply inside the PDF view only (see scoped-css.ts): globally they
// restyled the library sidebar once a PDF had been opened.
installScopedStylesheet('pdfjs-viewer-styles', viewerStyles, '.pdf-view');

/**
 * The document's /Lang as pdf.js's text layer sees it: a page's text content carries it
 * (getTextContent `lang`). Empty when the PDF names none. The stream is read to its end:
 * cancelling it early makes pdf.js close an errored stream and report an unhandled error.
 */
async function documentLanguage(pdf: PDFDocumentProxy): Promise<string> {
  try {
    const content = await (await pdf.getPage(1)).getTextContent();
    const lang = (content as { lang?: string | null }).lang;
    return typeof lang === 'string' ? lang : '';
  } catch {
    return '';
  }
}
import { openPdf, pageText } from './pdf-document.ts';
import { layOnSheet, ownBoxInset, pageSizes, sheetSetting, sheetSize } from './pdf-sheet.ts';
import type { PageSize } from './pdf-sheet.ts';
import type { PDFPageProxy } from 'pdfjs-dist';
import { pageAnchors, paintPage, pageOf } from './pdf-marks.ts';
import type { PageAnchor, PageMarks } from './pdf-marks.ts';
import { paint } from './highlight-colors.ts';
import type { Annotation, Book } from './types.ts';
import type { PdfStrip, PdfStripMode } from './pdf-strip.ts';

export interface PdfLayout { mode: 'scroll' | 'paged'; double: boolean }

/**
 * A page turn's stage: where the reader's page motion (motion.ts) runs, as it does over a chapter's
 * frame. `frame` holds a picture of the page or spread on show (its canvases, marks and note tips);
 * `update` turns the live view and redraws the picture as the destination once it is rendered.
 */
export interface PdfTurnStage { element: HTMLElement; spread: boolean; sheetWidth: number; update: () => Promise<void> }

/** A box in client coordinates. */
type Box = { left: number; top: number; width: number; height: number };

/** pdf.js's page view, as far as the turn stage reads it. */
type PageView = { id: number; div: HTMLElement; renderingState: number;
  viewport?: { rotation: number; userUnit?: number; rawDims: { pageWidth: number; pageHeight: number } } };

/** pdf.js RenderingStates.FINISHED. */
const RENDERED = 3;

/**
 * The stage document: the pages' pictures and the marks layer as pdf-marks.ts and styles.css draw it
 * on the live page (kept in step with `.pdf-container .dr-pdf-*` there).
 */
const STAGE_DOCUMENT = `<!doctype html><html><head><style>
html,body{margin:0;height:100%;overflow:hidden;background:transparent}
.pdf-picture{position:absolute;inset:0}
.pdf-picture-page{position:absolute;overflow:hidden;background:#fff;isolation:isolate}
.pdf-picture-page canvas{position:absolute;display:block}
.dr-pdf-marks{position:absolute;inset:0;z-index:0;pointer-events:none;mix-blend-mode:multiply}
.dr-pdf-mark{position:absolute;border-radius:1px}
.dr-pdf-underline{height:2px;margin-top:var(--pdf-underline-gap,1px);border-radius:0}
.dr-pdf-note-tip{position:absolute;width:14px;height:14px;margin:-9px 0 0 -3px;font:normal 400 14px/14px "Segoe Fluent Icons","Segoe MDL2 Assets";text-align:center}
.dr-pdf-note-tip-svg{background:currentColor;mask:var(--tip-mask) center/contain no-repeat}
</style></head><body></body></html>`;
/** A passage with a note under the pointer, as the reader's note preview takes it. */
export interface PdfNote { id: string; range: Range; note: string; ink: string }

export class PdfView {
  readonly container: HTMLDivElement;
  private viewer: PDFViewer | null = null;
  private pdf: PDFDocumentProxy | null = null;
  private bus: EventBus | null = null;
  private find: PDFFindController | null = null;
  private layout: PdfLayout = { mode: 'paged', double: false };
  private resize: ResizeObserver;
  private texts = new Map<number, string>();
  private reportFrame = 0;
  /** The page (0-based) and the fraction of it scrolled past changed. */
  onPosition?: (page: number, ratio: number) => void;
  /** Text was selected with the mouse or keyboard inside a page's text layer. */
  onSelection?: (range: Range) => void;
  /** A click on a marked passage (not a text selection), or on a note's tip. */
  onMarkClick?: (id: string, tip: boolean) => void;
  private annotations: Annotation[] = [];
  private marks = new Map<number, PageMarks>();
  /** An annotation to bring into view once its page's text layer is ready (reveal). */
  private revealing = '';
  /** The page-turn stage over the pages (see turnStage), made with the first animated turn. */
  private stage: { element: HTMLDivElement; frame: HTMLIFrameElement; doc: Promise<Document> } | null = null;
  private markFrame = 0;
  private flashTimer: ReturnType<typeof setTimeout> | undefined;
  /** Find matches as pdf.js counts them (find-bar.ts); `pending` until all pages are searched. */
  onFindCount?: (current: number, total: number, pending: boolean) => void;
  /** Where the pages a strip turn moves started (see stripTurn). */
  private stripBox: Box | null = null;
  /** The scale the reader zoomed to, or null while the pages fit the view (scaleValue). */
  private zoom: number | null = null;
  /** The pages' scale changed: by zooming, or by fitting a resized view. */
  onScale?: (scale: number, fit: boolean) => void;
  /** Every page size in the open document, largest first (pdf-sheet.ts pageSizes). */
  sizes: PageSize[] = [];
  /** The sheet every page is laid on (points, as shown), or null when pages keep their sizes. */
  sheet: { width: number; height: number } | null = null;
  private sheetColor = '#ffffff';

  constructor(container: HTMLDivElement) {
    this.container = container;
    // A fit is resolved once; follow window and sidebar changes. A zoom the reader chose stays as it is.
    this.resize = new ResizeObserver(() => {
      if (this.viewer?.pagesCount && this.zoom === null) this.fit();
    });
    this.resize.observe(container);
    container.addEventListener('scroll', () => this.schedulePosition(), { passive: true });
    const selected = () => setTimeout(() => {
      const selection = document.getSelection();
      if (!selection || selection.isCollapsed || !selection.rangeCount) return;
      const range = selection.getRangeAt(0);
      if (container.contains(range.commonAncestorContainer) && range.toString().trim()) this.onSelection?.(range);
    });
    container.addEventListener('mouseup', selected);
    container.addEventListener('keyup', event => { if (event.shiftKey) selected(); });
    // A note tip is a button, not the start of a text selection.
    container.addEventListener('pointerdown', event => {
      if (this.tipAt(event.clientX, event.clientY)) event.preventDefault();
    });
    container.addEventListener('pointermove', event => {
      container.toggleAttribute('data-over-tip', Boolean(!event.buttons && this.tipAt(event.clientX, event.clientY)));
    }, { passive: true });
    container.addEventListener('click', event => {
      const selection = document.getSelection();
      if (selection && !selection.isCollapsed && container.contains(selection.anchorNode)) return;
      const tip = this.tipAt(event.clientX, event.clientY);
      const id = tip || this.markAt(event.clientX, event.clientY);
      if (id) this.onMarkClick?.(id, Boolean(tip));
    });
  }

  get pages(): number { return this.pdf?.numPages ?? 0; }
  get open(): boolean { return Boolean(this.viewer); }

  /** Restores the app's language once no PDF is shown. */
  private resetLanguage(): void { this.container.removeAttribute('lang'); }

  async load(book: Book, layout: PdfLayout, page: number, ratio: number): Promise<void> {
    this.close();
    const pdf = await openPdf(book);
    this.pdf = pdf;
    this.layout = layout;
    // The book's page sheet (pdf-sheet.ts): every page size is read first, the largest being the
    // default sheet, and every page pdf.js asks for is laid on it.
    const getPage = pdf.getPage.bind(pdf);
    const setting = sheetSetting(book.pdfSheet);
    const sizes = await pageSizes(pdf, getPage);
    if (this.pdf !== pdf) return;
    this.sizes = sizes;
    this.sheet = sheetSize(setting, sizes);
    this.sheetColor = setting.color;
    const sheet = this.sheet;
    pdf.getPage = async (number: number) => {
      const page = await getPage(number);
      layOnSheet(page, sheet);
      return page;
    };
    const bus = new EventBus();
    const links = new PDFLinkService({ eventBus: bus });
    const find = new PDFFindController({ eventBus: bus, linkService: links });
    const viewer = new PDFViewer({
      container: this.container, eventBus: bus, linkService: links, findController: find,
      // Plain pages: no form fields, no editing, no print rendering.
      annotationEditorMode: -1, removePageBorders: true,
    });
    links.setViewer(viewer);
    this.viewer = viewer;
    this.bus = bus;
    this.find = find;
    bus.on('pagechanging', () => { this.schedulePosition(); this.scheduleShownMarks(); });
    bus.on('scalechanging', ({ scale }: { scale: number }) => this.onScale?.(scale, this.zoom === null));
    // Marks follow the text layer: drawn when it is built, and again when a re-render (zoom,
    // layout) has cleared the page's other layers.
    const repaint = ({ pageNumber }: { pageNumber: number }) => this.repaint(pageNumber - 1);
    bus.on('textlayerrendered', repaint);
    bus.on('pagerendered', repaint);
    // The sheet around a page: its fill, and the page's own box the drawing is cut to. Set as the
    // page starts drawing; pdf.js keeps the page element's own style through every re-render.
    bus.on('pagerender', ({ pageNumber }: { pageNumber: number }) => this.dressSheet(pageNumber - 1));
    // pdf.js FindState: FOUND 0, NOT_FOUND 1, WRAPPED 2, PENDING 3.
    type FindCount = { matchesCount?: { current: number; total: number }; state?: number };
    const count = ({ matchesCount, state }: FindCount) => {
      // A running count carries no state: no matches yet is not "no results".
      if (matchesCount) this.onFindCount?.(matchesCount.current, matchesCount.total, state === undefined || state === 3);
    };
    bus.on('updatefindmatchescount', count);
    bus.on('updatefindcontrolstate', count);
    const ready = new Promise<void>(resolve => bus.on('pagesinit', () => resolve(), { once: true }));
    // Every page's size, which the fit is taken from (fitScale), once pdf.js has read them all.
    const sized = new Promise<void>(resolve => bus.on('pagesloaded', () => resolve(), { once: true }));
    // pdf.js sizes every text-layer span by measuring it in a canvas tagged with the document's
    // /Lang, or with no language (TextLayer #getCtx). The spans must resolve fonts the same way;
    // inheriting the app's zh-CN turned the generic `serif` into a CJK face with wide Latin
    // letters, so English lines ran about a fifth past the printed text and selections drifted.
    this.container.lang = '';
    void documentLanguage(pdf).then(lang => { if (this.pdf === pdf) this.container.lang = lang; });
    viewer.setDocument(pdf);
    links.setDocument(pdf, null);
    await ready;
    // The sizes usually follow within moments: fitting once they are known draws the pages once. A
    // document slow to give them is shown at once and fitted again when they come.
    await Promise.race([sized, new Promise(resolve => setTimeout(resolve, 800))]);
    if (this.pdf !== pdf) return;
    this.applyLayout();
    this.goto(page, ratio);
    void sized.then(() => { if (this.pdf === pdf && this.zoom === null) this.fit(); });
  }

  close(): void {
    cancelAnimationFrame(this.reportFrame);
    cancelAnimationFrame(this.markFrame);
    this.hideStage();
    this.viewer?.setDocument(null as unknown as PDFDocumentProxy);
    this.viewer = null;
    this.find = null;
    this.bus = null;
    void this.pdf?.loadingTask.destroy();
    this.pdf = null;
    this.zoom = null;
    this.container.toggleAttribute('data-zoomed', false);
    this.sizes = [];
    this.sheet = null;
    this.resetLanguage();
    this.texts.clear();
    this.marks.clear();
    this.annotations = [];
    this.revealing = '';
    this.container.querySelector('.pdfViewer')?.replaceChildren();
  }

  /**
   * A page on its sheet (pdf-sheet.ts): the sheet's colour fills the page element where the page's
   * own box leaves room, and pdf.js's drawing is cut to that box (styles.css --dr-sheet-clip), so
   * nothing the PDF has outside its box shows in the fill.
   */
  private dressSheet(index: number): void {
    const view = this.viewer?.getPageView(index) as { div: HTMLElement; viewport: Parameters<typeof ownBoxInset>[1]; pdfPage?: PDFPageProxy } | undefined;
    if (!view?.pdfPage) return;
    const clip = this.sheet ? ownBoxInset(view.pdfPage, view.viewport) : '';
    if (clip) view.div.style.setProperty('--dr-sheet-clip', clip);
    else view.div.style.removeProperty('--dr-sheet-clip');
    view.div.style.backgroundColor = this.sheet ? this.sheetColor : '';
  }

  /** The book's annotations; each rendered page redraws its own. */
  setAnnotations(annotations: readonly Annotation[]): void {
    this.annotations = annotations.filter(item => /^page-\d+$/.test(item.href));
    const viewer = this.viewer;
    if (!viewer?.pagesCount) return;
    const pages = new Set([...this.marks.keys(), ...this.annotations.map(item => item.chapter)]);
    for (const page of pages) this.repaint(page);
  }

  private repaint(page: number): void {
    const div = this.viewer?.getPageView(page)?.div as HTMLElement | undefined;
    if (!div?.querySelector('.textLayer')?.childElementCount) { this.marks.delete(page); return; }
    const marks = paintPage(div, this.annotations.filter(item => item.chapter === page));
    if (marks) this.marks.set(page, marks);
    else this.marks.delete(page);
    if (this.revealing && marks?.ranges.has(this.revealing)) this.scrollToMark(this.revealing);
  }

  /** The selection split into anchored page parts (empty outside any page's text). */
  anchors(range: Range): PageAnchor[] { return pageAnchors(this.container, range); }

  /** The page an existing annotation is drawn on and its live range, if that page is rendered. */
  rangeOf(id: string): Range | null {
    for (const marks of this.marks.values()) {
      const range = marks.ranges.get(id);
      if (range) return range;
    }
    return null;
  }

  /** The marked passage under a point: on its blocks, or on the line an underline runs under. */
  markAt(x: number, y: number): string {
    return this.blockAt(x, y, '.dr-pdf-mark', 0);
  }

  /** The note whose tip is under a point (a few pixels of slack: the icon is small). */
  tipAt(x: number, y: number): string {
    return this.blockAt(x, y, '.dr-pdf-note-tip', 3);
  }

  private blockAt(x: number, y: number, selector: string, slack: number): string {
    let found = '';
    for (const { layer } of this.marks.values())
      for (const block of layer.querySelectorAll<HTMLElement>(selector)) {
        const rect = block.getBoundingClientRect();
        // Underlines are thin: their passage is the line above them, as far as a click goes.
        // pdf-marks.ts keeps the line's top as a fraction of the page; the gap below it is a setting.
        const page = block.dataset.lineTop ? block.parentElement?.getBoundingClientRect() : undefined;
        const top = page ? page.top + Number(block.dataset.lineTop) * page.height : rect.top;
        if (x >= rect.left - slack && x <= rect.right + slack && y >= top - slack && y <= rect.bottom + slack) found = block.dataset.id!;
      }
    return found;
  }

  /** The note under the pointer (on its tip or its passage), for the reader's note preview. */
  noteAt(event: Pick<MouseEvent, 'clientX' | 'clientY'>): PdfNote | null {
    const id = this.tipAt(event.clientX, event.clientY) || this.markAt(event.clientX, event.clientY);
    const annotation = id ? this.annotations.find(item => item.id === id) : undefined;
    const range = id ? this.rangeOf(id) : null;
    if (!annotation?.note || !range) return null;
    return { id, range, note: annotation.note, ink: paint(annotation.color, '#ffffff', false).ink };
  }

  /** Shows an annotation's page and, once its text is laid out, brings the passage into view. */
  reveal(annotation: Annotation): void {
    this.revealing = annotation.id;
    this.goto(annotation.chapter);
    if (this.rangeOf(annotation.id)) this.scrollToMark(annotation.id);
  }

  private scrollToMark(id: string): void {
    this.revealing = '';
    if (this.layout.mode !== 'scroll') return;
    const rect = this.rangeOf(id)?.getBoundingClientRect();
    if (!rect?.height) return;
    const view = this.container.getBoundingClientRect();
    // A third of the way down, where the eye lands after a jump.
    this.container.scrollTop += rect.top - view.top - view.height / 3;
  }

  /** The page a node of the viewer belongs to (0-based), or -1. */
  pageOf(node: Node | null): number { return pageOf(node); }

  setLayout(layout: PdfLayout): void {
    if (layout.mode === this.layout.mode && layout.double === this.layout.double) return;
    const { page, ratio } = this.position();
    this.layout = layout;
    if (!this.viewer?.pagesCount) return;
    this.applyLayout();
    this.goto(page, ratio);
  }

  private applyLayout(): void {
    const viewer = this.viewer!;
    viewer.scrollMode = this.layout.mode === 'paged' ? ScrollMode.PAGE : ScrollMode.VERTICAL;
    // Two pages side by side start with page 1 on the left, as the reader's EPUB spreads do.
    viewer.spreadMode = this.layout.mode === 'paged' && this.layout.double ? SpreadMode.ODD : SpreadMode.NONE;
    // Fitted pages turning are laid out without the viewer's padding (styles.css), before they are fitted.
    this.container.dataset.mode = this.layout.mode;
    if (this.zoom === null) this.fit();
    else viewer.currentScale = this.zoom;
  }

  /** Whole pages when turning (fitScale); scrolling fits the width, up to pdf.js's comfortable 125 %. */
  private fit(): void {
    const viewer = this.viewer!;
    const scale = this.layout.mode === 'paged' ? this.fitScale() : 0;
    if (scale > 0) viewer.currentScale = scale;
    else viewer.currentScaleValue = this.layout.mode === 'paged' ? 'page-fit' : 'auto';
  }

  /**
   * The scale at which the book's largest common page fits the view, whole. pdf.js's page-fit fits
   * whichever page is on show when the scale is set, and keeps it for every page: a scanned book
   * whose pages came out a little taller or shorter (883 and 897 points high, alternately) cut off
   * the bottom of its taller pages, and its page turns showed and hid that strip. Sizes found on
   * fewer than a tenth of the pages (a cover, a fold-out) do not count; without a common size, the
   * page on show is fitted, as page-fit does. 0 when nothing is laid out yet.
   */
  private fitScale(): number {
    const viewer = this.viewer!, count = viewer.pagesCount;
    type View = { width: number; height: number; scale: number };
    const unit = (view: View | undefined) => view?.width && view.scale ? { width: view.width / view.scale, height: view.height / view.scale } : null;
    const sizes = new Map<string, { width: number; height: number; pages: number }>();
    for (let index = 0; index < count; index++) {
      const size = unit(viewer.getPageView(index) as View | undefined);
      if (!size) continue;
      const key = `${Math.round(size.width)}x${Math.round(size.height)}`;
      const entry = sizes.get(key) ?? { ...size, pages: 0 };
      entry.pages++;
      sizes.set(key, entry);
    }
    let common: { width: number; height: number }[] = [...sizes.values()].filter(size => size.pages >= count / 10);
    if (!common.length) {
      const shown = unit(viewer.getPageView(Math.max(0, viewer.currentPageNumber - 1)) as View | undefined);
      common = shown ? [shown] : [];
    }
    const { clientWidth, clientHeight } = this.container;
    if (!common.length || !clientWidth || !clientHeight) return 0;
    const width = Math.max(...common.map(size => size.width)) * (this.layout.double ? 2 : 1);
    const height = Math.max(...common.map(size => size.height));
    // A hair under the exact fit: the pages' rounded CSS size must not run a pixel past the view.
    return Math.floor(Math.min(clientWidth / width, clientHeight / height) * 1e4) / 1e4;
  }

  static readonly MIN_ZOOM = 0.25;
  static readonly MAX_ZOOM = 5;

  /** The pages' scale now (1 = the PDF's own size, at 96 dpi). */
  get scale(): number { return this.viewer?.pagesCount ? this.viewer.currentScale : 1; }
  /** The pages fit the view, as the layout chooses (no zoom of the reader's own). */
  get fitted(): boolean { return this.zoom === null; }

  /**
   * Zooms in (steps > 0) or out by pdf.js's own ladder: 10 % a step, rounded to tenths, as its
   * toolbar and Ctrl +/- do (PDFViewer.updateScale). `origin` (client coordinates) stays put.
   */
  zoomBy(steps: number, origin?: [number, number], drawingDelay?: number): void {
    if (!this.viewer?.pagesCount || !steps) return;
    let scale = this.viewer.currentScale;
    for (let i = 0; i < Math.abs(steps); i++)
      scale = steps > 0 ? Math.ceil(+(scale * 1.1).toFixed(2) * 10) / 10 : Math.floor(+(scale / 1.1).toFixed(2) * 10) / 10;
    this.zoomTo(scale, origin, drawingDelay);
  }

  /** Zooms by a continuous factor (a touchpad pinch), keeping `origin` put. */
  zoomByFactor(factor: number, origin?: [number, number], drawingDelay?: number): void {
    if (this.viewer?.pagesCount) this.zoomTo(this.viewer.currentScale * factor, origin, drawingDelay);
  }

  private zoomTo(target: number, origin?: [number, number], drawingDelay?: number): void {
    const viewer = this.viewer!;
    const before = viewer.currentScale;
    const scale = Math.round(Math.max(PdfView.MIN_ZOOM, Math.min(PdfView.MAX_ZOOM, target)) * 100) / 100;
    if (Math.abs(scale - before) < .005) return;
    this.zoom = scale;
    this.container.toggleAttribute('data-zoomed', true);
    // pdf.js takes the origin in its container's offset coordinates (PDFViewer.containerTopLeft is
    // offsetTop / offsetLeft, as its full-window viewer has them), not the client's.
    const box = this.container.getBoundingClientRect();
    const at = origin && [origin[0] - box.left + this.container.offsetLeft, origin[1] - box.top + this.container.offsetTop];
    viewer.updateScale({ scaleFactor: scale / before, origin: at, drawingDelay });
    this.zoom = viewer.currentScale;
  }

  /**
   * Zoomed past the view: the page or spread on show is larger than it (and scrolls). Fitted pages
   * never count: the viewer's padding runs a little past a page-fit page in the hidden overflow.
   */
  private overflows(): boolean {
    const c = this.container;
    return this.zoom !== null && (c.scrollHeight > c.clientHeight + 1 || c.scrollWidth > c.clientWidth + 1);
  }

  /**
   * A zoomed page that turns with the wheel scrolls first: true while the view can still move
   * that way, so the wheel scrolls it instead of turning to the next page.
   */
  scrollsWith(event: WheelEvent): boolean {
    if (this.layout.mode !== 'paged' || !this.overflows()) return false;
    const c = this.container;
    const vertical = Math.abs(event.deltaY) >= Math.abs(event.deltaX) && !event.shiftKey;
    const delta = vertical ? event.deltaY : event.deltaX || event.deltaY;
    if (vertical) return delta < 0 ? c.scrollTop > 0 : c.scrollTop + c.clientHeight < c.scrollHeight - 1;
    return delta < 0 ? c.scrollLeft > 0 : c.scrollLeft + c.clientWidth < c.scrollWidth - 1;
  }

  /** Back to fitting the pages to the view. */
  resetZoom(): void {
    if (this.zoom === null || !this.viewer?.pagesCount) return;
    this.zoom = null;
    this.container.toggleAttribute('data-zoomed', false);
    this.fit();
  }

  goto(page: number, ratio = 0): void {
    const viewer = this.viewer;
    if (!viewer?.pagesCount) return;
    const index = Math.max(0, Math.min(viewer.pagesCount - 1, page));
    const view = viewer.getPageView(index) as { pdfPage?: { view: number[] } } | undefined;
    const box = view?.pdfPage?.view;
    if (this.layout.mode === 'scroll' && box && ratio > 0) {
      // pdf.js's own positioning (an XYZ destination in page units, from the bottom edge): it
      // also records the location the viewer restores after its own scale changes.
      const top = box[3] - Math.max(0, Math.min(1, ratio)) * (box[3] - box[1]);
      viewer.scrollPageIntoView({ pageNumber: index + 1, destArray: [null, { name: 'XYZ' }, null, top, null],
        allowNegativeOffset: true, ignoreDestinationZoom: true });
    } else viewer.scrollPageIntoView({ pageNumber: index + 1 });
    this.schedulePosition();
  }

  /** The page index and how far into it the top of the view is (0 when whole pages are shown). */
  position(): { page: number; ratio: number } {
    const viewer = this.viewer;
    if (!viewer?.pagesCount) return { page: 0, ratio: 0 };
    const page = Math.max(0, viewer.currentPageNumber - 1);
    if (this.layout.mode !== 'scroll') return { page, ratio: 0 };
    const div = viewer.getPageView(page)?.div as HTMLElement | undefined;
    if (!div?.offsetHeight) return { page, ratio: 0 };
    return { page, ratio: Math.max(0, Math.min(1, (this.container.scrollTop - div.offsetTop) / div.offsetHeight)) };
  }

  /** Pages shown at once, from the current one: two in a spread. */
  visiblePages(): number[] {
    const { page } = this.position();
    const spread = this.layout.mode === 'paged' && this.layout.double;
    return spread && page + 1 < this.pages ? [page, page + 1] : [page];
  }

  /** One page (or spread) on, or a screen's height when scrolling. False at either end. */
  turn(direction: number): boolean {
    const viewer = this.viewer;
    if (!viewer?.pagesCount) return false;
    if (this.layout.mode === 'scroll') {
      const before = this.container.scrollTop;
      this.container.scrollBy({ top: direction * this.container.clientHeight * .85 });
      return this.container.scrollTop !== before;
    }
    return direction > 0 ? viewer.nextPage() : viewer.previousPage();
  }

  /**
   * The page or spread on show and the box it fills (client coordinates), when a turn that way can
   * be animated: whole pages, something that way, and the pages on show drawn.
   */
  private turnFrom(direction: number): { views: PageView[]; box: Box; sheetWidth: number } | null {
    const viewer = this.viewer;
    if (!viewer?.pagesCount || this.layout.mode !== 'paged' || this.overflows()) return null;
    const views = this.shownViews();
    if (!views.length || views.some(view => view.renderingState !== RENDERED)) return null;
    const ids = views.map(view => view.id);
    if (direction > 0 ? Math.max(...ids) >= viewer.pagesCount : Math.min(...ids) <= 1) return null;
    const rects: Box[] = views.map(view => view.div.getBoundingClientRect());
    const shown = this.bounds(rects);
    // Pages of the same size land where these are: the stage is then exactly their box, measured,
    // not predicted. (WebView2 lays a centred page on a whole device pixel, 218.67 where the CSS
    // centring gives 218.5 at 150 %; a stage at the predicted place began a device pixel too high.)
    const landing = this.landingBox(ids, direction);
    const same = landing && Math.abs(landing.width - shown.width) < .5 && Math.abs(landing.height - shown.height) < .5;
    const box = this.onPixels(this.within(this.bounds(landing && !same ? [...rects, landing] : rects)), shown);
    return box.width < 1 || box.height < 1 ? null : { views, box, sheetWidth: rects[0].width };
  }

  /**
   * `box` with its edges a whole number of device pixels from the pages on show (`shown`), moved
   * out (or in, at the view's edge). The stage is an iframe, which the compositor puts on whole
   * device pixels: a picture a fraction of a pixel into it was rounded another way than the live
   * page and drawn a pixel above or beside it, from the turn's first frame until it landed.
   */
  private onPixels(box: Box, shown: Box): Box {
    const c = this.container, rect = c.getBoundingClientRect(), ratio = devicePixelRatio || 1;
    const view = { left: rect.left + c.clientLeft, top: rect.top + c.clientTop,
      right: rect.left + c.clientLeft + c.clientWidth, bottom: rect.top + c.clientTop + c.clientHeight };
    // A start edge `gap` CSS px before the pages, or an end edge after them, at whole device pixels
    // (a negative gap: the view cut into the pages), stepped in while it would leave the view.
    const away = (gap: number, fits: (pixels: number) => boolean) => {
      let pixels = Math.ceil(gap * ratio - 1e-3);
      for (let step = 0; step < 4 && !fits(pixels); step++) pixels--;
      return pixels / ratio;
    };
    const left = shown.left - away(shown.left - box.left, n => shown.left - n / ratio >= view.left - 1e-3);
    const top = shown.top - away(shown.top - box.top, n => shown.top - n / ratio >= view.top - 1e-3);
    const shownRight = shown.left + shown.width, shownBottom = shown.top + shown.height;
    const right = shownRight + away(box.left + box.width - shownRight, n => shownRight + n / ratio <= view.right + 1e-3);
    const bottom = shownBottom + away(box.top + box.height - shownBottom, n => shownBottom + n / ratio <= view.bottom + 1e-3);
    return { left, top, width: right - left, height: bottom - top };
  }

  /**
   * Where the page or spread a turn that way shows will lie (client coordinates), before the turn:
   * pdf.js knows every page's size, and paged pages are centred in the view (styles.css), a spread's
   * side by side from its top. The stage covers it as well as the pages on show, so a page of another
   * size (a scan's taller page, a fold-out) is pictured whole as it lands, as the live page is after.
   */
  private landingBox(ids: number[], direction: number): Box | null {
    const viewer = this.viewer!, count = viewer.pagesCount;
    const numbers = !this.layout.double ? [direction > 0 ? ids[0] + 1 : ids[0] - 1]
      : direction > 0 ? [Math.max(...ids) + 1, Math.max(...ids) + 2] : [Math.min(...ids) - 2, Math.min(...ids) - 1];
    // pdf.js sizes a page element in CSS, `round(down, var(--total-scale-factor) * Npx,
    // var(--scale-round-x))` (setLayerDimensions, PDFPageView draw): whole multiples of the CSS
    // pixels that hold whole device pixels, 2px at 150 % display scaling, rounded as CSS rounds.
    // The page ahead is out of the document, so its size is measured on a stand-in sized the same
    // way from its viewport (the one pdf.js has once it read the page; its element may still have
    // the first page's size). turnFrom compares it with the pages on show: equal sizes land in place.
    const shown = this.shownViews()[0]?.div, host = shown?.parentElement;
    if (!shown || !host) return null;
    const probe = document.createElement('div');
    host.append(probe);
    const sizes = numbers.filter(number => number >= 1 && number <= count)
      .map(number => viewer.getPageView(number - 1) as PageView | undefined)
      .filter((view): view is PageView & Required<Pick<PageView, 'viewport'>> => Boolean(view?.viewport?.rawDims)).map(({ div, viewport }) => {
        const round = (axis: 'x' | 'y') => div.style.getPropertyValue(`--scale-round-${axis}`) || shown.style.getPropertyValue(`--scale-round-${axis}`) || '1px';
        const { pageWidth, pageHeight } = viewport.rawDims;
        const [across, down] = viewport.rotation % 180 ? [pageHeight, pageWidth] : [pageWidth, pageHeight];
        // pdf_viewer.css sets --total-scale-factor on `.pdfViewer .page`, from the viewer's --scale-factor.
        probe.style.cssText = `position:absolute;visibility:hidden;margin:0;padding:0;border:0;box-sizing:content-box;` +
          `--total-scale-factor:calc(var(--scale-factor) * ${viewport.userUnit || 1});--scale-round-x:${round('x')};--scale-round-y:${round('y')};` +
          `width:round(down, var(--total-scale-factor) * ${across}px, var(--scale-round-${viewport.rotation % 180 ? 'y' : 'x'}));` +
          `height:round(down, var(--total-scale-factor) * ${down}px, var(--scale-round-${viewport.rotation % 180 ? 'x' : 'y'}))`;
        const rect = probe.getBoundingClientRect();
        return { width: rect.width, height: rect.height };
      });
    probe.remove();
    if (!sizes.length) return null;
    const c = this.container, rect = c.getBoundingClientRect();
    const width = sizes.reduce((sum, size) => sum + size.width, 0), height = Math.max(...sizes.map(size => size.height));
    const left = rect.left + c.clientLeft + (c.clientWidth - width) / 2;
    // Taller than the view, the page is scrolled to its top.
    const top = rect.top + c.clientTop + (height > c.clientHeight ? 0 : (c.clientHeight - height) / 2);
    return { left, top, width, height };
  }

  private bounds(boxes: Box[]): Box {
    const left = Math.min(...boxes.map(box => box.left)), top = Math.min(...boxes.map(box => box.top));
    return { left, top, width: Math.max(...boxes.map(box => box.left + box.width)) - left, height: Math.max(...boxes.map(box => box.top + box.height)) - top };
  }

  /** `box` cut to the view: the live pages show no more than that, and the stage must not either. */
  private within(box: Box): Box {
    const c = this.container, rect = c.getBoundingClientRect();
    const left = Math.max(box.left, rect.left + c.clientLeft), top = Math.max(box.top, rect.top + c.clientTop);
    const right = Math.min(box.left + box.width, rect.left + c.clientLeft + c.clientWidth);
    const bottom = Math.min(box.top + box.height, rect.top + c.clientTop + c.clientHeight);
    return { left, top, width: Math.max(0, right - left), height: Math.max(0, bottom - top) };
  }

  /**
   * Turns the live view one page or spread and waits (a while at most) until pdf.js has drawn it; it
   * has usually drawn the page ahead already. False when there was nothing that way.
   */
  private async advance(viewer: PDFViewer, direction: number): Promise<boolean> {
    if (this.viewer !== viewer || !(direction > 0 ? viewer.nextPage() : viewer.previousPage())) return false;
    await this.whenRendered(viewer, this.shownViews(), 1500);
    if (this.viewer !== viewer) return false;
    // Drawn ahead out of the document, its marks measured nothing (repaintShown).
    this.repaintShown();
    return true;
  }

  /**
   * Sets up a page turn run by the reader's page motion (motion.ts): the stage covers the page or
   * spread on show with a picture of it in its frame, which the motion copies as it would a chapter
   * frame, and `update` turns the live view and pictures the destination there. Null when there is
   * nothing to animate (see turnFrom); the caller then turns at once. endTurn takes the stage away.
   */
  async turnStage(direction: number): Promise<PdfTurnStage | null> {
    const viewer = this.viewer, from = this.turnFrom(direction), host = this.container.parentElement;
    if (!viewer || !from || !host) return null;
    const stage = this.ensureStage(host);
    const doc = await stage.doc;
    if (this.viewer !== viewer) return null;
    const { box } = from;
    this.placeStage(stage.element, host, box);
    const paint = () => doc.body.replaceChildren(this.picture(doc, this.shownViews(), box, 'pdf-picture'));
    paint();
    stage.element.style.visibility = 'visible';
    const update = async () => { if (await this.advance(viewer, direction)) paint(); };
    return { element: stage.element, spread: this.layout.double && from.views.length === 2, sheetWidth: from.sheetWidth, update };
  }

  /**
   * Slides, covers or fades the pages with `strip` (pdf-strip.ts), on pictures in this document: the
   * turn starts at once, and a turn taken mid-turn carries on from where the pages are. False when
   * there is nothing to animate (see turnFrom); the caller then turns at once.
   */
  async stripTurn(strip: PdfStrip, mode: PdfStripMode, direction: number, duration: number): Promise<boolean> {
    const viewer = this.viewer, host = this.container.parentElement;
    if (!viewer?.pagesCount || !host || this.layout.mode !== 'paged') return false;
    // Pages already moving keep the box they started in.
    const box = strip.active && this.stripBox ? this.stripBox : this.turnFrom(direction)?.box;
    if (!box) return false;
    const stage = this.ensureStage(host);
    if (!strip.active) {
      this.placeStage(stage.element, host, box);
      stage.element.dataset.strip = '';
      stage.element.style.visibility = 'visible';
    }
    this.stripBox = box;
    const picture = () => this.picture(document, this.shownViews(), box, 'motion-page pdf-picture');
    await strip.turn(stage.element, mode, direction, duration, picture,
      async () => await this.advance(viewer, direction) ? picture() : null,
      () => { this.stripBox = null; this.hideStage(); });
    return true;
  }

  /** Takes the turn stage away, showing the live pages again. */
  endTurn(): void { this.hideStage(); }

  private ensureStage(host: HTMLElement): NonNullable<PdfView['stage']> {
    if (this.stage?.element.parentElement === host) return this.stage;
    this.stage?.element.remove();
    const element = document.createElement('div');
    element.className = 'pdf-turn-stage';
    element.setAttribute('aria-hidden', 'true');
    element.style.visibility = 'hidden';
    const frame = document.createElement('iframe');
    // ReaderMotion turns the page shown by the #book-frame in the element it is given (motion.ts
    // change). The chapter frame comes first in the document, so getElementById still finds it.
    frame.id = 'book-frame';
    // Not sandboxed: WebView2 never presents what is drawn into a canvas in a sandboxed frame (the
    // pictures stayed blank sheets). The stage only ever holds what picture() builds: page pixels
    // and this view's own marks layer, no scripts and nothing from the PDF's text.
    frame.tabIndex = -1;
    element.append(frame);
    host.append(element);
    const doc = new Promise<Document>(resolve => { frame.onload = () => resolve(frame.contentDocument!); });
    frame.srcdoc = STAGE_DOCUMENT;
    this.stage = { element, frame, doc };
    return this.stage;
  }

  /** Lays the stage exactly over `box`, in the coordinates of `host`. */
  private placeStage(element: HTMLElement, host: HTMLElement, box: Box): void {
    const origin = host.getBoundingClientRect();
    Object.assign(element.style, { left: `${box.left - origin.left}px`, top: `${box.top - origin.top}px`,
      width: `${box.width}px`, height: `${box.height}px` });
  }

  private hideStage(): void {
    if (!this.stage) return;
    this.stage.element.style.visibility = 'hidden';
    delete this.stage.element.dataset.strip;
    delete this.stage.element.dataset.mode;
    // The pictures hold page-sized bitmaps.
    for (const picture of this.stage.element.querySelectorAll(':scope > .pdf-picture')) picture.remove();
    this.stage.frame.contentDocument?.body?.replaceChildren();
  }

  /**
   * A picture of the pages, made in `doc`, as large as `box` (client coordinates of the page or
   * spread the turn started from) with each page at its place in it: every canvas pdf.js drew, and
   * the marks layer over it.
   */
  private picture(doc: Document, views: PageView[], box: Box, className: string): HTMLElement {
    const gap = getComputedStyle(document.documentElement).getPropertyValue('--pdf-underline-gap').trim();
    if (gap && doc !== document) doc.documentElement.style.setProperty('--pdf-underline-gap', gap);
    const picture = doc.createElement('div');
    picture.className = className;
    for (const view of views) {
      const rect = view.div.getBoundingClientRect();
      const page = doc.createElement('div');
      page.className = 'pdf-picture-page';
      page.style.cssText = `left:${rect.left - box.left}px;top:${rect.top - box.top}px;width:${rect.width}px;height:${rect.height}px`;
      // The live page's own shadow, as the theme draws it: in a spread, the right page's shadow is
      // the seam on the left page. It is part of the pages, so a page turned over it covers it.
      page.style.boxShadow = getComputedStyle(view.div).boxShadow;
      // The page's sheet (dressSheet): its fill around the page, and the drawing cut to the page's box.
      page.style.backgroundColor = getComputedStyle(view.div).backgroundColor;
      const wrapper = view.div.querySelector<HTMLElement>('.canvasWrapper');
      const drawing = doc.createElement('div');
      drawing.style.cssText = `position:absolute;inset:0;clip-path:${wrapper ? getComputedStyle(wrapper).clipPath : 'none'}`;
      page.append(drawing);
      for (const canvas of view.div.querySelectorAll<HTMLCanvasElement>('.canvasWrapper canvas')) {
        const at = canvas.getBoundingClientRect();
        // A canvas pdf.js keeps hidden while it draws a replacement has no box.
        if (!canvas.width || !canvas.height || !at.width || !at.height) continue;
        const copy = doc.createElement('canvas');
        copy.width = canvas.width;
        copy.height = canvas.height;
        copy.style.cssText = `left:${at.left - rect.left}px;top:${at.top - rect.top}px;width:${at.width}px;height:${at.height}px`;
        try { copy.getContext('2d')?.drawImage(canvas, 0, 0); } catch { /* A lost context leaves the sheet white. */ }
        drawing.append(copy);
      }
      const marks = view.div.querySelector(':scope > .dr-pdf-marks');
      if (marks) page.append(doc.importNode(marks, true));
      picture.append(page);
    }
    return picture;
  }

  /** Waits (at most `timeout` ms) until the views are drawn, with their text layers if they carry marks. */
  private async whenRendered(viewer: PDFViewer, views: PageView[], timeout: number): Promise<void> {
    const end = performance.now() + timeout;
    const done = () => views.every(view => view.renderingState === RENDERED &&
      (!this.annotations.some(item => item.chapter === view.id - 1) || view.div.querySelector('.textLayer .endOfContent')));
    while (!done() && performance.now() < end && this.viewer === viewer)
      await new Promise(resolve => setTimeout(resolve, 16));
  }

  /** pdf.js's views of the page or spread in the viewer now, in reading order. */
  private shownViews(): PageView[] {
    const viewer = this.viewer;
    if (!viewer) return [];
    return [...this.container.querySelectorAll<HTMLElement>('.pdfViewer .page')]
      .map(div => viewer.getPageView(Number(div.dataset.pageNumber) - 1) as PageView | undefined)
      .filter((view): view is PageView => Boolean(view?.div?.isConnected));
  }

  private scheduleShownMarks(): void {
    if (this.layout.mode !== 'paged') return;
    cancelAnimationFrame(this.markFrame);
    this.markFrame = requestAnimationFrame(() => this.repaintShown());
  }

  /**
   * Turning pages, pdf.js draws the page ahead while it is out of the document, where its marks
   * measure nothing (paintPage); they are drawn again once the page is shown.
   */
  private repaintShown(): void {
    for (const view of this.shownViews())
      if (this.annotations.some(item => item.chapter === view.id - 1)) this.repaint(view.id - 1);
  }

  /**
   * Highlights every match of `query` and shows the first one on or after `page`. `flash` is a
   * landing from the book-wide results: the match pulses once it is drawn (styles.css).
   */
  search(query: string, page: number, flash = false): void {
    if (!this.bus || !query) return;
    this.goto(page);
    this.findText(query, false, false);
    clearTimeout(this.flashTimer);
    this.container.toggleAttribute('data-search-flash', false);
    if (!flash) return;
    // Re-adding the attribute restarts the animation on the newly selected match.
    void this.container.offsetWidth;
    this.container.toggleAttribute('data-search-flash', true);
    this.flashTimer = setTimeout(() => this.container.toggleAttribute('data-search-flash', false), 5000);
  }

  /** The Ctrl F find bar (find-bar.ts): a new search, or the next / previous match of it. */
  findText(query: string, again: boolean, previous: boolean): void {
    this.bus?.dispatch('find', { source: this, type: again ? 'again' : '', query, caseSensitive: false, entireWord: false,
      highlightAll: true, findPrevious: previous, matchDiacritics: false });
  }

  clearSearch(): void {
    clearTimeout(this.flashTimer);
    this.container.toggleAttribute('data-search-flash', false);
    this.bus?.dispatch('findbarclose', { source: this });
  }

  /** Text of one page, cached; empty until read (see prefetch). */
  text(page: number): string { return this.texts.get(page) ?? ''; }

  async prefetch(pages: number[]): Promise<void> {
    const pdf = this.pdf;
    for (const page of pages) {
      if (!pdf || this.texts.has(page) || page < 0 || page >= pdf.numPages) continue;
      try { this.texts.set(page, await pageText(pdf, page)); } catch { this.texts.set(page, ''); }
      if (this.texts.size > 64) this.texts.delete(this.texts.keys().next().value!);
    }
  }

  private schedulePosition(): void {
    cancelAnimationFrame(this.reportFrame);
    this.reportFrame = requestAnimationFrame(() => {
      if (!this.viewer?.pagesCount) return;
      const { page, ratio } = this.position();
      this.onPosition?.(page, ratio);
    });
  }
}
