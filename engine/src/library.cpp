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
#include <unordered_map>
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
int64_t now()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}
} // namespace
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
    book["bookmarks"]=annotations_->bookmarks(id);
    return book;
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
        write_atomic(stage / "book.json", book.dump(2));
        fs::rename(stage, final);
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
Json Library::save_position(const std::string &id, const Json &position)
{
    auto book = get(id);
    auto chapter = position.value("chapter", 0);
    double ratio = position.value("ratio", 0.0);
    if (chapter < 0 || static_cast<size_t>(chapter) > book["chapters"].size() || !std::isfinite(ratio))
        throw std::runtime_error("无效阅读位置");
    ratio = std::clamp(ratio, 0.0, 1.0);
    book["position"] = {{"chapter", chapter}, {"ratio", ratio}};
    book["progress"] = static_cast<size_t>(chapter) == book["chapters"].size() ? 1.0
        : std::min(0.999, (chapter + ratio) / static_cast<double>(book["chapters"].size()));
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
    auto book = get(id);
    Json results = Json::array();
    for (size_t i = 0; i < book["chapters"].size() && results.size() < 100; ++i)
    {
        auto text = read_file(book_path(id) / "search" / (std::to_string(i) + ".txt"));
        auto pos = text.find(query);
        if (pos != text.npos)
        {
            size_t begin = pos > 90 ? pos - 90 : 0;
            while (begin < pos && (static_cast<unsigned char>(text[begin]) & 0xc0) == 0x80)
                ++begin;
            size_t end = std::min(text.size(), pos + query.size() + 150);
            while (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xc0) == 0x80)
                ++end;
            results.push_back({{"chapter", i},
                               {"title", book["chapters"][i]["title"]},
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
