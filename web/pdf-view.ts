// The reader's PDF view: pdf.js's own PDFViewer (Mozilla, Apache-2.0) with its text layer, link
// service and find controller, used as in pdf.js's examples/components/simpleviewer.mjs. Pages
// keep their original layout; the reading settings choose continuous scrolling, one page or a
// two-page spread. Positions use the engine's model: chapter = page index, ratio = how far down
// that page the view is.
import type { PDFDocumentProxy } from 'pdfjs-dist';
import { EventBus, PDFFindController, PDFLinkService, PDFViewer, ScrollMode, SpreadMode } from 'pdfjs-dist/web/pdf_viewer.mjs';
import 'pdfjs-dist/web/pdf_viewer.css';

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
import { pageAnchors, paintPage, pageOf } from './pdf-marks.ts';
import type { PageAnchor, PageMarks } from './pdf-marks.ts';
import { paint } from './highlight-colors.ts';
import type { Annotation, Book } from './types.ts';

export interface PdfLayout { mode: 'scroll' | 'paged'; double: boolean }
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

  constructor(container: HTMLDivElement) {
    this.container = container;
    // A string scale ("page-fit", "auto") is resolved once; follow window and sidebar changes.
    this.resize = new ResizeObserver(() => {
      if (this.viewer?.pagesCount) this.viewer.currentScaleValue = this.scaleValue();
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
    bus.on('pagechanging', () => this.schedulePosition());
    // Marks follow the text layer: drawn when it is built, and again when a re-render (zoom,
    // layout) has cleared the page's other layers.
    const repaint = ({ pageNumber }: { pageNumber: number }) => this.repaint(pageNumber - 1);
    bus.on('textlayerrendered', repaint);
    bus.on('pagerendered', repaint);
    const ready = new Promise<void>(resolve => bus.on('pagesinit', () => resolve(), { once: true }));
    // pdf.js sizes every text-layer span by measuring it in a canvas tagged with the document's
    // /Lang, or with no language (TextLayer #getCtx). The spans must resolve fonts the same way;
    // inheriting the app's zh-CN turned the generic `serif` into a CJK face with wide Latin
    // letters, so English lines ran about a fifth past the printed text and selections drifted.
    this.container.lang = '';
    void documentLanguage(pdf).then(lang => { if (this.pdf === pdf) this.container.lang = lang; });
    viewer.setDocument(pdf);
    links.setDocument(pdf, null);
    await ready;
    if (this.pdf !== pdf) return;
    this.applyLayout();
    this.goto(page, ratio);
  }

  close(): void {
    cancelAnimationFrame(this.reportFrame);
    this.viewer?.setDocument(null as unknown as PDFDocumentProxy);
    this.viewer = null;
    this.find = null;
    this.bus = null;
    void this.pdf?.loadingTask.destroy();
    this.pdf = null;
    this.resetLanguage();
    this.texts.clear();
    this.marks.clear();
    this.annotations = [];
    this.revealing = '';
    this.container.querySelector('.pdfViewer')?.replaceChildren();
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
    viewer.currentScaleValue = this.scaleValue();
    this.container.dataset.mode = this.layout.mode;
  }

  /** Whole pages when turning; scrolling fits the width, up to pdf.js's comfortable 125 %. */
  private scaleValue(): string { return this.layout.mode === 'paged' ? 'page-fit' : 'auto'; }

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

  /** Highlights every match of `query` and shows the first one on or after `page`. */
  search(query: string, page: number): void {
    if (!this.bus || !query) return;
    this.goto(page);
    this.bus.dispatch('find', { source: this, type: '', query, caseSensitive: false, entireWord: false,
      highlightAll: true, findPrevious: false, matchDiacritics: false });
  }

  clearSearch(): void {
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
