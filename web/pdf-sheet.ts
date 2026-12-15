// One sheet size for every page of a PDF. Scans often come out a little taller or wider from page
// to page; shown as they are, the pages jump in size as they turn. With a sheet, each page is laid
// on a sheet of the chosen size, centred: a smaller page is filled out around with the sheet's
// colour, a larger one cut to it. The setting is the book's own (Book.pdfSheet, saved by the engine's
// Library::save_pdf_sheet); by default it is on, with the book's largest page size and white.
//
// pdf.js lays out and draws a page from its `view` box (PDFPageProxy.view, the crop box in PDF
// units): the canvas, the text layer, links and every position follow from the viewport built on
// it. Giving each page a box of the sheet's size around its own centre therefore makes pdf.js draw
// the page on the sheet, with text and marks still in step with the pixels. The page's own box is
// kept to clip what is drawn outside it (styles.css, --dr-sheet-clip) and to fill the rest.
import type { PDFDocumentProxy, PDFPageProxy } from 'pdfjs-dist';
import type { PdfSheet } from './types.ts';

/** A page size as shown (rotation applied), in PDF points, and how many pages have it. */
export interface PageSize { width: number; height: number; pages: number }

export const DEFAULT_SHEET: PdfSheet = { enabled: true, size: null, color: '#ffffff' };

/** The book's saved setting, with the defaults for anything missing. */
export function sheetSetting(saved: Partial<PdfSheet> | undefined): PdfSheet {
  return {
    enabled: saved?.enabled ?? DEFAULT_SHEET.enabled,
    size: saved?.size && saved.size.width > 0 && saved.size.height > 0 ? { width: saved.size.width, height: saved.size.height } : null,
    color: typeof saved?.color === 'string' && /^#[0-9a-f]{6}$/i.test(saved.color) ? saved.color.toLowerCase() : DEFAULT_SHEET.color,
  };
}

/** The page's own box, as the PDF gives it, before any sheet. */
const own = new WeakMap<PDFPageProxy, number[]>();

/** A page's size as shown: its box turned by its /Rotate, times its user unit. */
function shownSize(page: PDFPageProxy, view: number[]): { width: number; height: number } {
  const width = Math.abs(view[2] - view[0]) * (page.userUnit || 1), height = Math.abs(view[3] - view[1]) * (page.userUnit || 1);
  return page.rotate % 180 ? { width: height, height: width } : { width, height };
}

/**
 * Every page size in the document, largest (by area) first; sizes within half a point of each other
 * are one. Reads every page's dictionary, as pdf.js's viewer does once a document is open.
 */
export async function pageSizes(pdf: PDFDocumentProxy, getPage = pdf.getPage.bind(pdf)): Promise<PageSize[]> {
  const sizes = new Map<string, PageSize>();
  const pages = await Promise.all(Array.from({ length: pdf.numPages }, (_, index) => getPage(index + 1)));
  for (const page of pages) {
    const { width, height } = shownSize(page, own.get(page) ?? page.view);
    const key = `${Math.round(width)}x${Math.round(height)}`;
    const size = sizes.get(key) ?? { width: Math.round(width * 100) / 100, height: Math.round(height * 100) / 100, pages: 0 };
    size.pages++;
    sizes.set(key, size);
  }
  return [...sizes.values()].sort((a, b) => b.width * b.height - a.width * a.height || b.pages - a.pages);
}

/** The sheet the pages are laid on (points, as shown), or null when they keep their own sizes. */
export function sheetSize(setting: PdfSheet, sizes: readonly PageSize[]): { width: number; height: number } | null {
  if (!setting.enabled) return null;
  return setting.size ?? (sizes[0] ? { width: sizes[0].width, height: sizes[0].height } : null);
}

/**
 * Gives the page a box of the sheet's size around its own box's centre (or its own box back, with
 * no sheet). The box is in the page's unrotated units, so a rotated page's sheet is turned with it.
 */
export function layOnSheet(page: PDFPageProxy, sheet: { width: number; height: number } | null): void {
  if (!own.has(page)) own.set(page, page.view.slice());
  const view = own.get(page)!;
  let box = view;
  if (sheet) {
    const unit = page.userUnit || 1;
    const [width, height] = page.rotate % 180 ? [sheet.height / unit, sheet.width / unit] : [sheet.width / unit, sheet.height / unit];
    const x = (view[0] + view[2]) / 2, y = (view[1] + view[3]) / 2;
    box = [x - width / 2, y - height / 2, x + width / 2, y + height / 2];
  }
  Object.defineProperty(page, 'view', { configurable: true, get: () => box });
}

/**
 * Where the page's own box lies on its sheet, as the insets of a CSS `clip-path: inset()` in percent
 * of the sheet (none when the page covers the sheet), for the viewport pdf.js laid the page out by.
 */
export function ownBoxInset(page: PDFPageProxy, viewport: { width: number; height: number; convertToViewportPoint(x: number, y: number): number[] }): string {
  const view = own.get(page);
  if (!view || !viewport.width || !viewport.height) return '';
  const [x1, y1] = viewport.convertToViewportPoint(view[0], view[1]);
  const [x2, y2] = viewport.convertToViewportPoint(view[2], view[3]);
  const percent = (value: number, total: number) => `${Math.max(0, Math.round(value / total * 1e4) / 100)}%`;
  const left = Math.min(x1, x2), right = Math.max(x1, x2), top = Math.min(y1, y2), bottom = Math.max(y1, y2);
  const insets = [percent(top, viewport.height), percent(viewport.width - right, viewport.width),
    percent(viewport.height - bottom, viewport.height), percent(left, viewport.width)];
  return insets.every(inset => inset === '0%') ? '' : `inset(${insets.join(' ')})`;
}

/** A size for people: millimetres, to the millimetre. */
export function sizeLabel(size: { width: number; height: number }): string {
  const mm = (points: number) => Math.round(points * 25.4 / 72);
  return `${mm(size.width)} × ${mm(size.height)} mm`;
}

export const pointsFromMm = (mm: number) => mm * 72 / 25.4;
export const mmFromPoints = (points: number) => points * 25.4 / 72;
