/**
 * Decode before a page moves. `load`/fonts.ready do not guarantee decoded pixels, and scrolling
 * a pooled iframe can otherwise put a large JPEG's first decode in the middle of a turn.
 * Retain original-resolution bitmaps for this session: no downsampling, eviction or book writes.
 * calibre's iframe.content_loaded / paged_mode.fit_images likewise settle content before layout;
 * this is an independent browser decode/retention implementation, not copied calibre code.
 */
const bitmaps = new Map<string, Promise<ImageBitmap | undefined>>();
const sources = new Map<string, Promise<boolean>>();
const documents = new WeakMap<Document, Promise<ImageReadiness>>();
/** Above this size the page shell is already the stable texture; a second layer only thrashes GPU tiles. */
const MAX_IMAGE_LAYER_PIXELS = 4_000_000;
export interface ImageReadiness { images: number; failed: number; visible: number }
const hints = new WeakMap<Document, { key: string; visible: number }>();

function abortable<T>(promise: Promise<T>, signal?: AbortSignal): Promise<T> {
  if (!signal) return promise;
  if (signal.aborted) return Promise.reject(new DOMException('Image preparation cancelled', 'AbortError'));
  return new Promise((resolve, reject) => {
    const abort = () => reject(new DOMException('Image preparation cancelled', 'AbortError'));
    signal.addEventListener('abort', abort, { once: true });
    promise.then(resolve, reject).finally(() => signal.removeEventListener('abort', abort));
  });
}

async function decodeSource(image: HTMLImageElement, source: string): Promise<boolean> {
  let timer: ReturnType<typeof setTimeout> | undefined;
  try {
    await Promise.race([image.decode(), new Promise<never>((_, reject) => {
      timer = setTimeout(() => reject(new Error('Image decode timed out')), 4000);
    })]);
    if (!image.naturalWidth || !image.naturalHeight) return false;
    const key = `${source}|${image.naturalWidth}x${image.naturalHeight}`;
    if (!bitmaps.has(key) && typeof createImageBitmap === 'function') {
      // ImageBitmap owns decoded pixels even after a chapter's iframe is replaced. Failed/SVG
      // bitmap creation is optional: the decoded DOM image remains usable in those browsers.
      bitmaps.set(key, createImageBitmap(image).catch((): undefined => { bitmaps.delete(key); return undefined; }));
    }
    await bitmaps.get(key);
    return true;
  } catch { return false; }
  finally { clearTimeout(timer); }
}

function decode(image: HTMLImageElement): Promise<boolean> {
  const source = image.currentSrc || image.src;
  if (!source) return Promise.resolve(false);
  let pending = sources.get(source);
  if (!pending) {
    // Every snapshot of a chapter contains its own <img> elements. Decode and retain the source
    // once across those documents; otherwise a reservoir of resident page positions repeatedly
    // queues the same full-resolution picture and competes with the foreground animation.
    pending = decodeSource(image, source);
    sources.set(source, pending);
  }
  return pending;
}

export function preparePageImages(doc: Document, signal?: AbortSignal, promote = false): Promise<ImageReadiness> {
  const images = [...doc.images];
  let ready = documents.get(doc);
  if (!ready) {
    for (const image of images) { image.loading = 'eager'; image.decoding = 'async'; }
    ready = (async () => {
      const probes: HTMLImageElement[] = [];
      // SVG <image> resources do not occur in document.images. Use the document's own Image
      // constructor so its resource policy continues to apply (never bypass the book's CSP).
      for (const svg of doc.querySelectorAll<SVGImageElement>('svg image')) {
        const href = svg.href.baseVal;
        if (!href || !doc.defaultView) continue;
        try {
          const probe = new doc.defaultView.Image();
          probe.decoding = 'async'; probe.src = new URL(href, doc.baseURI).href;
          probes.push(probe);
        } catch { /* A malformed optional image must not prevent reading the chapter. */ }
      }
      const pending = [...images, ...probes];
      let next = 0, failed = 0;
      await Promise.all(Array.from({ length: Math.min(4, pending.length) }, async () => {
        while (next < pending.length) {
          if (signal?.aborted) throw new DOMException('Image preparation cancelled', 'AbortError');
          if (!await decode(pending[next++])) failed++;
        }
      }));
      return { images: pending.length, failed, visible: 0 };
    })();
    documents.set(doc, ready);
  }
  const prepared = abortable(ready, signal);
  return promote ? prepared.then(report => ({ ...report, visible: promoteImages(doc) })) : prepared;
}

function promoteImages(doc: Document): number {
  const view = doc.defaultView;
  if (!view) return 0;
  const key = `${view.scrollX}|${view.scrollY}|${view.innerWidth}|${view.innerHeight}`;
  const previous = hints.get(doc);
  if (previous?.key === key) return previous.visible;
  // Read geometry once after decode, then apply hints in a separate pass. Only viewport pictures
  // that fit in a normal compositor tile become layers. A 12 MP photograph already travels in the
  // page shell's layer; promoting it separately creates a second giant texture and more GPU work.
  const images = [...doc.images];
  const visible = new Set([...images, ...doc.querySelectorAll<SVGImageElement>('svg image')].filter(image => {
    const rect = image.getBoundingClientRect();
    return rect.right > -32 && rect.left < view.innerWidth + 32 && rect.bottom > -32 && rect.top < view.innerHeight + 32;
  }));
  for (const image of images) image.style.willChange = visible.has(image) &&
    image.naturalWidth * image.naturalHeight <= MAX_IMAGE_LAYER_PIXELS ? 'transform' : 'auto';
  hints.set(doc, { key, visible: visible.size });
  return visible.size;
}

export const retainedImageCount = () => bitmaps.size;
