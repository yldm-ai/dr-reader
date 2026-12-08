#pragma once
// PDF books. The engine keeps a private copy of the file and the metadata the reader needs; it
// does not parse PDF itself. The page (web/pdf-view.ts, pdf.js) renders the pages, and once after
// import reads the outline, page text and a cover image, which it hands back through
// Library::save_pdf_text and Library::save_pdf_index. Each page then is one entry of `chapters`
// (href "page-N") with its text in search/<index>.txt, so search, progress, bookmarks and AI book
// search work as for EPUB.
#include "dr/epub.h"
namespace dr
{
/** The PDF copy inside a book directory. */
inline constexpr const char *pdf_file_name = "book.pdf";
/** Upper bound for page counts accepted from the page. */
inline constexpr size_t pdf_max_pages = 20000;
/**
 * Stages a PDF: copies it to `destination/book.pdf` and returns the initial book.json, which has
 * no pages yet (`pdfIndexed` false). Metadata follows calibre's order with its default settings
 * (src/calibre/ebooks/metadata/meta.py `_get_metadata`): the file name first, read with calibre's
 * default pattern "title - author" (`metadata_from_filename`, utils/config_base.py
 * `filename_pattern`); then the PDF Info Title and Author, when present, replace it
 * (`read_file_metadata` defaults to on; metadata/pdf.py `get_metadata`, `smart_update`). The
 * Info dictionary arrives later, from pdf.js, in Library::save_pdf_index.
 */
Json import_pdf(const fs::path &file, const fs::path &destination);
/** Title and author from a file name (without extension) as calibre's default pattern reads it. */
std::pair<std::string, std::string> pdf_name_metadata(std::string name);
/** "data:image/jpeg;base64,..." or "data:image/png;base64,..." to bytes; throws if malformed or over `limit`. */
std::string decode_image_data_url(std::string_view url, std::string &extension, size_t limit);
} // namespace dr
