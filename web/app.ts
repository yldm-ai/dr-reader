import { call, bookUrl, $, escape, toast, busy, errorMessage } from "./bridge.ts";
import type { HostMessage } from "./bridge.ts";
import { hydrate, configureIconFonts } from "./icons.ts";
import { Reader } from "./reader.ts";
import { SettingsPanel } from "./settings.ts";
import { createLibraryOverlays } from "./library-overlays.ts";
import { Tooltips } from "./tooltip.ts";
import { BookClosing, BookOpening, closingStyle } from "./book-opening.ts";
import { LibraryBackToTop } from "./back-to-top.ts";
import { SelectControl } from "./select-control.ts";
import { Shelves, PRIVATE_SHELF } from "./shelves.ts";
import { readingPalette, resolveTheme } from "./reading-palette.ts";
import { BookInfo } from "./book-info.ts";
import { installFileDrop } from "./file-drop.ts";
import type { ApplicationSettings, Book, Bootstrap, LibrarySort, Settings } from "./types.ts";

type Filter = "all" | "recent" | "unread" | "finished" | "shelves";
const input = (id: string) => $<HTMLInputElement>(id);
const dialog = (id: string) => $<HTMLDialogElement>(id);

hydrate();
const bookInfo = new BookInfo();
const sortControl = new SelectControl($<HTMLSelectElement>("sort"));
const tooltips = new Tooltips();
new LibraryBackToTop($("library-view"), $<HTMLButtonElement>("library-back-to-top"), $("library-heading"));

let books: Book[] = [];
let settings: Settings | null = null;
let filter: Filter = "all";
let author = "";
let listMode = false;
let pendingRemoval: Book[] = [];
// Batch selection: only books currently on screen can stay selected, so a deletion never
// includes books hidden by the active filter, search or shelf.
let selecting = false;
const selectedIds = new Set<string>();
let selectionAnchor: string | null = null;
let visibleIds: string[] = [];
const shelves = new Shelves(() => books, render);
function confirmRemoval(list: Book[]) {
  if (!list.length) return;
  pendingRemoval = list;
  $("delete-book-title").textContent = list.length === 1 ? `删除《${list[0].title}》？` : `删除选中的 ${list.length} 本图书？`;
  dialog("delete-book-dialog").showModal();
}
const libraryOverlays = createLibraryOverlays(book => confirmRemoval([book]), {
  open: book => openBook(book.id),
  showInfo: book => bookInfo.show(book),
  shelves: () => shelves.items,
  addToShelf: async (book, id) => {
    try { await shelves.addBook(book.id, id); toast("已添加至分类书架", "success"); }
    catch (error) { toast(errorMessage(error), "error"); }
  },
  createShelf: book => shelves.edit(null, book.id),
  select: book => {
    resetSelection(true);
    selectedIds.add(book.id);
    selectionAnchor = book.id;
    render();
  },
  isHidden: book => shelves.hiddenIds().has(book.id),
  hide: async book => {
    try { await shelves.addBook(book.id, PRIVATE_SHELF); toast("已隐藏，可在分类书架的隐私书架中找到", "success"); }
    catch (error) { toast(`隐藏失败：${errorMessage(error)}`, "error"); }
  },
  unhide: async book => {
    try { await shelves.removeBook(book.id, PRIVATE_SHELF); toast("已取消隐藏", "success"); }
    catch (error) { toast(`取消隐藏失败：${errorMessage(error)}`, "error"); }
  },
  exportNotes: async book => {
    try {
      const result = await call<{ empty?: boolean; saved?: boolean }>("notes.export", { id: book.id });
      if (result.empty) toast("这本书还没有笔记、标注或 AI 对话");
      else if (result.saved) toast("笔记与对话已导出", "success");
    } catch (error) { toast(`导出失败：${errorMessage(error)}`, "error"); }
  },
  importNotes: async book => {
    busy(true, "正在导入阅读笔记…");
    try {
      const result = await call<{ cancelled?: boolean; imported?: number; skipped?: number; conversationsImported?: number; conversationsSkipped?: number }>("notes.import", { id: book.id });
      if (!result.cancelled) {
        const skipped = result.skipped ? `，跳过 ${result.skipped} 条已有笔记（保留本地版本）` : "";
        // Only backups that carry conversations report them.
        const conversations = result.conversationsImported === undefined ? ""
          : `；AI 对话导入 ${result.conversationsImported} 段${result.conversationsSkipped ? `，跳过 ${result.conversationsSkipped} 段已有对话` : ""}`;
        toast(`已导入 ${result.imported} 条笔记或标注${skipped}${conversations}`, "success");
      }
    } catch (error) { toast(`导入笔记失败：${errorMessage(error)}`, "error"); }
    finally { busy(false); }
  },
});

