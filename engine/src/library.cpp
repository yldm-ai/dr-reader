#include "dr/library.h"
#include "dr/mobi.h"
#include "dr/pdf.h"
#include "dr/sections.h"
#include "dr/settings.h"
#include "dr/splitter.h"
#include "dr/wordcount.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <cwctype>
#include <unordered_map>
#include <unordered_set>
namespace dr
{
namespace
{
std::string content_id(const fs::path &file)
{
    std::ifstream f(file, std::ios::binary);
    if (!f)
        throw std::runtime_error("无法打开电子书文件");
    uint64_t hash = 14695981039346656037ull;
    char buffer[65536];
    while (f)
    {
        f.read(buffer, sizeof(buffer));
        for (std::streamsize i = 0; i < f.gcount(); ++i)
        {
            hash ^= static_cast<unsigned char>(buffer[i]);
            hash *= 1099511628211ull;
        }
    }
    std::ostringstream out;
    out << std::hex << std::setw(16) << std::setfill('0') << hash;
    return out.str();
}
// Books in the private shelf are hidden everywhere else in the library. The shelf always
// exists and comes first; an older user shelf with the reserved name becomes it.
constexpr const char *private_shelf_id = "private";
constexpr const char *private_shelf_name = "隐私书架";
Json with_private_shelf(Json shelves)
{
    auto found = std::find_if(shelves.begin(), shelves.end(), [](const Json &shelf) { return shelf.value("id", "") == private_shelf_id; });
    if (found == shelves.end())
        found = std::find_if(shelves.begin(), shelves.end(), [](const Json &shelf) { return shelf.value("name", "") == private_shelf_name; });
    Json shelf = {{"id", private_shelf_id}, {"name", private_shelf_name}, {"bookIds", Json::array()}};
    if (found != shelves.end())
    {
        shelf = *found;
        shelf["id"] = private_shelf_id;
        shelf["name"] = private_shelf_name;
        shelves.erase(found);
    }
    shelves.insert(shelves.begin(), shelf);
    return shelves;
}
// 1: progress weighted by chapter reading length (Library::fill_reading_lengths).
constexpr int progress_version = 1;
// Whole-book progress at a position. As in calibre's viewer (src/pyj/read_book/iframe.pyj,
// calculate_progress_frac), the reading length of the chapters before plus the current chapter's
// length times the position, over the length of all chapters; a cover or copyright file weighs a
// page, not a whole chapter. PDF pages, and chapters without a measured length, count alike.
// The completion page after the last chapter is 100 %, and content never quite reaches it.
double book_progress(const Json &book, int chapter, double ratio)
{
    const auto &chapters = book.at("chapters");
    const auto count = chapters.size();
    if (static_cast<size_t>(chapter) >= count) return 1.0;
    double progress = (chapter + ratio) / static_cast<double>(count);
    double before = 0, total = 0;
    bool measured = true;
    for (size_t i = 0; i < count && measured; ++i)
    {
        measured = chapters[i].contains("readingLength");
        const double length = measured ? chapters[i]["readingLength"].get<double>() : 0;
        if (i < static_cast<size_t>(chapter)) before += length;
        total += length;
    }
    if (measured && total > 0)
        progress = (before + chapters[chapter]["readingLength"].get<double>() * ratio) / total;
    return std::min(0.999, progress);
}
int64_t now()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
// The absolute, normalized form of a path in the library folder.
fs::path absolute_path(const fs::path &path)
{
    return fs::absolute(path).lexically_normal();
}
// A path as book.json and the settings page show it: absolute, with the system's separators
// (dr::utf8 writes the generic "/" form).
std::string native_text(const fs::path &path)
{
    auto text = utf8(absolute_path(path));
    if constexpr (fs::path::preferred_separator == '\\') std::replace(text.begin(), text.end(), '/', '\\');
    return text;
}
// What a book file is known by: its absolute path in the generic "/" form, case-folded where
// file names ignore case.
std::string source_key(const fs::path &path)
{
    if (path.empty()) return {};
    auto text = absolute_path(path).native();
#ifdef _WIN32
    std::transform(text.begin(), text.end(), text.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
#endif
    return utf8(fs::path(text));
}
// The key of `folder` with a trailing separator, so "D:\书库" does not contain "D:\书库2\a.epub".
std::string folder_prefix(const fs::path &folder)
{
    auto key = source_key(folder);
    if (!key.empty() && key.back() != '/') key += '/';
    return key;
}
// A stored path is gone only when its folder can be reached and the file is not there; a folder
// on an unplugged drive or an unreachable share keeps its books.
bool source_gone(const std::string &path, const std::string &folder)
{
    std::error_code error;
    if (path.empty() || folder.empty() || !fs::is_directory(path8(folder), error)) return false;
    const bool exists = fs::exists(path8(path), error);
    return !error && !exists;
}
} // namespace
bool is_book_file(const fs::path &path)
{
    auto extension = utf8(path.extension());
    std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    for (const auto *accepted : {".epub", ".pdf", ".mobi", ".prc", ".azw", ".azw3"})
        if (extension == accepted) return true;
    return false;
}
Library::Library(fs::path root) : root_(std::move(root))
{
    fs::create_directories(root_ / "books");
    annotations_=std::make_unique<AnnotationStore>(root_/"reader.sqlite3");
}
fs::path Library::book_path(const std::string &id) const
{
    if (id.size() != 16 || id.find_first_not_of("0123456789abcdef") != id.npos)
        throw std::runtime_error("无效书籍 ID");
    return root_ / "books" / id;
}
Json Library::get(const std::string &id) const
{
    auto book=Json::parse(read_file(book_path(id) / "book.json"));
    annotations_->migrate_bookmarks(id,book.value("bookmarks",Json::array()));
    // Older imports kept converter markers such as "<@>" in TOC titles. Clean the stored titles
    // in place; position, progress, shelves and annotations stay untouched.
    if (book.value("tocTitleVersion", 0) < toc_title_version)
    {
        for (auto &entry : book["toc"])
            entry["title"] = clean_toc_title(entry.value("title", std::string()));
        book["tocTitleVersion"] = toc_title_version;
        store(id, book);
    }
    if (book.value("bookmarkSectionVersion", 0) < bookmark_section_version)
    {
        retitle_bookmarks(id, book);
        book["bookmarkSectionVersion"] = bookmark_section_version;
        store(id, book);
    }
    // Progress used to count every chapter file alike; a book already started gets the stored
    // percentage recomputed from its saved position by text length. The position is unchanged.
    if (book.value("progressVersion", 0) < progress_version)
    {
        if (book.value("position", Json::object()).contains("chapter") && book.value("format", std::string()) != "PDF")
        {
            fill_reading_lengths(id, book);
            const auto &position = book["position"];
            book["progress"] = book_progress(book, position.value("chapter", 0), position.value("ratio", 0.0));
        }
        book["progressVersion"] = progress_version;
        store(id, book);
    }
    book["bookmarks"]=annotations_->bookmarks(id);
    return book;
}
// Chapter weights for reading progress (see reading_length), measured once from the chapter
// files and kept in book.json as chapters[i].readingLength. Returns whether any was added.
bool Library::fill_reading_lengths(const std::string &id, Json &book) const
{
    if (book.value("format", std::string()) == "PDF") return false;
    bool changed = false;
    for (auto &chapter : book["chapters"])
    {
        if (chapter.contains("readingLength")) continue;
        uint64_t length = reading_chars_per_page;
        try
        {
            const auto markup = read_file(book_path(id) / "content" / path8(chapter.at("href").get<std::string>()));
            pugi::xml_document doc;
            const auto xml = xml_compatible_entities(markup);
            if (!doc.load_buffer(xml.data(), xml.size()))
                parse_html_soup(markup, doc);
            length = reading_length(doc);
        }
        catch (const std::exception &)
        {
        }
        chapter["readingLength"] = length;
        changed = true;
    }
    return changed;
}
// Bookmarks used to be named after their chapter file's first heading, which is wrong when one
// file holds several TOC sections. Only names still equal to that automatic title are replaced,
// by the section at the bookmark's position; the position itself is never changed.
void Library::retitle_bookmarks(const std::string &id, const Json &book) const
{
    const auto &chapters = book.at("chapters");
    Json changes = Json::array();
    std::unordered_map<int, SectionLocator> locators;
    for (const auto &mark : annotations_->bookmarks(id))
    {
        const int chapter = mark.at("chapter");
        if (chapter < 0 || static_cast<size_t>(chapter) >= chapters.size()) continue;
        const auto automatic = chapters[chapter].value("title", std::string());
        const auto title = mark.value("title", std::string());
        if (!title.empty() && title != automatic) continue;
        auto found = locators.find(chapter);
        if (found == locators.end())
            found = locators.emplace(chapter, SectionLocator::load(book_path(id) / "content",
                chapters[chapter].value("href", std::string()), book.value("toc", Json::array()))).first;
        if (!found->second.has_sections()) continue;
        const auto section = found->second.title_at(found->second.offset_at_ratio(mark.at("ratio").get<double>()));
        if (!section.empty() && section != title)
            changes.push_back({{"chapter", chapter}, {"ratio", mark.at("ratio")}, {"title", section}});
    }
    annotations_->rename_bookmarks(id, changes);
}
void Library::store(const std::string &id, const Json &book) const
{
    auto metadata=book;
    metadata.erase("bookmarks");
    write_atomic(book_path(id) / "book.json", metadata.dump(2));
}
Json Library::list() const
{
    Json books = Json::array();
    for (auto &entry : fs::directory_iterator(root_ / "books"))
    {
        if (entry.is_directory() && fs::exists(entry.path() / "book.json"))
        {
            try
            {
                books.push_back(get(utf8(entry.path().filename())));
            }
            catch (const std::exception &)
            {
            }
        }
    }
    return books;
}
Json Library::shelves() const
{
    const auto path = root_ / "shelves.json";
    return with_private_shelf(fs::exists(path) ? Json::parse(read_file(path)) : Json::array());
}
Json Library::save_shelves(const Json &shelves)
{
    if (!shelves.is_array()) throw std::runtime_error("书架格式无效");
    Json clean = Json::array();
    for (const auto &shelf : shelves)
    {
        const auto id = shelf.at("id").get<std::string>();
        const auto name = shelf.at("name").get<std::string>();
        if (id.empty() || id.size() > 128 || name.empty() || name.size() > 320 ||
            name.find_first_not_of(" \t\r\n") == std::string::npos || !shelf.at("bookIds").is_array())
            throw std::runtime_error("书架格式无效");
        if ((id == private_shelf_id) != (name == private_shelf_name))
            throw std::runtime_error("“隐私书架”为保留书架，不能重命名或重复创建");
        for (const auto &other : clean)
            if (other.at("id") == id || other.at("name") == name)
                throw std::runtime_error("书架名称或 ID 重复");
        Json ids = Json::array();
        for (const auto &value : shelf.at("bookIds"))
        {
            const auto book = value.get<std::string>();
            if (fs::exists(book_path(book) / "book.json") && std::find(ids.begin(), ids.end(), value) == ids.end())
                ids.push_back(book);
        }
        Json cover = nullptr;
        if (shelf.contains("cover") && !shelf.at("cover").is_null())
        {
            const auto &source = shelf.at("cover");
            if (source.contains("image"))
            {
                const auto image = source.at("image").get<std::string>();
                const std::string prefix = "data:image/webp;base64,";
                if (!image.starts_with(prefix) || image.size() > 2 * 1024 * 1024 ||
                    image.size() <= prefix.size() ||
                    image.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=", prefix.size()) != std::string::npos)
                    throw std::runtime_error("封面图片格式无效或过大");
                cover = {{"image", image}};
            }
            else if (source.contains("bookId"))
            {
                const auto book = source.at("bookId").get<std::string>();
                if (std::find(ids.begin(), ids.end(), book) != ids.end())
                    cover = {{"bookId", book}};
            }
        }
        Json item = {{"id", id}, {"name", name}, {"bookIds", ids}};
        if (!cover.is_null()) item["cover"] = cover;
        clean.push_back(item);
    }
    clean = with_private_shelf(std::move(clean));
    write_atomic(root_ / "shelves.json", clean.dump(2));
    return clean;
}
Json Library::import_book(const fs::path &file)
{
    bool created = false;
    return import_file(file, nullptr, created);
}
// `source` fields are written into a newly created book.json; an existing book is returned as is.
Json Library::import_file(const fs::path &file, const Json &source, bool &created)
{
    created = false;
    auto id = content_id(file);
    auto final = book_path(id);
    if (fs::exists(final / "book.json"))
        return get(id);
    auto stage = root_ / ("staging-" + id);
    if (fs::exists(stage))
        fs::remove_all(stage);
    try
    {
        auto extension = utf8(file.extension());
        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        // PDFs are kept as they are; Kindle books (MOBI / PRC / AZW / AZW3) become an EPUB package first.
        auto book = extension == ".pdf" ? import_pdf(file, stage)
                    : is_kindle_file(file) ? import_kindle(file, stage)
                                           : import_epub(file, stage);
        book["id"] = id;
        book["addedAt"] = now();
        book["lastRead"] = 0;
        if (source.is_object())
            for (const auto &[key, value] : source.items()) book[key] = value;
        write_atomic(stage / "book.json", book.dump(2));
        fs::rename(stage, final);
        created = true;
        return book;
    }
    catch (...)
    {
        std::error_code error;
        fs::remove_all(stage, error);
        throw;
    }
}
void Library::remove_book(const std::string &id)
{
    Json book;
    try { book = Json::parse(read_file(book_path(id) / "book.json")); }
    catch (const std::exception &) {}
    delete_book(id);
    // A folder book deleted here, and the folder's other copies of it, stay out of the library
    // when the folder is refreshed; 整理书库 forgets them once their files are gone.
    auto index = folder_index();
    bool changed = false;
    if (const auto source = book.is_object() ? book.value("source", std::string()) : std::string(); !source.empty())
    {
        index["removed"].push_back({{"path", source}, {"folder", book.value("sourceFolder", std::string())}});
        changed = true;
    }
    auto &linked = index["linked"];
    for (auto it = linked.begin(); it != linked.end();)
    {
        if (it->value("id", std::string()) != id) { ++it; continue; }
        index["removed"].push_back({{"path", it->value("path", std::string())}, {"folder", it->value("folder", std::string())}});
        it = linked.erase(it);
        changed = true;
    }
    // The book is already deleted; failing to note it only lets a refresh add it again.
    if (changed)
        try { save_folder_index(index); }
        catch (const std::exception &) {}
}
void Library::delete_book(const std::string &id)
{
    auto path = book_path(id);
    if (!fs::exists(path / "book.json"))
        throw std::runtime_error("图书不存在或已被删除");
    // Hide the book first; restore it if the database transaction fails.
    auto removed = root_ / ("removed-" + id);
    if (fs::exists(removed)) fs::remove_all(removed);
    fs::rename(path, removed);
    try { annotations_->remove_book(id); }
    catch (...) { fs::rename(removed, path); throw; }
    // A locked resource must not turn a completed deletion into an error.
    std::error_code error;
    fs::remove_all(removed, error);
}
Json Library::remove_books(const Json &ids)
{
    if (!ids.is_array())
        throw std::runtime_error("图书列表格式无效");
    Json deleted = Json::array(), errors = Json::array();
    for (const auto &value : ids)
    {
        const auto id = value.is_string() ? value.get<std::string>() : std::string();
        if (std::find(deleted.begin(), deleted.end(), id) != deleted.end())
            continue;
        try
        {
            remove_book(id);
            deleted.push_back(id);
        }
        catch (const std::exception &e)
        {
            errors.push_back({{"id", id}, {"message", e.what()}});
        }
    }
    return {{"deleted", deleted}, {"errors", errors}};
}
Json Library::folder_index() const
{
    Json index = Json::object();
    const auto path = root_ / "folder-index.json";
    try
    {
        if (fs::exists(path)) index = Json::parse(read_file(path));
    }
    catch (const std::exception &)
    {
        // An unreadable index only means a refresh hashes those files again and links them anew.
        index = Json::object();
    }
    if (!index.is_object()) index = Json::object();
    for (const auto *list : {"linked", "removed"})
        if (!index.contains(list) || !index[list].is_array()) index[list] = Json::array();
    return index;
}
void Library::save_folder_index(const Json &index) const
{
    write_atomic(root_ / "folder-index.json", index.dump(2));
}
// Reference: calibre gui2/auto_add.py (Worker.auto_add), which watches one folder and adds the
// book files it finds. Here the folder is read on request instead of watched, the files stay
// where they are, and the absolute path (not a staging copy) tells which files are known.
Json Library::folder_scan(const fs::path &folder) const
{
    if (folder.empty()) throw std::runtime_error("请先选择书库文件夹");
    std::error_code error;
    if (!fs::is_directory(folder, error)) throw std::runtime_error("书库文件夹不存在或无法访问：" + utf8(folder));
    std::unordered_set<std::string> known;
    for (auto &entry : fs::directory_iterator(root_ / "books"))
    {
        try
        {
            const auto book = Json::parse(read_file(entry.path() / "book.json"));
            if (const auto source = book.value("source", std::string()); !source.empty()) known.insert(source_key(path8(source)));
        }
        catch (const std::exception &) {}
    }
    const auto index = folder_index();
    for (const auto *list : {"linked", "removed"})
        for (const auto &entry : index[list])
            if (const auto path = entry.value("path", std::string()); !path.empty()) known.insert(source_key(path8(path)));
    std::vector<fs::path> found;
    for (fs::recursive_directory_iterator it(folder, fs::directory_options::skip_permission_denied, error), end;
         !error && it != end; it.increment(error))
    {
        std::error_code ignored;
        if (is_book_file(it->path()) && it->is_regular_file(ignored) && it->file_size(ignored) > 0)
            found.push_back(it->path());
    }
    if (error) throw std::runtime_error("无法读取书库文件夹：" + utf8(folder));
    std::sort(found.begin(), found.end());
    Json pending = Json::array();
    size_t skipped = 0;
    for (const auto &file : found)
    {
        if (known.contains(source_key(file))) ++skipped;
        else pending.push_back(native_text(file));
    }
    return {{"pending", pending}, {"skipped", skipped}};
}
Json Library::folder_add(const fs::path &folder, const fs::path &file)
{
    if (folder.empty()) throw std::runtime_error("请先选择书库文件夹");
    const auto key = source_key(file);
    std::error_code error;
    if (!key.starts_with(folder_prefix(folder)) || !is_book_file(file) || !fs::is_regular_file(file, error))
        throw std::runtime_error("不是书库文件夹中的电子书：" + utf8(file.filename()));
    const auto path = native_text(file), root = native_text(folder);
    bool created = false;
    auto book = import_file(absolute_path(file), {{"source", path}, {"sourceFolder", root}}, created);
    // The same content is already in the library (imported by hand, or another copy in the
    // folder): remember this path, so the next refresh does not read the file again.
    if (!created && source_key(path8(book.value("source", std::string()))) != key)
    {
        auto index = folder_index();
        auto &linked = index["linked"];
        if (std::none_of(linked.begin(), linked.end(), [&](const Json &entry) { return source_key(path8(entry.value("path", std::string()))) == key; }))
        {
            linked.push_back({{"path", path}, {"id", book.at("id")}, {"folder", root}});
            save_folder_index(index);
        }
    }
    book.erase("bookmarks");
    return {{"book", book}, {"created", created}};
}
Json Library::folder_tidy(const Json *remove)
{
    if (remove && !remove->is_array()) throw std::runtime_error("图书列表格式无效");
    auto index = folder_index();
    bool changed = false;
    Json books = Json::array();
    for (auto &entry : fs::directory_iterator(root_ / "books"))
    {
        Json book;
        try { book = Json::parse(read_file(entry.path() / "book.json")); }
        catch (const std::exception &) { continue; }
        const auto source = book.value("source", std::string());
        if (!source_gone(source, book.value("sourceFolder", std::string()))) continue;
        const auto id = book.value("id", std::string());
        // Moved within the folder: a refresh found the same content at another path. The book,
        // with its progress, shelves and notes, follows the file.
        auto &linked = index["linked"];
        const auto moved = std::find_if(linked.begin(), linked.end(), [&](const Json &item) {
            std::error_code error;
            return item.value("id", std::string()) == id && fs::is_regular_file(path8(item.value("path", std::string())), error);
        });
        if (moved != linked.end())
        {
            try
            {
                auto stored = get(id);
                stored["source"] = moved->value("path", std::string());
                stored["sourceFolder"] = moved->value("folder", std::string());
                store(id, stored);
                linked.erase(moved);
                changed = true;
                continue;
            }
            catch (const std::exception &) {}
        }
        books.push_back({{"id", id}, {"title", book.value("title", std::string())}, {"path", source}});
    }
    // Linked and deleted files that are gone from the folder are no longer worth remembering.
    for (const auto *list : {"linked", "removed"})
    {
        auto &entries = index[list];
        const auto before = entries.size();
        entries.erase(std::remove_if(entries.begin(), entries.end(), [](const Json &item) {
            return source_gone(item.value("path", std::string()), item.value("folder", std::string()));
        }), entries.end());
        changed = changed || entries.size() != before;
    }
    if (changed) save_folder_index(index);
    if (!remove) return {{"books", books}};
    Json removed = Json::array(), errors = Json::array();
    for (const auto &value : *remove)
    {
        const auto id = value.is_string() ? value.get<std::string>() : std::string();
        if (std::find(removed.begin(), removed.end(), id) != removed.end()) continue;
        if (std::none_of(books.begin(), books.end(), [&](const Json &book) { return book.at("id") == id; })) continue;
        try
        {
            delete_book(id);
            removed.push_back(id);
        }
        catch (const std::exception &e)
        {
            errors.push_back({{"id", id}, {"message", e.what()}});
        }
    }
    return {{"removed", removed}, {"errors", errors}};
}
Json Library::save_position(const std::string &id, const Json &position)
{
    auto book = get(id);
    auto chapter = position.value("chapter", 0);
    double ratio = position.value("ratio", 0.0);
    if (chapter < 0 || static_cast<size_t>(chapter) > book["chapters"].size() || !std::isfinite(ratio))
        throw std::runtime_error("无效阅读位置");
    ratio = std::clamp(ratio, 0.0, 1.0);
    book["position"] = {{"chapter", chapter}, {"ratio", ratio}};
    fill_reading_lengths(id, book);
    book["progress"] = book_progress(book, chapter, ratio);
    book["progressVersion"] = progress_version;
    book["lastRead"] = now();
    store(id, book);
    return book;
}
Json Library::toggle_bookmark(const std::string &id, const Json &mark)
{
    auto book = get(id);
    int c = mark.at("chapter");
    double r = mark.value("ratio", 0.0);
    if (c < 0 || static_cast<size_t>(c) >= book["chapters"].size() || !std::isfinite(r) || r < 0 || r > 1)
        throw std::runtime_error("无效书签");
    book["bookmarks"]=annotations_->toggle_bookmark(id,{{"chapter",c},{"ratio",r},{"title",mark.value("title",std::string())}});
    return book;
}
Json Library::search(const std::string &id, const std::string &query) const
{
    if (query.empty() || query.size() > 256)
        return Json::array();
    // Every match, not just a chapter's first: the reader lists each one and lands on the one
    // clicked. ASCII letters match regardless of case, as the reader's in-chapter find does.
    // `before` is the text leading up to the match; with `occurrence` (the match's index in the
    // chapter) it picks the same match in the rendered chapter, whose text differs from this one
    // in whitespace and block breaks.
    constexpr size_t max_results = 500;
    const auto fold = [](std::string value) {
        for (auto &c : value)
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        return value;
    };
    const auto lead = [](const std::string &text, size_t at) { // back to a UTF-8 code point start
        while (at > 0 && at < text.size() && (static_cast<unsigned char>(text[at]) & 0xc0) == 0x80) --at;
        return at;
    };
    const auto needle = fold(query);
    auto book = get(id);
    Json results = Json::array();
    for (size_t i = 0; i < book["chapters"].size() && results.size() < max_results; ++i)
    {
        const auto text = read_file(book_path(id) / "search" / (std::to_string(i) + ".txt"));
        const auto folded = fold(text);
        size_t occurrence = 0;
        for (size_t pos = folded.find(needle); pos != folded.npos && results.size() < max_results;
             pos = folded.find(needle, pos + needle.size()), ++occurrence)
        {
            const size_t begin = lead(text, pos > 60 ? pos - 60 : 0);
            const size_t after = pos + needle.size();
            size_t end = std::min(text.size(), after + 120);
            if (end < text.size()) end = lead(text, end);
            results.push_back({{"chapter", i},
                               {"title", book["chapters"][i]["title"]},
                               {"occurrence", occurrence},
                               {"before", text.substr(begin, pos - begin)},
                               {"match", text.substr(pos, needle.size())},
                               {"after", text.substr(after, end - after)},
                               {"snippet", text.substr(begin, end - begin)}});
        }
    }
    return results;
}
Json Library::chapter_lengths(const std::string &id) const
{
    auto book = get(id);
    Json lengths = Json::array();
    for (size_t i = 0; i < book["chapters"].size(); ++i)
    {
        const auto text = read_file(book_path(id) / "search" / (std::to_string(i) + ".txt"));
        size_t count = 0;
        for (size_t at = 0; at < text.size();)
        {
            // Decode one UTF-8 code point; malformed bytes count as one unit and move on.
            const auto lead = static_cast<unsigned char>(text[at]);
            const size_t size = lead < 0x80 ? 1 : lead >> 5 == 6 ? 2 : lead >> 4 == 14 ? 3 : lead >> 3 == 30 ? 4 : 1;
            char32_t cp = size == 1 ? lead : lead & (0x7f >> size);
            for (size_t k = 1; k < size && at + k < text.size(); ++k)
                cp = (cp << 6) | (static_cast<unsigned char>(text[at + k]) & 0x3f);
            at += size;
            // Matches the reader's \s: ASCII and Unicode spaces, line separators and the BOM.
            const bool space = cp == ' ' || (cp >= 0x09 && cp <= 0x0d) || cp == 0xa0 || cp == 0x1680 ||
                               (cp >= 0x2000 && cp <= 0x200a) || cp == 0x2028 || cp == 0x2029 || cp == 0x202f ||
                               cp == 0x205f || cp == 0x3000 || cp == 0xfeff;
            if (!space)
                count += cp > 0xffff ? 2 : 1;
        }
        lengths.push_back(count);
    }
    return lengths;
}
Json Library::reading_lengths(const std::string &id)
{
    auto book = get(id);
    Json lengths = Json::array();
    if (book.value("format", std::string()) == "PDF") return lengths;
    if (fill_reading_lengths(id, book)) store(id, book);
    for (const auto &chapter : book["chapters"])
        lengths.push_back(chapter.at("readingLength"));
    return lengths;
}
std::string Library::agent_chapter_file(size_t index)
{
    auto number = std::to_string(index + 1);
    return "book/chapters/" + std::string(number.size() < 4 ? 4 - number.size() : 0, '0') + number + ".txt";
}
std::vector<std::pair<std::string, std::string>> Library::agent_book_files(const std::string &id) const
{
    const auto book = get(id);
    const auto &chapters = book.at("chapters");
    std::vector<std::pair<std::string, std::string>> files;
    auto one_line = [](std::string text) {
        std::replace_if(text.begin(), text.end(), [](char c) { return c == '\r' || c == '\n' || c == '\t'; }, ' ');
        return text;
    };
    std::string index = "# 《" + one_line(book.value("title", std::string())) + "》";
    if (auto author = book.value("author", std::string()); !author.empty()) index += " " + one_line(author);
    index += "\n\n这是读者正在读的整本书的纯文本，每个文件是一章（按阅读顺序）。先用检索工具按关键词搜索，再读取命中的片段；"
             "不需要一次读完整本书。\n\n## 章节文件\n\n";
    std::unordered_map<std::string, size_t> by_href;
    for (size_t i = 0; i < chapters.size(); ++i)
    {
        const auto file = agent_chapter_file(i);
        const auto href = chapters[i].value("href", std::string());
        by_href.emplace(href, i);
        index += "- " + file.substr(5) + "：" + one_line(chapters[i].value("title", std::string())) + "\n";
        std::string text;
        try { text = read_file(book_path(id) / "search" / (std::to_string(i) + ".txt")); }
        catch (const std::exception &) {}
        files.emplace_back(file, std::move(text));
    }
    // The publisher's TOC, mapped to chapter files; one file may hold several sections.
    const auto &toc = book.value("toc", Json::array());
    if (!toc.empty())
    {
        index += "\n## 目录\n\n";
        for (const auto &entry : toc)
        {
            auto href = entry.value("href", std::string());
            href = href.substr(0, href.find('#'));
            auto found = by_href.find(href);
            index += std::string(2 * std::clamp(entry.value("depth", 0), 0, 8), ' ') + "- " +
                     one_line(entry.value("title", std::string())) +
                     (found != by_href.end() ? "（" + agent_chapter_file(found->second).substr(5) + "）" : "") + "\n";
        }
    }
    files.emplace(files.begin(), "book/index.md", std::move(index));
    return files;
}
Json Library::info(const std::string &id) const
{
    const auto book = get(id);
    const auto path = book_path(id);
    // Reading the cached OPF keeps details available for books imported before this view existed.
    Json metadata = Json::object();
    try
    {
        metadata = read_opf_metadata(path / "content");
    }
    catch (const std::exception &)
    {
    }
    WordCount count;
    for (size_t i = 0; i < book["chapters"].size(); ++i)
    {
        std::string text;
        try
        {
            pugi::xml_document doc;
            const auto markup =
                xml_compatible_entities(read_file(path / "content" / path8(book["chapters"][i].at("href").get<std::string>())));
            if (doc.load_buffer(markup.data(), markup.size()))
                text = reading_text(doc);
        }
        catch (const std::exception &)
        {
        }
        // Search text breaks words at inline markup, so it is only the fallback.
        if (text.empty())
        {
            const auto search = path / "search" / (std::to_string(i) + ".txt");
            if (fs::exists(search))
                text = read_file(search);
        }
        count += count_words(text);
    }
    const auto fallback = [&](const char *key, const Json &value) {
        if (!metadata.contains(key) || metadata[key] == "" || metadata[key] == Json::array())
            metadata[key] = value;
    };
    fallback("title", book.value("title", std::string()));
    const auto author = book.value("author", std::string());
    fallback("authors", author.empty() || author == "未知作者" ? Json::array() : Json::array({author}));
    fallback("publisher", book.value("publisher", std::string()));
    const auto language = book.value("language", std::string());
    fallback("languages", language.empty() ? Json::array() : Json::array({language}));
    fallback("subjects", book.value("subjects", Json::array()));
    metadata["id"] = id;
    metadata["format"] = book.value("format", std::string("EPUB"));
    metadata["fileBytes"] = book.value("fileBytes", Json());
    metadata["addedAt"] = book.value("addedAt", Json());
    metadata["lastRead"] = book.value("lastRead", Json());
    metadata["progress"] = book.value("progress", 0.0);
    metadata["chapters"] = book["chapters"].size();
    metadata["words"] = {{"cjk", count.cjk},
                         {"words", count.words},
                         {"punctuation", count.punctuation},
                         {"withPunctuation", count.cjk + count.words + count.punctuation},
                         {"withoutPunctuation", count.cjk + count.words}};
    return metadata;
}
Json Library::settings() const
{
    const auto config = root_ / "config.toml";
    if (fs::exists(config))
    {
        try { return parse_settings_toml(read_file(config)); }
        catch (const std::exception &error)
        {
            throw std::runtime_error("无法读取配置 " + utf8(config) + ": " + error.what());
        }
    }
    auto settings = default_settings();
    const auto legacy = root_ / "settings.json";
    if (fs::exists(legacy))
        settings = normalize_settings(Json::parse(read_file(legacy)));
    // Keep legacy settings as a backup, but use TOML exclusively after migration.
    write_atomic(config, format_settings_toml(settings));
    return settings;
}
Json Library::save_settings(const Json &patch)
{
    auto settings = patch_settings(this->settings(), patch);
    write_atomic(root_ / "config.toml", format_settings_toml(settings));
    return settings;
}
std::string Library::export_notes(const std::string &id) const
{
    const auto book = get(id);
    const auto notes = annotations_->list(id);
    const auto conversations = annotations_->export_agent_sessions(id);
    if (notes.empty() && conversations.empty()) return {};
    Json chapters = Json::array();
    for (const auto &chapter : book.at("chapters")) chapters.push_back(chapter.at("href"));
    // Design reference: calibre gui2/viewer/highlights.py Export.exported_data and
    // db/annotations.py merge_annot_lists. This independent format uses our content ID,
    // chapter resources and UTF-16 text anchors rather than calibre's EPUB CFI data.
    Json archive = {{"type", "dr-reader-notes"}, {"version", 1}, {"exportedAt", now()},
                    {"book", {{"id", id}, {"title", book.value("title", "")},
                              {"author", book.value("author", "")}, {"chapters", chapters}}},
                    {"annotations", notes}};
    // Optional in version 1: earlier releases ignore it, and files without it import as before.
    if (!conversations.empty()) archive["conversations"] = conversations;
    auto data = archive.dump(2) + "\n";
    if (notes.size() > 10000 || conversations.size() > 10000 || data.size() > notes_max_bytes)
        throw std::runtime_error("笔记、对话数量或文件大小超出备份范围（各最多 10000 条、共 32 MiB）");
    return data;
}
Json Library::import_notes(const std::string &id, std::string_view data)
{
    const auto book = get(id);
    if (data.size() > notes_max_bytes) throw std::runtime_error("笔记文件不能超过 32 MiB");
    try
    {
        const auto archive = Json::parse(data, [](int depth, Json::parse_event_t, Json &) {
            if (depth > 32) throw std::runtime_error("笔记文件嵌套过深");
            return true;
        });
        if (!archive.is_object() || archive.at("type") != "dr-reader-notes")
            throw std::runtime_error("请选择 DR Reader 导出的 .drnotes 笔记文件，Markdown 不支持导入");
        if (!archive.at("version").is_number_integer() || archive.at("version") != 1)
            throw std::runtime_error("不支持此笔记文件版本，请升级 DR Reader");
        if (archive.at("book").at("id") != id)
            throw std::runtime_error("笔记不属于这本图书，请在导出笔记时使用的同一 EPUB 上导入");
        Json chapters = Json::array();
        for (const auto &chapter : book.at("chapters")) chapters.push_back(chapter.at("href"));
        if (archive.at("book").at("chapters") != chapters)
            throw std::runtime_error("图书章节布局与笔记备份不一致，无法安全恢复位置");
        const auto &notes = archive.at("annotations");
        if (!notes.is_array() || notes.size() > 10000)
            throw std::runtime_error("笔记列表无效或超过 10000 条");
        for (const auto &note : notes)
        {
            for (auto key : {"id", "bookId", "href", "quote", "prefix", "suffix", "note", "color", "style"})
                if (!note.at(key).is_string()) throw std::runtime_error("笔记文本字段无效");
            for (auto key : {"chapter", "start", "end"})
                if (!note.at(key).is_number_integer() || note.at(key) < 0 || note.at(key) > 2147483647)
                    throw std::runtime_error("笔记位置无效");
            const auto chapter = note.at("chapter").get<size_t>();
            if (note.at("bookId") != id || chapter >= chapters.size() || note.at("href") != chapters[chapter])
                throw std::runtime_error("笔记章节不属于当前图书");
        }
        Json conversations = Json::array();
        if (archive.contains("conversations"))
        {
            conversations = archive.at("conversations");
            if (!conversations.is_array() || conversations.size() > 10000)
                throw std::runtime_error("对话列表无效或超过 10000 段");
            for (const auto &session : conversations)
                if (!session.is_object() || session.value("bookId", id) != id)
                    throw std::runtime_error("对话不属于当前图书");
        }
        auto result = annotations_->import_backup(id, notes, conversations);
        if (!archive.contains("conversations"))
            for (auto key : {"conversationsImported", "conversationsSkipped"}) result.erase(key);
        return result;
    }
    catch (const Json::exception &)
    {
        throw std::runtime_error("笔记文件格式无效，请选择 DR Reader 导出的 .drnotes 文件；旧 Markdown 无法恢复标注位置");
    }
}
std::string Library::export_notes_markdown(const std::string &id) const
{
    const auto book = get(id);
    const auto notes = annotations_->list(id);
    const auto conversations = annotations_->export_agent_sessions(id);
    if (notes.empty() && conversations.empty()) return {};
    const auto escaped = [](const std::string &text) {
        std::string result;
        for (char c : text)
        {
            if (c == '\r') continue;
            if (std::string_view("\\`*_{}[]<>()#+.!|-").find(c) != std::string_view::npos) result += '\\';
            result += c;
        }
        return result;
    };
    std::ostringstream out;
    out << "# " << escaped(book.value("title", std::string("阅读笔记"))) << "\n\n";
    const auto author = book.value("author", std::string());
    if (!author.empty()) out << "作者：" << escaped(author) << "\n\n";
    // Notes are grouped by the TOC section holding their quote, not by the chapter file: one file
    // can contain several stories, each with its own TOC entry.
    const auto &chapters = book.at("chapters");
    std::unordered_map<int, SectionLocator> locators;
    std::string previous;
    int previous_chapter = -1;
    // PDF chapters are pages ("page-N", no content file): a note's section is the outline entry
    // starting at or before its page, and every note cites its page.
    const bool pdf = book.value("format", std::string()) == "PDF";
    std::vector<std::pair<int, std::string>> outline;
    if (pdf)
        for (const auto &item : book.value("toc", Json::array()))
        {
            const auto href = item.value("href", std::string()), title = item.value("title", std::string());
            // Without an outline the TOC lists the pages themselves; those are no sections.
            if (!href.starts_with("page-") || title.empty() || title == "第 " + href.substr(5) + " 页") continue;
            try { outline.emplace_back(std::stoi(href.substr(5)) - 1, title); }
            catch (const std::exception &) {}
        }
    for (const auto &note : notes)
    {
        const int chapter = note.at("chapter");
        const bool known = chapter >= 0 && static_cast<size_t>(chapter) < chapters.size();
        std::string title = known ? chapters[chapter].value("title", std::string()) : "";
        if (pdf)
        {
            // The outline keeps PDF order, but nested entries can share a page: take the last.
            title.clear();
            int best = -1;
            for (const auto &[page, name] : outline)
                if (page <= chapter && page >= best) { best = page; title = name; }
            if (title.empty()) title = "正文";
            if (title != previous)
            {
                out << "## " << escaped(title) << "\n\n";
                previous = title;
            }
        }
        else if (known)
        {
            auto found = locators.find(chapter);
            if (found == locators.end())
                found = locators.emplace(chapter, SectionLocator::load(book_path(id) / "content",
                    chapters[chapter].value("href", std::string()), book.value("toc", Json::array()))).first;
            const auto &locator = found->second;
            if (locator.has_sections())
                if (auto offset = locator.locate(note))
                    if (auto section = locator.title_at(*offset); !section.empty()) title = section;
        }
        if (title.empty()) title = "第 " + std::to_string(chapter + 1) + " 节";
        if (!pdf && (chapter != previous_chapter || title != previous))
        {
            out << "## " << escaped(title) << "\n\n";
            previous = title;
            previous_chapter = chapter;
        }
        std::istringstream quote(escaped(note.value("quote", std::string())));
        std::string line;
        while (std::getline(quote, line)) out << "> " << line << '\n';
        const auto style = note.value("style", std::string("highlight"));
        out << "\n标注：" << (style == "underline" ? "下划线" : style == "note" ? "笔记" : "高亮");
        if (pdf) out << "　·　第 " << chapter + 1 << " 页";
        out << "\n";
        const auto text = note.value("note", std::string());
        if (!text.empty()) out << "\n**笔记**\n\n" << escaped(text) << "\n";
        out << "\n---\n\n";
    }
    if (conversations.empty()) return out.str();
    // Questions and passages are the reader's text and stay escaped; answers are the model's
    // Markdown, kept as written but with headings demoted below this section's own.
    out << "## AI 问书\n\n";
    for (const auto &session : conversations)
    {
        auto title = session.value("title", std::string());
        out << "### " << escaped(title.empty() ? std::string("未命名对话") : title) << "\n\n";
        for (const auto &message : session.at("messages"))
        {
            const auto text = message.value("text", std::string());
            if (message.value("role", std::string()) == "user")
            {
                const auto quote = message.value("quote", std::string());
                if (!quote.empty())
                {
                    std::istringstream lines(escaped(quote));
                    std::string line;
                    while (std::getline(lines, line)) out << "> " << line << '\n';
                    out << '\n';
                }
                out << "**读者**：" << escaped(text) << "\n\n";
                continue;
            }
            auto label = message.value("label", std::string());
            out << "**" << escaped(label.empty() ? std::string("AI") : label) << "**"
                << (message.value("stopped", false) ? "（回答被中途停止）" : "") << "：\n\n";
            std::istringstream lines(text);
            std::string line;
            while (std::getline(lines, line))
            {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.starts_with("#"))
                {
                    const auto text_start = line.find_first_not_of('#');
                    line = "####" + (text_start == line.npos ? std::string() : line.substr(text_start));
                }
                out << line << '\n';
            }
            out << '\n';
        }
        out << "---\n\n";
    }
    return out.str();
}
Json Library::annotations(const std::string& id) const {get(id);return annotations_->list(id);}
Json Library::save_annotation(const std::string& id,const Json& annotation){auto book=get(id);int chapter=annotation.at("chapter");if(chapter<0||static_cast<size_t>(chapter)>=book["chapters"].size()||annotation.at("href")!=book["chapters"][chapter]["href"])throw std::runtime_error("标注章节不属于当前书籍");return annotations_->save(id,annotation);}
void Library::remove_annotation(const std::string& id,const std::string& annotation_id){get(id);annotations_->remove(id,annotation_id);}
Json Library::agent_sessions(const std::string& id) const{get(id);return annotations_->agent_sessions(id);}
Json Library::agent_session(const std::string& id,const std::string& session) const{get(id);return annotations_->agent_session(id,session);}
Json Library::save_agent_session(const std::string& id,const Json& session){get(id);return annotations_->save_agent_session(id,session);}
void Library::remove_agent_session(const std::string& id,const std::string& session){get(id);annotations_->remove_agent_session(id,session);}
std::string Library::lookup_url(const std::string& dictionary,const std::string& text)const{return dictionary_url(settings(),dictionary,text);}
} // namespace dr
