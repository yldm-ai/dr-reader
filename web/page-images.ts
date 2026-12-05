/**
 * Decode before a page moves. `load`/fonts.ready do not guarantee decoded pixels, and scrolling
 * a pooled iframe can otherwise put a large JPEG's first decode in the middle of a turn.
 * Retain original-resolution bitmaps for this session, and pre-encode viewport-resolution PNGs for
 * resident turn copies. Nothing is evicted or written back to the book.
 * calibre's iframe.content_loaded / paged_mode.fit_images likewise settle content before layout;
 * this is an independent browser decode/retention implementation, not copied calibre code.
 */
const bitmaps = new Map<string, Promise<ImageBitmap | undefined>>();
const sources = new Map<string, Promise<boolean>>();
const compactVariants = new Map<string, Promise<string | undefined>>();
const documents = new WeakMap<Document, Promise<ImageReadiness>>();
const compactedDocuments = new WeakMap<Document, Promise<number>>();
/** Above this size the page shell is already the stable texture; a second layer only thrashes GPU tiles. */
const MAX_IMAGE_LAYER_PIXELS = 4_000_000;
/** Animated copies are temporary LODs; the live chapter keeps the source-resolution bitmap. */
const MOTION_TEXTURE_DPR = 1.5;
const LARGE_MOTION_TEXTURE_DPR = 1.25;
const LARGE_IMAGE_PIXELS = 8_000_000;
/** Small inline illustrations ride in the page shell; a few isolated pictures get their own layers. */
const MAX_PROMOTED_IMAGE_LAYERS = 4;
const MIN_PROMOTED_IMAGE_AREA = 90_000;
const MAX_PROMOTED_IMAGE_AREA = 5_500_000;
export interface ImageReadiness {
  images: number;
  failed: number;
  visible: number;
  promoted: number;
  compacted: number;
}
const hints = new WeakMap<Document, { key: string; visible: number; promoted: number }>();
type CompactGroup = {
  key: string;
  bitmap: Promise<ImageBitmap | undefined>;
  width: number;
  height: number;
  images: HTMLImageElement[];
};