const reader = new Reader((book) => {
  const index = books.findIndex((item) => item.id === book.id);
  if (index >= 0) books[index] = book;
});

function applySettings(value: Settings) {
  // An application theme resolves to one of its own fixed themes.
  const resolved: Settings = {
    ...value,
    application: { ...value.application, theme: resolveTheme(value.application.theme) as ApplicationSettings["theme"] },
    reading: { ...value.reading, theme: resolveTheme(value.reading.theme) },
  };
  settings = resolved;
  const sort = settings.application.librarySort || "added";
  if ($<HTMLSelectElement>("sort").value !== sort) {
    $<HTMLSelectElement>("sort").value = sort;
    sortControl.sync();
    render();
  }
  document.body.dataset.theme = settings.application.theme;
  document.body.dataset.animations = String(settings.application.animations);
  reader.apply(settings);
  document.documentElement.style.setProperty("color-scheme", settings.application.theme === "dark" ? "dark" : "light");
}
const settingsPanel = new SettingsPanel(applySettings);
window.matchMedia('(prefers-color-scheme: dark)').addEventListener('change', () => {
  if (!settingsPanel.value) return;
  settingsPanel.sync();
  applySettings(settingsPanel.value);
});
reader.onReadingSetting = patch => settingsPanel.update("reading", patch);
reader.onApplicationSetting = patch => settingsPanel.update("application", patch);
reader.onOpenSettings = () => settingsPanel.open("reading");

window.chrome?.webview?.addEventListener("message", async ({ data }: { data: HostMessage }) => {
  if (data.event === "fullscreen") document.body.dataset.fullscreen = String(data.enabled);
  if (data.event === "titlebar") document.body.dataset.titlebar = data.hidden ? "hidden" : "shown";
  // A native caption button's tip, under the button: a Direct2D button ends at the top edge
  // of the web content, a WebView2 one is the page's own caption strip.
  if (data.event === "caption-tooltip") {
    if (data.text) tooltips.show({ left: Number(data.left), width: Number(data.width), top: Number(data.top ?? -1), height: Number(data.height ?? 1) }, String(data.text));
    else tooltips.hide();
  }
  if (data.event === "caption") showCaption(data);
  if (data.event === "closing") {
    await Promise.allSettled([reader.flush(), settingsPanel.flush()]);
    call("close").catch(() => {});
  }
});

/** Draws the WebView2 title bar from the native window's caption state. */
function showCaption(state: HostMessage) {
  const root = document.documentElement;
  const visible = Boolean(state.visible);
  if (visible) root.dataset.caption = "web";
  else delete root.dataset.caption;
  root.style.setProperty("--caption-height", `${visible ? Number(state.height) || 0 : 0}px`);
  const caption = $("web-caption");
  if (!visible) return;
  caption.style.setProperty("--caption-button-width", `${Number(state.buttonWidth) || 46}px`);
  caption.querySelector(".web-caption-title")!.textContent = String(state.title || "DR Reader");
  caption.querySelectorAll<HTMLElement>("[data-caption-button]").forEach(button => {
    button.toggleAttribute("data-hot", button.dataset.captionButton === state.hot);
  });
  // Segoe Fluent Icons ChromeMaximize / ChromeRestore, as the Direct2D caption draws them.
  caption.querySelector('[data-caption-button="maximize"]')!.textContent = state.maximized ? "" : "";
}

