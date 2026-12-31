#include "AgentText.h"
#include <iiSDKCore/Core/Text/Utf8.h>
#include <unicode/normalizer2.h>
#include <unicode/utext.h>
#include <stdexcept>
#include <limits>

namespace agent_text {
namespace {
void check(UErrorCode error) {
    if(U_FAILURE(error)) throw std::runtime_error(u_errorName(error));
}
icu::UnicodeString unicode(std::string_view text) {
    if(!ii::core::valid_utf8(text) || text.size()>INT32_MAX)
        throw std::invalid_argument("Expected bounded UTF-8 text");
    return icu::UnicodeString::fromUTF8(icu::StringPiece(text.data(),static_cast<int32_t>(text.size())));
}
std::string bytes(const icu::UnicodeString& text) {
    std::string result;
    return text.toUTF8String(result);
}
} // namespace
std::string normalize(std::string_view input) {
    UErrorCode error=U_ZERO_ERROR;
    const auto* form=icu::Normalizer2::getNFKCInstance(error);
    check(error);
    auto value=form->normalize(unicode(input),error);
    check(error);
    return bytes(value.foldCase());
}
std::string fold(std::string_view input) {return bytes(unicode(input).foldCase());}
UScriptCode script(char32_t cp) {
    UErrorCode error=U_ZERO_ERROR;
    const auto result=uscript_getScript(static_cast<UChar32>(cp),&error);
    check(error);
    return result;
}
std::string& substitute(std::string& input,std::string_view before,std::string_view after) {
    if(before.empty())return input;
    std::size_t pos=0;
    while((pos=input.find(before,pos))!=input.npos) {
        input.replace(pos,before.size(),after);
        pos+=after.size();
    }
    return input;
}
std::string literal(std::string_view text) {
    std::string result;
    for (auto c:text) {
        if(std::string_view(R"(\.^$*+?()[]{}|)").contains(c)) result+='\\';
        result+=c;
    }
    return result;
}
std::string anchor(std::string_view body) {return "\\A(?:"+std::string(body)+")\\z";}
std::string wildcard(std::string_view pattern,bool acrossDirectories) {
    std::string result;
    for(std::size_t i=0;i<pattern.size();++i) {
        switch(pattern[i]) {
            case '*': result+=acrossDirectories?".*":"[^/]*"; break;
            case '?': result+=acrossDirectories?".":"[^/]"; break;
            case '[': {
                auto end=pattern.find(']',i+1);
                if(end==pattern.npos) {result+="\\["; break;}
                auto chars=pattern.substr(i+1,end-i-1);
                result+="[";
                if(chars.starts_with('!')){result+='^'; chars.remove_prefix(1);}
                for(auto c:chars){if(c=='['||c=='\\'||c=='&'||c=='^')result+='\\'; result+=c;}
                result+=']'; i=end; break;
            }
            default: result+=literal(pattern.substr(i,1)); break;
        }
    }
    return acrossDirectories ? anchor(result) : result;
}
Pattern::Pattern(std::string_view rule,std::uint32_t flags) {
    const auto source=unicode(rule.empty()?std::string_view("(?:)"):rule);
    UErrorCode error=U_ZERO_ERROR;
    auto compiled=uregex_open(source.getBuffer(),source.length(),flags,nullptr,&error);
    if(compiled) expression_=std::shared_ptr<URegularExpression>(compiled,uregex_close);
    if(U_FAILURE(error))expression_.reset();
}
struct Cursor::Impl {
    std::string value;
    std::unique_ptr<URegularExpression,decltype(&uregex_close)> matcher{nullptr,&uregex_close};
    bool found=false;
};
Cursor::Cursor(const URegularExpression* pattern,std::string_view value,std::ptrdiff_t from)
    :impl_(std::make_unique<Impl>()) {
    if(!pattern || from<0 || static_cast<std::size_t>(from)>value.size())return;
    if(value.size()>INT32_MAX || !ii::core::valid_utf8(value))
        throw std::invalid_argument("Expected bounded UTF-8 subject");
    impl_->value=value;
    UErrorCode error=U_ZERO_ERROR;
    auto& matcher=impl_->matcher;
    matcher.reset(uregex_clone(pattern,&error));
    check(error);
    UText subject=UTEXT_INITIALIZER;
    utext_openUTF8(&subject,impl_->value.data(),impl_->value.size(),&error);
    uregex_setUText(matcher.get(),&subject,&error);
    utext_close(&subject);
    uregex_setTimeLimit(matcher.get(),2000,&error);
    uregex_setStackLimit(matcher.get(),8*1024*1024,&error);
    impl_->found=uregex_find64(matcher.get(),from,&error);
    check(error);
}
Cursor::~Cursor()=default;
bool Cursor::hasNext() const {return impl_->found;}
Capture Cursor::next() {
    Capture capture;
    if(!impl_->found)return capture;
    UErrorCode error=U_ZERO_ERROR;
    auto matcher=impl_->matcher.get();
    const auto count=uregex_groupCount(matcher,&error);
    for(int i=0;i<=count;++i) {
        auto begin=uregex_start64(matcher,i,&error);
        auto end=uregex_end64(matcher,i,&error);
        check(error);
        capture.spans_.push_back({static_cast<std::ptrdiff_t>(begin),static_cast<std::ptrdiff_t>(end),
            begin<0 ? std::string{} : impl_->value.substr(begin,end-begin)});
    }
    impl_->found=uregex_findNext(matcher,&error);
    check(error);
    return capture;
}
Capture Pattern::search(std::string_view value,std::ptrdiff_t from) const {return scan(value,from).next();}
std::vector<std::string> Pattern::tokens(std::string_view value) const {
    std::vector<std::string> result;
    std::ptrdiff_t pos=0;
    for(auto it=scan(value);it.hasNext();) {
        auto part=it.next();
        if(part.start()>pos)result.emplace_back(value.substr(pos,part.start()-pos));
        pos=part.end();
    }
    if(static_cast<std::size_t>(pos)<value.size())result.emplace_back(value.substr(pos));
    return result;
}
std::string Pattern::replace(std::string_view value,std::string_view replacement) const {
    std::string result;
    std::ptrdiff_t pos=0;
    for(auto it=scan(value);it.hasNext();) {
        auto part=it.next();
        result+=value.substr(pos,part.start()-pos);
        for(std::size_t j=0;j<replacement.size();++j) {
            if(replacement[j]=='\\' && j+1<replacement.size() && replacement[j+1]>='0' && replacement[j+1]<='9')
                result+=part.group(replacement[++j]-'0');
            else result+=replacement[j];
        }
        pos=part.end();
    }
    result+=value.substr(pos);
    return result;
}
} // namespace agent_text
