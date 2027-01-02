#include "core/path.hpp"

#include <algorithm>
#include <format>
#include <regex>

#include <icu.h>  // ICU shipped with Windows 10 1903 and later

#include "core/types.hpp"

namespace tgdisk {
namespace {

void check(UErrorCode status) {
    if (U_FAILURE(status)) throw Error(std::format("invalid name: {}", u_errorName(status)));
}

std::u16string to_utf16(std::string_view text) {
    std::u16string out(text.size(), u'\0');
    std::int32_t length = 0;
    UErrorCode status = U_ZERO_ERROR;
    u_strFromUTF8(out.data(), static_cast<std::int32_t>(out.size()), &length, text.data(),
                  static_cast<std::int32_t>(text.size()), &status);
    check(status);
    out.resize(length);
    return out;
}

std::string to_utf8(std::u16string_view text) {
    std::string out(text.size() * 3, '\0');
    std::int32_t length = 0;
    UErrorCode status = U_ZERO_ERROR;
    u_strToUTF8(out.data(), static_cast<std::int32_t>(out.size()), &length, text.data(),
                static_cast<std::int32_t>(text.size()), &status);
    check(status);
    out.resize(length);
    return out;
}

std::u16string nfc(std::u16string_view text) {
    UErrorCode status = U_ZERO_ERROR;
    const auto* form = unorm2_getNFCInstance(&status);
    std::u16string out(text.size() * 3, u'\0');  // largest growth of NFC in UTF-16
    const auto length = unorm2_normalize(form, text.data(), static_cast<std::int32_t>(text.size()), out.data(),
                                         static_cast<std::int32_t>(out.size()), &status);
    check(status);
    out.resize(length);
    return out;
}

void check_name(std::string_view name) {
    // Device names, reserved even when followed by an extension.
    static const std::regex device(R"((con|prn|aux|nul|(com|lpt)([1-9]|¹|²|³)) *(\..*)?)", std::regex::icase);
    const auto text = to_utf16(name);
    const auto forbidden = [](char16_t c) {
        return c < 0x20 || std::u16string_view(u"<>:\"/\\|?*").find(c) != std::u16string_view::npos;
    };
    if (text.size() > longest_name || text.back() == u'.' || text.back() == u' ' || std::ranges::any_of(text, forbidden) ||
        std::regex_match(name.begin(), name.end(), device))
        throw Error(std::format("\"{}\": name refused, Windows could not open it", name));
}

}  // namespace

TgPath TgPath::parse(std::string_view text) {
    TgPath path;
    while (!text.empty()) {
        const auto end = std::min(text.find('/'), text.size());
        if (end > 0) {
            check_name(text.substr(0, end));
            path.names.emplace_back(text.substr(0, end));
        }
        text.remove_prefix(std::min(end + 1, text.size()));
    }
    return path;
}

std::string TgPath::str() const {
    std::string out;
    for (const auto& name : names) out += '/' + name;
    return out.empty() ? "/" : out;
}

std::string shorten(std::string_view name, std::size_t units) {
    auto text = to_utf16(name);
    if (text.size() > units) text.resize(units > 0 && U16_IS_LEAD(text[units - 1]) ? units - 1 : units);
    return to_utf8(text);
}

std::string name_key(std::string_view name) {
    const auto text = nfc(to_utf16(name));
    std::u16string key;
    for (std::int32_t i = 0; i < static_cast<std::int32_t>(text.size());) {
        UChar32 c = 0;
        U16_NEXT(text.data(), i, static_cast<std::int32_t>(text.size()), c);
        // Folded character by character, like NTFS: "ß" and "ss" remain two different names.
        c = u_foldCase(c, U_FOLD_CASE_DEFAULT);
        if (c > 0xFFFF) {
            key += U16_LEAD(c);
            key += U16_TRAIL(c);
        } else {
            key += static_cast<char16_t>(c);
        }
    }
    return to_utf8(nfc(key));
}

}  // namespace tgdisk
