// JSON shapes exchanged with the native host through bridge.ts `call`. They mirror the engine's
// serialisation (engine/src/library.cpp, annotations.cpp, settings.cpp, app/src/application.cpp).
import type { ReadingSettings, Theme } from './settings-state.ts';
import type { IconFontGlyphs } from './icons.ts';

/** readingLength: the chapter's weight in whole-book progress, once the engine has measured it. */
export interface Chapter { href: string; title: string; readingLength?: number }
export interface TocEntry { href: string; title: string; depth?: number }
export interface Bookmark { chapter: number; ratio: number; title?: string }
export interface ReadingPosition { chapter: number; ratio: number }

export interface Book {
  id: string;
  title: string;
  author: string;
  cover?: string;
  chapters: Chapter[];
  toc: TocEntry[];
  bookmarks: Bookmark[];
  position?: ReadingPosition;
  lastRead?: number;
  addedAt?: number;
  progress: number;
  /** Source format: "EPUB", "PDF", "MOBI" or "AZW3"; books imported before formats were recorded omit it (EPUB). */
  format?: string;
  /** PDF: the private copy in the book directory, and whether pdf.js has read its pages yet. */
  file?: string;
  pdfIndexed?: boolean;
  /** PDF: the book's own page sheet (pdf-sheet.ts); absent until changed, meaning the defaults. */
  pdfSheet?: PdfSheet;
  warnings?: string[];
}

/**
 * A PDF's pages laid on sheets of one size: `size` in PDF points as shown, or null for the book's
 * largest page; a smaller page is filled out with `color`, a larger one cut to the sheet.
 */
export interface PdfSheet { enabled: boolean; size: { width: number; height: number } | null; color: string }

export type AnnotationStyle = 'highlight' | 'underline' | 'note';
/** Text position of a passage; offsets are UTF-16 code units (see anchors.ts). */
export interface TextAnchor { start: number; end: number; quote: string; prefix?: string; suffix?: string }
export interface Annotation extends TextAnchor {
  id: string;
  chapter: number;
  href: string;
  note: string;
  color: string;
  style: AnnotationStyle;
  createdAt?: number;
  updatedAt?: number;
}

export interface Dictionary { id: string; name: string; url: string; enabled: boolean }
export type SelectionAction = 'highlight' | 'underline' | 'note' | 'copy' | 'search' | 'dictionary' | 'drDict' | 'ask';
/** Local agent CLIs that can answer questions about the book. */
export type AgentId = 'codex' | 'claude' | 'opencode' | 'doubao' | 'workbuddy' | 'pi' | 'custom';
export type AgentChoice = 'auto' | AgentId;
/** A model an agent CLI reports (`agent.models`); `id` is what its `--model` takes. */
export interface AgentModelInfo {
  id: string; name: string; description: string; default: boolean;
  /** Reasoning efforts the model accepts (empty when it has none) and the one it uses by default. */
  efforts: string[]; defaultEffort: string;
}
export type BookOpeningAnimation = 'circles' | 'book' | 'cover' | 'board' | 'none';
/** 彩色圆环 has no closing counterpart. */
export type BookClosingAnimation = Exclude<BookOpeningAnimation, 'circles'>;
export type LibrarySort = 'added' | 'read' | 'title' | 'author';

export interface ApplicationSettings {
  theme: Theme;
  shell: 'mica' | 'direct2d' | 'webview2';
  /** Window title: always "DR Reader", the open book's title, or titleText. */
  titleMode?: 'app' | 'book' | 'custom';
  /** Custom window title; blank falls back to "DR Reader". */
  titleText?: string;
  animations: boolean;
  bookOpeningEnabled?: boolean;
  bookOpeningAnimation?: BookOpeningAnimation;
  /** 关书动画: returning to the library plays bookClosingAnimation (an opening style, backwards). */
  bookClosingEnabled?: boolean;
  bookClosingAnimation?: BookClosingAnimation;
  librarySort?: LibrarySort;
  /** 书库文件夹: 刷新书库 adds its new book files; empty when none is chosen. */
  libraryFolder?: string;
  selectionActions: Record<SelectionAction, boolean>;
  dictionaries: Dictionary[];
  highlightColors?: string[];
  underlineColor?: string;
  /** EPUB / Kindle underlines: CSS text-underline-offset in px (default 3). */
  underlineOffset?: number;
  /** PDF underlines: gap below the glyphs' bottom in px (default 1). */
  pdfUnderlineOffset?: number;
  /** Which agent CLI answers reading questions; 'auto' takes the first one installed. */
  agent?: AgentChoice;
  /** Optional model per CLI; empty uses the CLI's own default. */
  agentModels?: Partial<Record<AgentId, string>>;
  /** Reasoning effort per CLI; empty uses the model's default. */
  agentEfforts?: Partial<Record<AgentId, string>>;
  /** Absolute .exe/.cmd/.bat path per CLI; empty finds it on PATH. The custom CLI needs one. */
  agentPaths?: Partial<Record<AgentId, string>>;
  /** Every question may search the whole book (its text is given to the CLI's read-only file tools). */
  agentBookSearch?: boolean;
  /** Every question may search and read the web. */
  agentWebSearch?: boolean;
}

export interface Settings { version?: number; application: ApplicationSettings; reading: ReadingSettings }
/** A partial update for `call('settings')`; each group is merged key by key. */
export interface SettingsPatch { application?: Partial<ApplicationSettings>; reading?: Partial<ReadingSettings> }

export interface Shelf { id: string; name: string; bookIds: string[]; cover?: ShelfCover | null }
export type ShelfCover = { image: string; bookId?: undefined } | { bookId: string; image?: undefined };

export interface Bootstrap {
  settings: Settings;
  defaults: Settings;
  books: Book[];
  shelves?: Shelf[];
  dataPath: string;
  fonts?: string[];
  iconFonts?: IconFontGlyphs;
  importErrors?: string[];
}
