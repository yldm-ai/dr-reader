// PDF books are rendered with pdf.js (Mozilla, Apache-2.0, https://github.com/mozilla/pdf.js).
// This module opens a book's private PDF copy (engine/src/pdf.cpp import_pdf) and, once after
// import, reads what the engine cannot: page count, outline, author, cover and page text.
import { getDocument, GlobalWorkerOptions } from 'pdfjs-dist';
import type { PDFDocumentProxy } from 'pdfjs-dist';
import workerUrl from 'pdfjs-dist/build/pdf.worker.min.mjs?url';
import { call } from './bridge.ts';
import type { Book } from './types.ts';

// A same-origin module worker; the page's CSP allows no blob: workers.
GlobalWorkerOptions.workerSrc = workerUrl;

/** Copied next to index.html by vite.config.ts (pdfjsAssets). */
const assets = new URL('./pdfjs/', document.baseURI).href;

export function pdfUrl(book: Book): string {
  return `https://books.dr-reader.local/${book.id}/${encodeURIComponent(book.file || 'book.pdf')}`;
}

export function openPdf(book: Book): Promise<PDFDocumentProxy> {
  return getDocument({
    url: pdfUrl(book),
    // CJK text needs the predefined CMaps; the 14 standard fonts are not embedded in many PDFs.
    cMapUrl: `${assets}cmaps/`,
    cMapPacked: true,
    standardFontDataUrl: `${assets}standard_fonts/`,
    wasmUrl: `${assets}wasm/`,
    iccUrl: `${assets}iccs/`,
    enableXfa: false,
  }).promise;
}

/** One page's text in reading order, as the text layer has it: items joined, line ends kept. */
export async function pageText(pdf: PDFDocumentProxy, page: number): Promise<string> {
  const content = await (await pdf.getPage(page + 1)).getTextContent();
  let text = '';
  for (const item of content.items) {
    if (!('str' in item)) continue;
    text += item.str;
    if (item.hasEOL) text += '\n';
  }
  return text.replace(/[ \t]+\n/g, '\n').trim();
}

interface OutlineEntry { title: string; page: number; depth: number }
/** The fields of pdf.js's outline items read here (PDFDocumentProxy.getOutline). */
interface OutlineItem { title?: string; dest?: string | unknown[] | null; items?: OutlineItem[] }

async function outline(pdf: PDFDocumentProxy): Promise<OutlineEntry[]> {
  const entries: OutlineEntry[] = [];
  const visit = async (items: OutlineItem[] | null | undefined, depth: number): Promise<void> => {
    for (const item of items ?? []) {
      if (entries.length >= 10000 || depth > 32) return;
      let page = -1;
      try {
        const destination = typeof item.dest === 'string' ? await pdf.getDestination(item.dest) : item.dest;
        if (Array.isArray(destination) && destination[0])
          page = typeof destination[0] === 'number' ? destination[0] : await pdf.getPageIndex(destination[0]);
      } catch { /* A broken destination drops only this entry. */ }
      if (page >= 0 && item.title?.trim()) entries.push({ title: item.title.trim(), page, depth });
      await visit(item.items, depth + 1);
    }
  };
  await visit(await pdf.getOutline().catch((): null => null) as OutlineItem[] | null, 0);
  return entries;
}

/** Room in one host message (256 KiB, app/src/webview.cpp) for the cover and the outline. */
const coverLimit = 150 * 1024, outlineLimit = 80 * 1024;

/** The first page as a JPEG data URL about as large as a library cover is shown. */
async function cover(pdf: PDFDocumentProxy): Promise<string> {
  const page = await pdf.getPage(1);
  const base = page.getViewport({ scale: 1 });
  const viewport = page.getViewport({ scale: Math.min(3, 600 / Math.max(1, base.width)) });
  const canvas = document.createElement('canvas');
  canvas.width = Math.ceil(viewport.width);
  canvas.height = Math.ceil(viewport.height);
  const context = canvas.getContext('2d')!;
  context.fillStyle = '#fff';
  context.fillRect(0, 0, canvas.width, canvas.height);
  await page.render({ canvas, canvasContext: context, viewport }).promise;
  page.cleanup();
  // Dense pages compress poorly; lower the quality until the cover fits its share of the message.
  for (const quality of [.85, .7, .55, .4]) {
    const image = canvas.toDataURL('image/jpeg', quality);
    if (image.length <= coverLimit) return image;
  }
  return '';
}

/** Outline entries that fit their share of the message; long outlines lose their deepest levels first. */
function fitOutline(entries: OutlineEntry[]): OutlineEntry[] {
  const size = (list: OutlineEntry[]) => new TextEncoder().encode(JSON.stringify(list)).length;
  let list = entries;
  for (let depth = 32; depth > 0 && size(list) > outlineLimit; depth--) list = list.filter(entry => entry.depth < depth);
  while (list.length && size(list) > outlineLimit) list = list.slice(0, Math.floor(list.length * .8));
  return list;
}

/**
 * Reads a newly imported PDF and gives the engine its pages (engine/src/pdf.cpp,
 * Library::save_pdf_text and save_pdf_index). Text goes in batches: the host takes messages of
 * up to 256 KiB (app/src/webview.cpp).
 */
export async function indexPdf(book: Book, progress?: (done: number, total: number) => void): Promise<Book> {
  const pdf = await openPdf(book);
  try {
    const pages = pdf.numPages;
    let batch: string[] = [], start = 0, bytes = 0, characters = 0;
    const send = async () => {
      if (batch.length) await call('pdf.text', { id: book.id, start, texts: batch });
      start += batch.length;
      batch = [];
      bytes = 0;
    };
    for (let page = 0; page < pages; page++) {
      let text = '';
      try { text = await pageText(pdf, page); } catch { /* An unreadable page stays empty. */ }
      characters += text.replace(/\s/g, '').length;
      // UTF-8 can take three bytes per UTF-16 unit; JSON escaping adds a little more.
      const size = text.length * 3 + 16;
      if (bytes + size > 150 * 1024) await send();
      // A single page past the limit keeps its beginning; such pages are tables of numbers.
      batch.push(size > 150 * 1024 ? text.slice(0, 48 * 1024) : text);
      bytes += Math.min(size, 150 * 1024);
      progress?.(page + 1, pages);
    }
    await send();
    const metadata = await pdf.getMetadata().catch((): null => null);
    const info = (metadata?.info ?? {}) as Record<string, unknown>;
    const text = (value: unknown) => typeof value === 'string' ? value.trim() : '';
    let image = '';
    try { image = await cover(pdf); } catch { /* The library then shows the title card. */ }
    // Under about ten characters per page there is no usable text layer: a scan.
    const scanned = characters < pages * 10;
    return await call<Book>('pdf.index', {
      id: book.id, pages, toc: fitOutline(await outline(pdf)), author: text(info.Author).slice(0, 500),
      embeddedTitle: text(info.Title).slice(0, 500), cover: image, scanned,
    });
  } finally {
    await pdf.loadingTask.destroy();
  }
}
