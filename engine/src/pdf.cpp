#include "dr/pdf.h"
#include "dr/library.h"
#include "dr/sections.h"
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <fstream>
#include <stdexcept>
namespace dr
{
namespace
{
bool valid_utf8(std::string_view text)
{
    for (size_t i = 0; i < text.size();)
    {
        unsigned char c = text[i];
        size_t length = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 0;
        if (!length || i + length > text.size()) return false;
        for (size_t k = 1; k < length; ++k)
            if ((static_cast<unsigned char>(text[i + k]) >> 6) != 2) return false;
        i += length;
    }
    return true;
}
/** A short, single-line string from the page, or empty when it is not one. */
std::string plain(const Json &value, size_t limit)
{
    if (!value.is_string()) return {};
    auto text = value.get<std::string>();
    if (text.size() > limit || !valid_utf8(text)) return {};
    std::replace_if(text.begin(), text.end(), [](char c) { return c == '\r' || c == '\n' || c == '\t' || c == '\0'; }, ' ');
    auto first = text.find_first_not_of(' '), last = text.find_last_not_of(' ');
    return first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
}
std::string page_href(size_t page) { return "page-" + std::to_string(page + 1); }
std::string trim(std::string text)
{
    const auto first = text.find_first_not_of(' '), last = text.find_last_not_of(' ');
    return first == std::string::npos ? std::string() : text.substr(first, last - first + 1);
}
} // namespace

std::pair<std::string, std::string> pdf_name_metadata(std::string name)
{
    // calibre: underscores read as spaces, then "(?P<title>.+) - (?P<author>[^_]+)". The greedy
    // title takes everything up to the last " - "; without one the whole name is the title.
    std::replace(name.begin(), name.end(), '_', ' ');
    const auto split = name.rfind(" - ");
    if (split == std::string::npos || split == 0 || split + 3 >= name.size()) return {trim(name), {}};
    return {trim(name.substr(0, split)), trim(name.substr(split + 3))};
}

Json import_pdf(const fs::path &file, const fs::path &destination)
{
    const auto bytes = fs::file_size(file);
    if (bytes > 1024ull * 1024 * 1024) throw std::runtime_error("PDF 超过 1 GiB，无法导入");
    std::string head(5, '\0');
    {
        std::ifstream in(file, std::ios::binary);
        if (!in || !in.read(head.data(), 5)) throw std::runtime_error("无法读取 PDF 文件");
    }
    if (head != "%PDF-") throw std::runtime_error("不是有效的 PDF 文件");
    fs::create_directories(destination / "content");
    fs::create_directories(destination / "search");
    // The original stays untouched; the reader only ever opens this copy.
    fs::copy_file(file, destination / pdf_file_name);
    auto [title, author] = pdf_name_metadata(utf8(file.stem()));
    if (title.empty()) title = utf8(file.stem());
    return {{"title", title}, {"author", author.empty() ? "未知作者" : author}, {"language", ""}, {"publisher", ""},
            {"cover", ""}, {"chapters", Json::array()}, {"toc", Json::array()}, {"warnings", Json::array()},
            {"progress", 0.0}, {"position", Json::object()}, {"bookmarks", Json::array()}, {"subjects", Json::array()},
            {"format", "PDF"}, {"file", pdf_file_name}, {"fileBytes", bytes}, {"pdfIndexed", false},
            // Nothing to migrate: the titles are the page's own, and pages carry no sections.
            {"tocTitleVersion", toc_title_version}, {"bookmarkSectionVersion", bookmark_section_version}};
}

std::string decode_image_data_url(std::string_view url, std::string &extension, size_t limit)
{
    static constexpr std::pair<std::string_view, const char *> kinds[] = {
        {"data:image/jpeg;base64,", ".jpg"}, {"data:image/png;base64,", ".png"}, {"data:image/webp;base64,", ".webp"}};
    std::string_view data;
    for (auto &[prefix, ext] : kinds)
        if (url.starts_with(prefix))
        {
            data = url.substr(prefix.size());
            extension = ext;
        }
    if (data.empty() || data.size() % 4 || data.size() / 4 * 3 > limit) throw std::runtime_error("封面图片格式无效或过大");
    std::array<int, 256> table;
    table.fill(-1);
    const std::string_view alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (size_t i = 0; i < alphabet.size(); ++i) table[static_cast<unsigned char>(alphabet[i])] = static_cast<int>(i);
    std::string out;
    out.reserve(data.size() / 4 * 3);
    for (size_t i = 0; i < data.size(); i += 4)
    {
        int values[4];
        int padding = 0;
        for (int k = 0; k < 4; ++k)
        {
            const char c = data[i + k];
            // Padding only at the very end.
            if (c == '=' && i + 4 == data.size() && k >= 2) { values[k] = 0; ++padding; continue; }
            if (padding || (values[k] = table[static_cast<unsigned char>(c)]) < 0) throw std::runtime_error("封面图片格式无效");
        }
        const unsigned triple = (values[0] << 18) | (values[1] << 12) | (values[2] << 6) | values[3];
        out.push_back(static_cast<char>(triple >> 16));
        if (padding < 2) out.push_back(static_cast<char>(triple >> 8 & 0xff));
        if (padding < 1) out.push_back(static_cast<char>(triple & 0xff));
    }
    return out;
}

void Library::save_pdf_text(const std::string &id, size_t start, const Json &texts)
{
    const auto dir = book_path(id);
    auto book = Json::parse(read_file(dir / "book.json"));
    if (book.value("format", std::string()) != "PDF") throw std::runtime_error("这本书不是 PDF");
    if (!texts.is_array() || start > pdf_max_pages || texts.size() > pdf_max_pages - start)
        throw std::runtime_error("PDF 页码无效");
    fs::create_directories(dir / "search");
    for (size_t i = 0; i < texts.size(); ++i)
    {
        if (!texts[i].is_string()) throw std::runtime_error("PDF 文字格式无效");
        const auto &text = texts[i].get_ref<const std::string &>();
        if (text.size() > 4 * 1024 * 1024 || !valid_utf8(text)) throw std::runtime_error("PDF 文字格式无效");
        write_atomic(dir / "search" / (std::to_string(start + i) + ".txt"), text);
    }
}

Json Library::save_pdf_index(const std::string &id, const Json &index)
{
    const auto dir = book_path(id);
    auto book = Json::parse(read_file(dir / "book.json"));
    if (book.value("format", std::string()) != "PDF") throw std::runtime_error("这本书不是 PDF");
    const auto pages = index.at("pages").get<size_t>();
    if (pages == 0 || pages > pdf_max_pages) throw std::runtime_error("PDF 页数无效");
    Json chapters = Json::array();
    for (size_t page = 0; page < pages; ++page)
    {
        // Pages whose text never arrived (a failed batch) still read and search as empty.
        const auto text = dir / "search" / (std::to_string(page) + ".txt");
        if (!fs::exists(text)) write_atomic(text, "");
        chapters.push_back({{"title", "第 " + std::to_string(page + 1) + " 页"}, {"href", page_href(page)},
                            {"source", pdf_file_name}, {"bytes", fs::file_size(text)}});
    }
    // The document outline, flattened as pdf.js lists it; without one every page is an entry,
    // as import_epub falls back to the chapters.
    Json toc = Json::array();
    const auto outline = index.value("toc", Json::array());
    if (outline.is_array())
        for (const auto &entry : outline)
        {
            if (toc.size() >= 10000 || !entry.is_object() || !entry.contains("page") || !entry["page"].is_number_integer()) continue;
            const auto page = entry["page"].get<long long>();
            const auto title = clean_toc_title(plain(entry.value("title", Json()), 1024));
            if (page < 0 || static_cast<size_t>(page) >= pages || title.empty()) continue;
            toc.push_back({{"title", title}, {"href", page_href(static_cast<size_t>(page))},
                           {"depth", std::clamp(entry.value("depth", 0), 0, 32)}});
        }
    if (toc.empty())
        for (const auto &chapter : chapters) toc.push_back({{"title", chapter["title"]}, {"href", chapter["href"]}, {"depth", 0}});
    book["chapters"] = chapters;
    book["toc"] = toc;
    // The file's own metadata replaces what the name gave, as calibre's smart_update does.
    if (auto author = plain(index.value("author", Json()), 512); !author.empty()) book["author"] = author;
    if (auto title = plain(index.value("embeddedTitle", Json()), 1024); !title.empty()) book["title"] = title;
    if (index.contains("cover") && index["cover"].is_string() && !index["cover"].get<std::string>().empty())
    {
        std::string extension;
        const auto image = decode_image_data_url(index["cover"].get<std::string>(), extension, 4 * 1024 * 1024);
        const auto name = "cover" + extension;
        write_atomic(dir / "content" / name, image);
        book["cover"] = name;
    }
    if (index.value("scanned", false))
        book["warnings"] = Json::array({"这份 PDF 没有文字层（可能是扫描件），可以阅读原页，但无法搜索、选词或让 AI 读取正文。"});
    // A position saved before the pages were known (never, normally) must stay in range.
    if (book["position"].is_object() && book["position"].value("chapter", 0) > static_cast<int>(pages))
        book["position"] = Json::object();
    book["pdfIndexed"] = true;
    store(id, book);
    return get(id);
}

Json Library::save_pdf_sheet(const std::string &id, const Json &sheet)
{
    auto book = get(id);
    if (book.value("format", std::string()) != "PDF") throw std::runtime_error("这本书不是 PDF");
    if (!sheet.is_object() || !sheet.contains("enabled") || !sheet["enabled"].is_boolean())
        throw std::runtime_error("无效页面尺寸设置");
    Json size = nullptr;
    if (sheet.contains("size") && !sheet["size"].is_null())
    {
        const auto &value = sheet["size"];
        const auto side = [&](const char *key) {
            if (!value.is_object() || !value.contains(key) || !value[key].is_number()) throw std::runtime_error("无效页面尺寸");
            const double points = value[key].get<double>();
            // From an inch and a half to 200 inches, PDF's own page size limits.
            if (!std::isfinite(points) || points < 36 || points > 14400) throw std::runtime_error("页面尺寸超出范围");
            return std::round(points * 100) / 100;
        };
        size = {{"width", side("width")}, {"height", side("height")}};
    }
    std::string color = "#ffffff";
    if (sheet.contains("color"))
    {
        if (!sheet["color"].is_string()) throw std::runtime_error("无效补齐颜色");
        color = sheet["color"].get<std::string>();
        if (color.size() != 7 || color[0] != '#' || color.find_first_not_of("0123456789abcdefABCDEF", 1) != color.npos)
            throw std::runtime_error("无效补齐颜色");
        std::transform(color.begin(), color.end(), color.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    }
    book["pdfSheet"] = {{"enabled", sheet["enabled"].get<bool>()}, {"size", size}, {"color", color}};
    store(id, book);
    return book;
}
} // namespace dr