function abortable<T>(promise: Promise<T>, signal?: AbortSignal): Promise<T> {
  if (!signal) return promise;
  if (signal.aborted) return Promise.reject(new DOMException('Image preparation cancelled', 'AbortError'));
  return new Promise((resolve, reject) => {
    const abort = () => reject(new DOMException('Image preparation cancelled', 'AbortError'));
    signal.addEventListener('abort', abort, { once: true });
    promise.then(value => {
      signal.removeEventListener('abort', abort);
      resolve(value);
    }, error => {
      signal.removeEventListener('abort', abort);
      reject(error);
    });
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

function compactSize(image: HTMLImageElement, view: Window): [number, number] | undefined {
  const width = image.naturalWidth, height = image.naturalHeight;
  const boxWidth = image.offsetWidth, boxHeight = image.offsetHeight;
  if (!width || !height || !boxWidth || !boxHeight) return;
  const fit = getComputedStyle(image).objectFit;
  let scale = 1;
  if (fit === 'none') return;
  if (fit === 'scale-down') scale = Math.min(1, boxWidth / width, boxHeight / height);
  else if (fit === 'cover') scale = Math.max(boxWidth / width, boxHeight / height);
  else scale = Math.min(boxWidth / width, boxHeight / height);
  const deviceScale = Math.max(1, Math.min(view.devicePixelRatio || 1,
    width * height >= LARGE_IMAGE_PIXELS ? LARGE_MOTION_TEXTURE_DPR : MOTION_TEXTURE_DPR));
  // object-fit:fill maps the source to the box independently on each axis. Encoding its intrinsic
  // aspect ratio would leave one texture axis larger than anything the page can expose.
  const compactWidth = Math.max(1, Math.min(width,
    Math.ceil((fit === 'fill' ? boxWidth : width * scale) * deviceScale)));
  const compactHeight = Math.max(1, Math.min(height,
    Math.ceil((fit === 'fill' ? boxHeight : height * scale) * deviceScale)));
  if (compactWidth >= width && compactHeight >= height) return;
  return [compactWidth, compactHeight];
}

function compactGroups(doc: Document, view: Window): Map<string, CompactGroup> {
  const groups = new Map<string, CompactGroup>();
  for (const image of doc.images) {
    const source = image.currentSrc || image.src;
    const bitmap = bitmaps.get(`${source}|${image.naturalWidth}x${image.naturalHeight}`);
    const size = compactSize(image, view);
    if (!source || !bitmap || !size || /\.gif(?:[?#]|$)/i.test(source)) continue;
    const [width, height] = size;
    const key = `${source}|${width}x${height}`;
    let group = groups.get(key);
    if (!group) groups.set(key, group = { key, bitmap, width, height, images: [] });
    group.width = Math.max(group.width, width); group.height = Math.max(group.height, height);
    group.images.push(image);
  }
  return groups;
}

function encode(key: string, bitmap: Promise<ImageBitmap | undefined>, width: number,
  height: number): Promise<string | undefined> {
  let pending = compactVariants.get(key);
  if (!pending) {
    pending = (async () => {
      try {
        const source = await bitmap;
        if (!source) return;
        const canvas = document.createElement('canvas');
        canvas.width = width; canvas.height = height;
        const context = canvas.getContext('2d', { alpha: true });
        if (!context) return;
        context.imageSmoothingEnabled = true;
        context.imageSmoothingQuality = 'high';
        context.drawImage(source, 0, 0, width, height);
        // The variant is already at viewport resolution. Lossless encoding avoids a second round of
        // color and transparency changes while retaining the much smaller GPU texture.
        const blob = await new Promise<Blob | null>(resolve => canvas.toBlob(resolve, 'image/png'));
        return blob ? URL.createObjectURL(blob) : undefined;
      } catch { return undefined; }
    })();
    compactVariants.set(key, pending);
  }
  return pending;
}

function compactImages(doc: Document, signal?: AbortSignal): Promise<number> {
  let compacting = compactedDocuments.get(doc);
  if (!compacting) {
    compacting = (async () => {
      const view = doc.defaultView;
      if (!view) return 0;
      const groups = compactGroups(doc, view);
      let compacted = 0;
      for (const group of groups.values()) {
        // A shared cache operation must finish even when one caller cancels. Only that caller's
        // returned promise is aborted below; otherwise one cancelled turn would poison this
        // document's compactedDocuments entry for every later resident copy.
        const url = await encode(group.key, group.bitmap, group.width, group.height);
        if (!url) continue;
        const probe = new view.Image();
        probe.decoding = 'async'; probe.src = url;
        try {
          await probe.decode();
          if (!probe.naturalWidth) { URL.revokeObjectURL(url); continue; }
        } catch { URL.revokeObjectURL(url); continue; }
        for (const image of group.images) {
          const width = image.offsetWidth, height = image.offsetHeight;
          const src = image.getAttribute('src'), srcset = image.getAttribute('srcset');
          const sizes = image.getAttribute('sizes'), styleWidth = image.style.width, styleHeight = image.style.height;
          image.removeAttribute('srcset'); image.removeAttribute('sizes');
          image.style.width = `${width}px`; image.style.height = `${height}px`;
          image.src = url;
          try {
            await image.decode();
            compacted++;
          } catch {
            if (src === null) image.removeAttribute('src'); else image.setAttribute('src', src);
            if (srcset !== null) image.setAttribute('srcset', srcset);
            if (sizes !== null) image.setAttribute('sizes', sizes);
            image.style.width = styleWidth; image.style.height = styleHeight;
          }
        }
      }
      return compacted;
    })();
    compactedDocuments.set(doc, compacting);
  }
  return abortable(compacting, signal);
}

/** Build display-resolution textures without changing the live chapter's original images. */
export async function prewarmPageImages(doc: Document, signal?: AbortSignal): Promise<number> {
  await preparePageImages(doc, signal);
  const view = doc.defaultView;
  if (!view) return 0;
  let encoded = 0;
  for (const group of compactGroups(doc, view).values()) {
    if (signal?.aborted) throw new DOMException('Image preparation cancelled', 'AbortError');
    if (await abortable(encode(group.key, group.bitmap, group.width, group.height), signal)) encoded++;
  }
  return encoded;
}

export function preparePageImages(doc: Document, signal?: AbortSignal, promote = false,
  compact = false): Promise<ImageReadiness> {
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
          if (!await decode(pending[next++])) failed++;
        }
      }));
      return { images: pending.length, failed, visible: 0, promoted: 0, compacted: 0 };
    })();
    documents.set(doc, ready);
  }
  const prepared = abortable(ready, signal);
  if (!compact && !promote) return prepared;
  return prepared.then(async report => {
    const compacted = compact ? await compactImages(doc, signal) : 0;
    const layers = promote ? promoteImages(doc) : { visible: 0, promoted: 0 };
    return { ...report, ...layers, compacted };
  });
}

function promoteImages(doc: Document): { visible: number; promoted: number } {
  const view = doc.defaultView;
  if (!view) return { visible: 0, promoted: 0 };
  const key = `${view.scrollX}|${view.scrollY}|${view.innerWidth}|${view.innerHeight}`;
  const previous = hints.get(doc);
  if (previous?.key === key) return { visible: previous.visible, promoted: previous.promoted };
  // Read geometry once after decode, then apply hints in a separate pass. Only viewport pictures
  // that fit in a normal compositor tile become layers. A 12 MP photograph already travels in the
  // page shell's layer; promoting it separately creates a second giant texture and more GPU work.
  const images = [...doc.images];
  const visible = [...images, ...doc.querySelectorAll<SVGImageElement>('svg image')].filter(image => {
    const rect = image.getBoundingClientRect();
    return rect.right > -32 && rect.left < view.innerWidth + 32 && rect.bottom > -32 && rect.top < view.innerHeight + 32;
  });
  const eligible = images.map(image => {
    const rect = image.getBoundingClientRect();
    return { image, area: Math.max(0, rect.width * rect.height) };
  }).filter(({ image, area }) => visible.includes(image) &&
    image.naturalWidth * image.naturalHeight <= MAX_IMAGE_LAYER_PIXELS &&
    area >= MIN_PROMOTED_IMAGE_AREA).sort((a, b) => b.area - a.area);
  const promoted = new Set<HTMLImageElement>();
  let budget = MAX_PROMOTED_IMAGE_AREA;
  for (const { image, area } of eligible) {
    if (promoted.size >= MAX_PROMOTED_IMAGE_LAYERS || area > budget) continue;
    promoted.add(image);
    budget -= area;
  }
  for (const image of images) image.style.willChange = promoted.has(image) ? 'transform' : 'auto';
  hints.set(doc, { key, visible: visible.length, promoted: promoted.size });
  return { visible: visible.length, promoted: promoted.size };
}

export const retainedImageCount = () => bitmaps.size;
export const retainedCompactCount = () => compactVariants.size;