function cover(book: Book, className = "cover-image") {
  return book.cover
    ? `<img class="${className}" src="${escape(bookUrl(book, book.cover))}" alt="${escape(book.title)}封面" loading="lazy">`
    : `<div class="cover-fallback ${className}">${escape(book.title)}<small>${escape(book.author)}</small></div>`;
}

function render() {
  libraryOverlays.dismiss();
  const browsingShelves = filter === "shelves";
  input("library-search").placeholder = browsingShelves && !shelves.selected ? "搜索书架…" : "搜索书名、作者…";
  $("library-search").setAttribute("aria-label", browsingShelves && !shelves.selected ? "搜索书架" : "搜索书库");
  document.querySelector<HTMLElement>(".toolbar-right")!.hidden = browsingShelves && !shelves.selected;
  $("shelf-grid").hidden = !browsingShelves || Boolean(shelves.selected);
  $("shelf-actions").hidden = !browsingShelves || !shelves.selected;
  $("book-grid").hidden = browsingShelves && !shelves.selected;
  const query = input("library-search").value.trim().toLocaleLowerCase();
  // Hidden books appear only inside the private shelf: not in lists, counts, authors or search.
  const hidden = shelves.hiddenIds();
  const listed = books.filter(book => !hidden.has(book.id));
  const visible = (browsingShelves && shelves.isPrivate(shelves.selected) ? books : listed).filter(
    (book) =>
      (!browsingShelves || !shelves.selected || shelves.selected!.bookIds.includes(book.id)) &&
      (!author || book.author === author) &&
      (!query ||
        `${book.title} ${book.author}`
          .toLocaleLowerCase()
          .includes(query)) &&
      (filter === "recent"
        ? (book.lastRead ?? 0) > 0
        : filter === "unread"
          ? !book.lastRead
          : filter === "finished"
            ? book.progress >= 1
            : true),
  );
  const sort = $<HTMLSelectElement>("sort").value as LibrarySort;
  visible.sort((a, b) =>
    sort === "title"
      ? a.title.localeCompare(b.title, "zh-CN")
      : sort === "author"
        ? a.author.localeCompare(b.author, "zh-CN")
        : sort === "read"
          ? (b.lastRead || 0) - (a.lastRead || 0)
          : (b.addedAt || 0) - (a.addedAt || 0),
  );
  visibleIds = visible.map(book => book.id);
  for (const id of [...selectedIds]) if (!visibleIds.includes(id)) selectedIds.delete(id);
  const titles: Record<Filter, string> = {
    all: "全部图书",
    recent: "最近阅读",
    unread: "尚未开始",
    finished: "已经读完",
    shelves: "分类书架",
  };
  $("library-heading").firstChild!.textContent = author || (browsingShelves && shelves.selected ? shelves.selected.name : titles[filter]);
  $("heading-count").textContent = String(visible.length);
  $("count-all").textContent = String(listed.length);
  $("count-shelves").textContent = String(shelves.items.length);
  $("count-recent").textContent = String(listed.filter((book) => book.lastRead).length);
  $("count-finished").textContent = String(listed.filter((book) => book.progress >= 1).length);
  $("count-unread").textContent = String(listed.filter((book) => !book.lastRead).length);

  $("batch-bar").hidden = !selecting || (browsingShelves && !shelves.selected);
  updateSelectionBar();
  if (browsingShelves && !shelves.selected) {
    shelves.render(query);
    $("empty-state").hidden = true;
    return;
  }
  const grid = $("book-grid");
  const cards = document.createDocumentFragment();
  grid.classList.toggle("list-mode", listMode);
  for (const book of visible) {
    const item = document.createElement("div");
    item.className = "book-item";
    const card = document.createElement("button");
    card.className = "book-card";
    card.setAttribute("aria-label", `阅读 ${book.title}`);
    const percent = book.progress >= 1 ? 100 : Math.min(99, Math.round(book.progress * 100));
    const format = `<span class="book-format">${escape(book.format || "EPUB")}</span>`;
    card.innerHTML = `<div class="cover-wrap">${cover(book)}</div><h3>${escape(book.title)}</h3><div class="book-author">${escape(book.author)}</div><div class="book-status">${book.lastRead ? `<span class="progress-track"><i style="width:${percent}%"></i></span><span>已读 ${percent}%</span>${format}` : `<span class="new-label">未读</span>${format}`}</div>`;
    card.dataset.bookId = book.id;
    if (selecting) {
      card.setAttribute("aria-label", `选择 ${book.title}`);
      card.setAttribute("aria-pressed", String(selectedIds.has(book.id)));
      card.insertAdjacentHTML("afterbegin", '<span class="select-mark" aria-hidden="true"></span>');
      card.onclick = event => toggleSelection(book.id, event.shiftKey);
    } else {
      card.onclick = () => openBook(book.id, card.querySelector<HTMLElement>(".cover-image"));
      libraryOverlays.bind(card, book);
    }
    item.append(card);
    cards.append(item);
  }
  if (filter === "all" && !author && !selecting) {
    const item = document.createElement("div");
    item.className = "book-item";
    const add = document.createElement("button");
    add.id = "book-add";
    add.className = "shelf-card shelf-add book-add";
    add.innerHTML = '<div class="cover-wrap"><span data-icon="plus"></span></div><strong>添加新书</strong><small>选择电子书文件</small>';
    add.onclick = () => importBooks();
    item.append(add);
    cards.append(item);
  }
  grid.replaceChildren(cards);
  if ($("book-add")) hydrate($("book-add"));

  $("empty-state").hidden = visible.length > 0;
  if (!visible.length) {
    $("empty-state").querySelector("h2")!.textContent =
      query || author || filter !== "all"
        ? "这里还没有图书"
        : "下一段故事，从这里开始";
    $("empty-state").querySelector("p")!.textContent = query
      ? "试试其他书名或作者。"
      : "添加一本 EPUB、PDF、MOBI 或 AZW3 电子书，建立属于自己的书架。";
  }

  const authors = $("authors");
  const authorCounts = new Map<string, number>();
  for (const book of listed) authorCounts.set(book.author, (authorCounts.get(book.author) || 0) + 1);
  const authorButtons = document.createDocumentFragment();
  for (const name of [...authorCounts.keys()].sort()) {
    const button = document.createElement("button");
    button.textContent = `${name} · ${authorCounts.get(name)}`;
    button.onclick = () => {
      resetSelection();
      author = name;
      filter = "all";
      setNavigation();
      render();
    };
    authorButtons.append(button);
  }
  authors.replaceChildren(authorButtons);
}

