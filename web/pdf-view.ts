// The reader's PDF view: pdf.js's own PDFViewer (Mozilla, Apache-2.0) with its text layer, link
// service and find controller, used as in pdf.js's examples/components/simpleviewer.mjs. Pages
// keep their original layout; the reading settings choose continuous scrolling, one page or a
// two-page spread. Positions use the engine's model: chapter = page index, ratio = how far down
// that page the view is.
import type { PDFDocumentProxy } from 'pdfjs-dist';
import { EventBus, PDFFindController, PDFLinkService, PDFViewer, ScrollMode, SpreadMode } from 'pdfjs-dist/web/pdf_viewer.mjs';
import 'pdfjs-dist/web/pdf_viewer.css';
import { openPdf, pageText } from './pdf-document.ts';
import type { Book } from './types.ts';

export interface PdfLayout { mode: 'scroll' | 'paged'; double: boolean }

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
  }

  get pages(): number { return this.pdf?.numPages ?? 0; }
  get open(): boolean { return Boolean(this.viewer); }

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
    const ready = new Promise<void>(resolve => bus.on('pagesinit', () => resolve(), { once: true }));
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
    this.texts.clear();
    this.container.querySelector('.pdfViewer')?.replaceChildren();
  }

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
