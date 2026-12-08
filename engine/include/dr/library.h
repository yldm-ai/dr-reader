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
class Library
{
  public:
    static constexpr size_t notes_max_bytes = 32 * 1024 * 1024;
    explicit Library(fs::path root);
    Json list() const;
    Json shelves() const;
    Json save_shelves(const Json &shelves);
    Json import_book(const fs::path &archive);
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
    void store(const std::string &id, const Json &book) const;
    void retitle_bookmarks(const std::string &id, const Json &book) const;
};
} // namespace dr