function setNavigation() {
  document
    .querySelectorAll<HTMLElement>("[data-filter]")
    .forEach((button) =>
      button.classList.toggle(
        "active",
        !author && button.dataset.filter === filter,
      ),
    );
  const active = $("library-nav").querySelector<HTMLElement>(".nav-item.active");
  const indicator = $("library-nav").querySelector<HTMLElement>(".library-nav-indicator")!;
  indicator.style.opacity = active ? "1" : "0";
  if (active) {
    indicator.style.height = `${active.offsetHeight / 2}px`;
    indicator.style.transform = `translate(-50%, ${active.offsetTop + active.offsetHeight / 4}px)`;
  }
}

/**
 * PDFs leave their pages, outline and cover to pdf.js (engine/src/pdf.cpp): read them once,
 * after import or, if that was interrupted, before the book first opens.
 */
async function indexPdfs(list: Book[], discardUnreadable = false): Promise<string[]> {
  const pending = list.filter(book => book.format === "PDF" && !book.pdfIndexed);
  if (!pending.length) return [];
  const { indexPdf } = await import("./pdf-document.ts");
  const errors: string[] = [], unreadable: string[] = [];
  for (const [index, book] of pending.entries()) {
    const prefix = pending.length > 1 ? `（${index + 1}/${pending.length}）` : "";
    busy(true, `正在读取 PDF${prefix}《${book.title}》…`);
    try {
      const indexed = await indexPdf(book, (done, total) =>
        busy(true, `正在读取 PDF${prefix}《${book.title}》：${done} / ${total} 页`));
      books = books.map(item => item.id === indexed.id ? indexed : item);
    } catch (error) {
      errors.push(`《${book.title}》：${errorMessage(error)}`);
      unreadable.push(book.id);
    }
  }
  // A PDF that pdf.js cannot open was only just added (the engine checks no more than its
  // header): take it out again rather than leave a book that never opens.
  if (discardUnreadable && unreadable.length) {
    const result = await call<{ deleted: string[] }>("books.delete", { ids: unreadable }).catch(() => ({ deleted: [] as string[] }));
    books = books.filter(book => !result.deleted.includes(book.id));
  }
  return errors;
}

