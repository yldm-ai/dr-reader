#pragma once
#include "dr/epub.h"
#include "dr/annotations.h"
#include <cstddef>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>
namespace dr
{
// The files the library imports: EPUB, PDF (dr::import_pdf) and Kindle books (MOBI / PRC / AZW /
// AZW3, converted by dr::import_kindle).
bool is_book_file(const fs::path &path);
class Library
{
  public:
    static constexpr size_t notes_max_bytes = 32 * 1024 * 1024;
    explicit Library(fs::path root);
    Json list() const;
    Json shelves() const;
    Json save_shelves(const Json &shelves);
    Json import_book(const fs::path &archive);
    // 书库文件夹 (设置 → 书库). A book file is known by its absolute path (case-insensitive on
    // Windows): a book the folder added keeps it as "source" in book.json, and folder-index.json
    // lists the folder's files whose content was already in the library ("linked") and the
    // folder books deleted in the app ("removed"), so a refresh leaves all of these alone.
    //
    // folder_scan lists the book files below `folder` that are not known yet, in path order:
    // {"pending": [utf-8 paths], "skipped": n}. Empty files are left for a later refresh (a
    // download still in progress), as calibre's gui2/auto_add.py Worker.auto_add does.
    Json folder_scan(const fs::path &folder) const;
    // Imports one file found by folder_scan: {"book", "created"}. A file that is not a book
    // below `folder` is rejected.
    Json folder_add(const fs::path &folder, const fs::path &file);
    // 整理书库: the folder books whose file is gone, {"books": [{id, title, path}]}. Books on a
    // folder that cannot be reached now (an unplugged drive) are kept. A book whose file moved
    // within the folder, found by a refresh as a linked file, follows the file instead.
    // With `remove`, deletes the listed ids that still qualify: {"removed": [ids], "errors"}.
    Json folder_tidy(const Json *remove = nullptr);
    void remove_book(const std::string &id);
    // Deletes each library entry independently (original EPUB files are never touched):
    // {"deleted": [ids], "errors": [{"id", "message"}]}; one failure leaves the others deleted.
    Json remove_books(const Json &ids);
    Json get(const std::string &id) const;
    Json save_position(const std::string &id, const Json &position);
    Json toggle_bookmark(const std::string &id, const Json &mark);
    Json search(const std::string &id, const std::string &query) const;
    // Visible characters per chapter (UTF-16 units, whitespace excluded) from the search text,
    // for estimating whole-book page counts without loading every chapter.
    Json chapter_lengths(const std::string &id) const;
    // Chapter weights for whole-book reading progress (dr::reading_length), measured once and
    // stored in book.json; empty for PDF books, whose pages count alike.
    Json reading_lengths(const std::string &id);
    // The book as plain text for AI 问书's book search: {relative path, content} pairs, namely
    // "book/index.md" (title, chapter files, TOC mapped to files) and "book/chapters/NNNN.txt"
    // (1-based, from the import's search text). Nothing is sent anywhere by this call.
    std::vector<std::pair<std::string, std::string>> agent_book_files(const std::string &id) const;
    // The file name agent_book_files uses for a 0-based chapter index.
    static std::string agent_chapter_file(size_t index);
    // Book details: OPF metadata re-read from the cached package, library state and word counts.
    Json info(const std::string &id) const;
    // PDF books (dr/pdf.h, engine/src/pdf.cpp): the page text of pages `start`… as read by pdf.js,
    // then the page count, outline, author and cover, which make the book readable and searchable.
    void save_pdf_text(const std::string &id, size_t start, const Json &texts);
    Json save_pdf_index(const std::string &id, const Json &index);
    // The reader's page sheet for one PDF (web/pdf-sheet.ts): whether its pages are shown on
    // sheets of one size, that size in PDF points or null for the book's largest page, and the
    // colour that fills a sheet around a smaller page. Kept in book.json as `pdfSheet`.
    Json save_pdf_sheet(const std::string &id, const Json &sheet);
    Json settings() const;
    Json save_settings(const Json &settings);
    Json annotations(const std::string& id) const;
    std::string export_notes(const std::string& id) const;
    std::string export_notes_markdown(const std::string& id) const;
    Json import_notes(const std::string& id,std::string_view data);
    Json save_annotation(const std::string& id,const Json& annotation);
    void remove_annotation(const std::string& id,const std::string& annotation_id);
    // AI 问书 conversations of a book (see AnnotationStore).
    Json agent_sessions(const std::string& id) const;
    Json agent_session(const std::string& id,const std::string& session) const;
    Json save_agent_session(const std::string& id,const Json& session);
    void remove_agent_session(const std::string& id,const std::string& session);
    std::string lookup_url(const std::string& dictionary,const std::string& text) const;
    const fs::path &root() const
    {
        return root_;
    }

  private:
    fs::path root_;
    std::unique_ptr<AnnotationStore> annotations_;
    fs::path book_path(const std::string &id) const;
    Json import_file(const fs::path &file, const Json &source, bool &created);
    void delete_book(const std::string &id);
    Json folder_index() const;
    void save_folder_index(const Json &index) const;
    void store(const std::string &id, const Json &book) const;
    void retitle_bookmarks(const std::string &id, const Json &book) const;
    bool fill_reading_lengths(const std::string &id, Json &book) const;
};
} // namespace dr
