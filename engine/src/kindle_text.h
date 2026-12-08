#pragma once
// Text helpers shared by the Kindle reader (mobi.cpp) and the tag-soup parser (html_soup.cpp).
#include <cstdint>
#include <string>
#include <string_view>
namespace dr::kindle
{
enum class Errors
{
    replace, // invalid sequences become U+FFFD, like Python's 'replace'
    ignore,  // invalid sequences are dropped, like Python's 'ignore'
    strict   // invalid sequences throw std::range_error, like Python's 'strict'
};
void append_utf8(std::string &out, uint32_t cp);
// Decodes `raw` from the book's codec ("utf-8" or "cp1252") into UTF-8.
std::string decode(std::string_view raw, bool utf8, Errors errors);
// Ported from calibre src/calibre/utils/cleantext.py allowed / clean_xml_chars: drops every code
// point that is not allowed in XML 1.0 (using calibre's exact bounds). Input must be valid UTF-8.
std::string clean_xml_chars(std::string_view text);
// Ported from calibre src/calibre/utils/cleantext.py clean_ascii_chars: drops C0 controls except
// tab, LF and CR, and DEL.
std::string clean_ascii_chars(std::string_view text);
// Decodes character references (&#NN; &#xNN;, the XML five and HTML5 named entities) to UTF-8
// text, like calibre's replace_entities. Unknown references stay literal.
std::string decode_references(std::string_view text);
std::string lower(std::string_view text);
std::string strip(std::string_view text);
} // namespace dr::kindle