/** The open book's cover, for the closing animation to carry back to the library. */
let openedBook: { id: string; title?: string; author?: string; image?: string; ratio?: number } | null = null;
let closingBook = false;
const readingArea = () => document.querySelector<HTMLElement>("#reader-view .reading-area")?.getBoundingClientRect();

/** Opening and closing animations are drawn on the reading paper's colours. */
function paintOpening() {
  const paper = readingPalette(settings?.reading.theme || "light");
  $("busy").style.setProperty("--opening-background", paper.paper);
  $("busy").style.setProperty("--opening-ink", paper.text);
  return paper;
}

async function openBook(id: string, coverElement: HTMLElement | null = null) {
  libraryOverlays.dismiss();
  if (books.some(book => book.id === id && book.format === "PDF" && !book.pdfIndexed)) {
    const errors = await indexPdfs(books.filter(book => book.id === id));
    busy(false);
    render();
    if (errors.length) { toast(`读取 PDF 失败：${errors.join("\n")}`, "error"); return; }
  }
  const selected = books.find(book => book.id === id);
  const paper = paintOpening();
  busy(true, "正在打开电子书…");
  const rect = coverElement?.getBoundingClientRect();
  const showReader = () => {
    $("library-view").hidden = true;
    document.querySelector<HTMLElement>(".sidebar")!.hidden = true;
    $("reader-view").hidden = false;
  };
  openedBook = {
    id, title: selected?.title, author: selected?.author,
    image: selected?.cover ? bookUrl(selected, selected.cover) : undefined,
    ratio: coverElement instanceof HTMLImageElement && coverElement.naturalHeight
      ? coverElement.naturalWidth / coverElement.naturalHeight : rect?.height ? rect.width / rect.height : undefined,
  };
  const opening = new BookOpening($("busy"), settings?.application.bookOpeningEnabled ?? settings?.application.animations ?? true, settings?.application.bookOpeningAnimation, {
    ...openedBook,
    rect: rect?.width && rect?.height ? rect : undefined,
    area: readingArea,
    dark: paper.dark,
  });
  // Under an opaque opening, switch views before the animation starts: with a cold GPU
  // shader cache the reader's first raster stalls a frame, which BookOpening absorbs before
  // its clock starts instead of freezing the expanding circles.
  if (opening.covering) showReader();
  try {
    const book = await call<Book>("open", { id });
    showReader();
    await reader.open(book, settings!);
    await opening.finish();
  } catch (error) {
    opening.cancel();
    await returnLibrary();
    toast(`打开图书失败：${errorMessage(error)}`, "error");
    console.error(error);
  } finally {
    opening.cancel();
    busy(false);
  }
}

/** Changes selection mode without rendering; callers render afterwards. */
function resetSelection(enabled = false) {
  selecting = enabled;
  selectedIds.clear();
  selectionAnchor = null;
  $("select-books").setAttribute("aria-pressed", String(enabled));
}
function setSelecting(enabled: boolean) {
  resetSelection(enabled);
  render();
}

