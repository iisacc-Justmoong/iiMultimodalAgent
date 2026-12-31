#pragma once
#include <iiSDKCore/Core/Text/Encoding.h>
#include <iiSDKCore/Core/Text/Text.h>
#include <iiJson/Document.h>
#include <unicode/utf8.h>
#include <stdexcept>

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>
#include <unicode/uscript.h>
#include <unicode/uregex.h>

namespace agent_text {
/// ICU handles the Unicode properties used by agent discovery, literal tool
/// selection and document retrieval. Offsets below always address UTF-8 bytes.
inline constexpr auto ignore_case=UREGEX_CASE_INSENSITIVE;
inline constexpr auto dot_all=UREGEX_DOTALL;
std::string normalize(std::string_view input);
std::string fold(std::string_view input);
UScriptCode script(char32_t codepoint);
std::string literal(std::string_view text);
std::string anchor(std::string_view body);
std::string wildcard(std::string_view pattern,bool acrossDirectories);
std::string& substitute(std::string& text,std::string_view before,std::string_view after);
inline std::string& substitute(std::string& text,char before,char after) {
    std::ranges::replace(text,before,after);
    return text;
}
inline std::string& substitute(std::string& text,char before,std::string_view after) {
    return substitute(text,std::string_view(&before,1),after);
}
inline std::string substitute(std::string&& text,std::string_view before,std::string_view after) {
    substitute(text,before,after);
    return std::move(text);
}
/// Stable de-duplication retains the first occurrence and caller order.
template<class T> void unique(std::vector<T>& items) {
    auto end=items.begin();
    for(auto it=items.begin();it!=items.end();++it) {
        if(std::find(items.begin(),end,*it)!=end) continue;
        if(it!=end)*end=std::move(*it);
        ++end;
    }
    items.erase(end,items.end());
}
/// A captured occurrence owns its text independently of the search cursor.
class Capture final {
    struct Span {std::ptrdiff_t begin=-1,end=-1;std::string text;};
    std::vector<Span> spans_;
    friend class Cursor;
public:
    bool matched() const {return !spans_.empty();}
    std::ptrdiff_t start(std::size_t i=0) const {return i<spans_.size()?spans_[i].begin:-1;}
    std::ptrdiff_t end(std::size_t i=0) const {return i<spans_.size()?spans_[i].end:-1;}
    std::ptrdiff_t length(std::size_t i=0) const {return end(i)-start(i);}
    std::string group(std::size_t i=0) const {return i<spans_.size()?spans_[i].text:std::string{};}
};
/// Each cursor owns one independently bounded matcher and its subject.
class Cursor final {
    struct Impl;
    std::unique_ptr<Impl> impl_;
public:
    Cursor(const URegularExpression*,std::string_view,std::ptrdiff_t);
    ~Cursor();
    bool hasNext() const;
    Capture next();
};
/// Immutable compiled rule. Concurrent calls clone their own search state.
class Pattern final {
    std::shared_ptr<URegularExpression> expression_;
public:
    explicit Pattern(std::string_view rule="",std::uint32_t flags=0);
    bool isValid() const noexcept {return bool(expression_);}
    Cursor scan(std::string_view value,std::ptrdiff_t from=0) const {return Cursor(expression_.get(),value,from);}
    Capture search(std::string_view value,std::ptrdiff_t from=0) const;
    std::vector<std::string> tokens(std::string_view value) const;
    std::string replace(std::string_view value,std::string_view replacement) const;
};

/// Parse an entire decimal field without locale changes or partial prefixes.
template<std::integral T> T decimal(std::string_view input,bool* accepted=nullptr) {
    const auto number=ii::core::parse_integer<T>(input);
    if(accepted)*accepted=number.has_value();
    return number.value_or(0);
}
inline std::string segment(std::string_view input,char delimiter,std::size_t index) {
    const auto parts=ii::core::split_fields(input,delimiter);
    return index<parts.size()?std::move(parts[index]):std::string{};
}
inline bool space(unsigned char c) noexcept {return std::string_view(" \t\v\f\r\n").contains(char(c));}
/// Return at most limit bytes without leaving a partial UTF-8 codepoint.
inline std::string prefix(std::string_view text,std::size_t limit) {
    if(limit>=text.size())return std::string(text);
    while(limit && (static_cast<unsigned char>(text[limit])&0xc0)==0x80)--limit;
    return std::string(text.substr(0,limit));
}
/// Convert Unicode scalars from the HTML and search parsers; reject invalid
/// scalars instead of silently encoding surrogates as UTF-8.
inline std::string utf8(const char32_t* data,std::size_t count) {
    std::string result;
    for(std::size_t i=0;i<count;++i){
        auto point=data[i];
        if(point>0x10ffff || (point>=0xd800 && point<=0xdfff))throw std::invalid_argument("Invalid Unicode codepoint");
        ii::core::text_detail::utf8(result,point);
    }
    return result;
}
inline std::u32string points(std::string_view text) {
    std::u32string result;
    if(!ii::core::valid_utf8(text) || text.size()>INT32_MAX)throw std::invalid_argument("Invalid UTF-8");
    for(int32_t i=0;i<static_cast<int32_t>(text.size());) {
        UChar32 point;
        U8_NEXT_UNSAFE(text.data(),i,point);
        result.push_back(static_cast<char32_t>(point));
    }
    return result;
}
/// Maps hold local, mutable state. A missing key produces a detached fallback.
template<class Map, class Key> auto lookup(const Map& values,const Key& key,typename Map::mapped_type fallback={}) {
    const auto found=values.find(key);
    return found==values.end()?std::move(fallback):found->second;
}
template<class Map,class K> requires requires { typename Map::mapped_type; } auto extract(Map& values,const K& key) {
    auto node=values.extract(key);
    return node.empty()?typename Map::mapped_type{}:std::move(node.mapped());
}
inline ii::json::Item extract(ii::json::Object& fields,std::string_view key) {
    auto value=fields.field(key);
    fields.erase(key);
    return value;
}
template<class Map> auto keys(const Map& map) {
    std::vector<typename Map::key_type> result;
    for(const auto& [key,value]:map)result.push_back(key);
    return result;
}
template<class Map> auto values(const Map& map) {
    std::vector<typename Map::mapped_type> result;
    for(const auto& [key,value]:map)result.push_back(value);
    return result;
}
template<class T> std::ptrdiff_t position(const std::vector<T>& fields,const T& value) {
    const auto it=std::ranges::find(fields,value);
    return it==fields.end()?-1:std::distance(fields.begin(),it);
}
} // namespace agent_text