function updateSelectionBar() {
  const count = selectedIds.size;
  $("batch-count").textContent = count ? `已选择 ${count} 本` : "点击图书进行选择，按住 Shift 可连续选择";
  $("batch-all").textContent = count && count === visibleIds.length ? "取消全选" : "全选";
  $("batch-all").toggleAttribute("disabled", !visibleIds.length);
  $<HTMLButtonElement>("batch-delete").disabled = !count;
}

function syncSelectionCards() {
  $("book-grid").querySelectorAll<HTMLElement>(".book-card[data-book-id]").forEach(card =>
    card.setAttribute("aria-pressed", String(selectedIds.has(card.dataset.bookId!))));
  updateSelectionBar();
}

function toggleSelection(id: string, range: boolean) {
  const from = selectionAnchor ? visibleIds.indexOf(selectionAnchor) : -1;
  const to = visibleIds.indexOf(id);
  if (range && from >= 0 && to >= 0) {
    // Shift extends the anchor's state over the range, as in Explorer.
    const select = selectedIds.has(selectionAnchor!);
    for (const item of visibleIds.slice(Math.min(from, to), Math.max(from, to) + 1))
      select ? selectedIds.add(item) : selectedIds.delete(item);
  } else {
    selectedIds.has(id) ? selectedIds.delete(id) : selectedIds.add(id);
    selectionAnchor = id;
  }
  syncSelectionCards();
}

function selectAll() {
  const all = selectedIds.size === visibleIds.length;
  selectedIds.clear();
  if (!all) visibleIds.forEach(id => selectedIds.add(id));
  syncSelectionCards();
}

$("select-books").onclick = () => setSelecting(!selecting);
$("batch-done").onclick = () => setSelecting(false);
$("batch-all").onclick = selectAll;
$("batch-delete").onclick = () => confirmRemoval(books.filter(book => selectedIds.has(book.id)));

dialog("delete-book-dialog").addEventListener("close", () => { pendingRemoval = []; });
$("delete-book-confirm").onclick = async () => {
  const list = pendingRemoval;
  if (!list.length) return;
  dialog("delete-book-dialog").close();
  busy(true, list.length === 1 ? "正在删除图书…" : `正在删除 ${list.length} 本图书…`);
  try {
    const result = await call<{ deleted: string[]; errors: { id: string; message: string }[] }>("books.delete", { ids: list.map(book => book.id) });
    const deleted = new Set(result.deleted);
    books = books.filter(item => !deleted.has(item.id));
    deleted.forEach(id => selectedIds.delete(id));
    if (author && !books.some(item => item.author === author)) {
      author = "";
      setNavigation();
    }
    if (selecting && !result.errors.length) setSelecting(false);
    else render();
    if (result.errors.length) {
      const title = (id: string) => list.find(book => book.id === id)?.title || id;
      const failed = result.errors.map(error => `《${title(error.id)}》：${error.message}`).join("\n");
      toast(`${deleted.size ? `已删除 ${deleted.size} 本，` : ""}${result.errors.length} 本删除失败\n${failed}`, "error");
    } else toast(list.length === 1 ? "图书已从书库删除" : `已从书库删除 ${deleted.size} 本图书`, "success");
  } catch (error) {
    toast(`删除图书失败：${errorMessage(error)}`, "error");
  } finally {
    busy(false);
  }
};

/** Imports the books chosen in the file picker, or the files dropped on the library. */
async function importBooks(dropped?: File[]) {
  busy(true, "正在导入电子书，C++ 正在解析与拆分章节…");
  try {
    const known = new Set(books.map(book => book.id));
    const result = await call<{ books: Book[]; errors: string[]; imported: number }>(
      dropped ? "import.dropped" : "import", {}, dropped);
    books = result.books;
    render();
    const unread = await indexPdfs(books.filter(book => !known.has(book.id)), true);
    result.errors.push(...unread);
    result.imported -= unread.length;
    render();
    if (result.errors.length)
      toast((result.imported ? `已导入 ${result.imported} 本，以下未导入：\n` : "") + result.errors.join("\n"), "error");
    else if (result.imported || !dropped) toast("书库已更新", "success");
  } catch (error) {
    toast(errorMessage(error), "error");
  } finally {
    busy(false);
  }
}

// 设置 → 书库: a refresh of the library folder adds books, 整理书库 removes some.
settingsPanel.openBookId = () => reader.book?.id;
settingsPanel.onBooks = async (list, added) => {
  books = list;
  const present = new Set(list.map(book => book.id));
  selectedIds.forEach(id => { if (!present.has(id)) selectedIds.delete(id); });
  if (author && !books.some(item => item.author === author)) {
    author = "";
    setNavigation();
  }
  render();
  const unread = await indexPdfs(books.filter(book => added.some(item => item.id === book.id)), true);
  busy(false);
  render();
  return unread;
};

async function returnLibrary() {
  await reader.close();
  // The window title shows the book only while it is open (application setting 窗口标题).
  call("book.close").catch(() => {});
  $("reader-view").hidden = true;
  document.querySelector<HTMLElement>(".sidebar")!.hidden = false;
  $("library-view").hidden = false;
  render();
}

/**
 * 返回书库 with the closing animation (book-opening.ts BookClosing): the reader is covered, the
 * library is shown beneath, and the closed book returns onto its cover there.
 */
async function closeBook() {
  if (closingBook) return;
  closingBook = true;
  const book = openedBook;
  const paper = paintOpening();
  busy(true, "");
  const closing = new BookClosing($("busy"), settings?.application.bookClosingEnabled ?? true,
    closingStyle(settings?.application), { ...book, area: readingArea, dark: paper.dark });
  if (!closing.playing) busy(false);
  try {
    await closing.covered;
    await returnLibrary();
    await closing.land(() => {
      const card = book && [...$("book-grid").querySelectorAll<HTMLElement>(".book-card")]
        .find(element => element.dataset.bookId === book.id);
      const cover = card?.querySelector<HTMLElement>(".cover-image");
      if (!cover || $("book-grid").hidden) return undefined;
      // Bring a cover scrolled out of sight back into view, as it was when the book was opened.
      cover.scrollIntoView({ block: "nearest", behavior: "instant" });
      return cover.getBoundingClientRect();
    });
  } finally {
    closing.cancel();
    busy(false);
    closingBook = false;
  }
}

for (const id of ["import-side", "import-empty"])
  $(id).onclick = () => importBooks();
// Book files (EPUB / MOBI / AZW3) or folders dragged from Explorer onto the library import like the picker.
installFileDrop({
  overlay: $("file-drop"),
  accepts: () => !document.body.classList.contains("booting") && $("reader-view").hidden && $("busy").hidden &&
    !settingsPanel.applicationOpen && !document.querySelector("dialog[open]"),
  drop: files => importBooks(files),
});
$("library-nav").onclick = (event) => {
  const target = (event.target as Element).closest<HTMLElement>("[data-filter]");
  if (!target) return;
  shelves.selected = null;
  resetSelection();
  input("library-search").value = "";
  filter = target.dataset.filter as Filter;
  author = "";
  setNavigation();
  render();
};
$("authors-toggle").onclick = () => {
  $("authors").hidden = !$("authors").hidden;
};
let searchTimer: ReturnType<typeof setTimeout> | undefined;
$("library-search").oninput = () => {
  clearTimeout(searchTimer);
  searchTimer = setTimeout(render, 120);
};
$("library-search").onkeydown = (event) => {
  if (event.key !== "Enter") return;
  event.preventDefault();
  clearTimeout(searchTimer);
  render();
};
$("sort").onchange = () => {
  render();
  settingsPanel.update("application", { librarySort: $<HTMLSelectElement>("sort").value as LibrarySort });
};
$("grid-view").onclick = () => {
  listMode = false;
  $("grid-view").classList.add("selected");
  $("list-view").classList.remove("selected");
  render();
};
$("list-view").onclick = () => {
  listMode = true;
  $("list-view").classList.add("selected");
  $("grid-view").classList.remove("selected");
  render();
};
$("back-library").onclick = closeBook;
$("open-settings").onclick = () => settingsPanel.open("application");
$("reader-app-settings").onclick = () => settingsPanel.open("application");
$("reader-book-info").onclick = () => { if (reader.book) bookInfo.show(reader.book); };
$("reader-settings").onclick = () => settingsPanel.open("reading");

document.addEventListener("keydown", (event) => {
  // Alt+Enter hides or restores the title bar; F11 toggles fullscreen.
  if ((event.altKey && event.key === "Enter") || event.key === "F11") {
    event.preventDefault();
    if (!event.repeat) call(event.key === "F11" ? "fullscreen" : "titlebar").catch(error => toast(errorMessage(error), "error"));
    return;
  }
  // Library shortcuts wait for the library (window shortcuts above already work).
  if (document.body.classList.contains("booting")) return;
  if (event.key === "F8" && reader.book && !settingsPanel.applicationOpen) {
    event.preventDefault(); settingsPanel.open("reading"); return;
  }
  if (event.defaultPrevented) return;
  if (settingsPanel.applicationOpen) {
    if (event.key === "Escape") {
      event.preventDefault();
      settingsPanel.closeApplication();
    }
    return;
  }
  // Esc closes the find bar before it leaves full screen.
  if (event.key === "Escape" && !$("reader-view").hidden && reader.findBar.isOpen && !document.querySelector("dialog[open]")) {
    event.preventDefault(); reader.findBar.close(); return;
  }
  if (event.key === "Escape" && document.body.dataset.fullscreen === "true" && !document.querySelector("dialog[open]")) {
    event.preventDefault(); call("fullscreen", { enabled: false }).catch(error => toast(errorMessage(error), "error")); return;
  }
  const editing = ["INPUT", "SELECT", "TEXTAREA"].includes(
    (event.target as Element).tagName,
  );
  if (event.ctrlKey && event.key.toLowerCase() === "o") {
    event.preventDefault();
    importBooks();
    return;
  }
  if (event.ctrlKey && event.key.toLowerCase() === "k") {
    event.preventDefault();
    if (!$("reader-view").hidden)
      reader.openSearch();
    else $("library-search").focus();
    return;
  }
  // Ctrl F / Ctrl Shift F work from any field in the reader too (the sidebar search, the find bar).
  if (event.ctrlKey && !event.altKey && event.key.toLowerCase() === "f" && !$("reader-view").hidden &&
      !document.querySelector("dialog[open]")) {
    reader.key(event);
    return;
  }
  if (document.querySelector("dialog[open]") || editing) return;
  if (selecting && $("reader-view").hidden) {
    if (event.key === "Escape") { event.preventDefault(); setSelecting(false); return; }
    if (event.ctrlKey && event.key.toLowerCase() === "a") { event.preventDefault(); selectAll(); return; }
    if (event.key === "Delete" && selectedIds.size) {
      event.preventDefault(); confirmRemoval(books.filter(book => selectedIds.has(book.id))); return;
    }
  }
  if (!$("reader-view").hidden) {
    if (event.key === "Escape") {
      event.preventDefault();
    } else reader.key(event);
  }
});

// The page starts with placeholder cards (index.html) instead of a loading overlay; render()
// replaces them with the library.
try {
  const data = await call<Bootstrap>("bootstrap");
  configureIconFonts(data.iconFonts);
  books = data.books;
  shelves.items = data.shelves || [];
  settingsPanel.configure(data);
  render();
  if (data.importErrors?.length) toast(data.importErrors.join("\n"), "error");
} catch (error) {
  $("book-grid").replaceChildren();
  toast(errorMessage(error), "error");
} finally {
  $("book-grid").removeAttribute("aria-busy");
  document.body.classList.remove("booting");
  // The window draws a native placeholder behind the (transparent) view until this point.
  call("ready").catch(() => {});
}
// PDFs opened with the program (command-line imports) are read once the library shows.
if (books.some(book => book.format === "PDF" && !book.pdfIndexed)) {
  const errors = await indexPdfs(books);
  busy(false);
  render();
  if (errors.length) toast(`读取 PDF 失败：\n${errors.join("\n")}`, "error");
}
