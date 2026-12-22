#include "emote_subtitle_util.h"

#include <cstring>

namespace emote {

std::string SanitizeSubtitleForDisplay(const char* raw)
{
    if (raw == nullptr || raw[0] == '\0') {
        return {};
    }

    std::string out;
    const size_t n = strlen(raw);
    out.reserve(n);

    auto push_space = [&]() {
        if (!out.empty() && out.back() != ' ') {
            out.push_back(' ');
        }
    };

    for (size_t i = 0; i < n;) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
            push_space();
            ++i;
            continue;
        }
        // UTF-8 U+3000 全角空格
        if (i + 2 < n && c == 0xE3 && static_cast<unsigned char>(raw[i + 1]) == 0x80 &&
            static_cast<unsigned char>(raw[i + 2]) == 0x80) {
            push_space();
            i += 3;
            continue;
        }
        // 常见 Markdown 符号（服务端已清理，此处兜底）
        if (c == '*' || c == '#' || c == '`' || c == '~') {
            ++i;
            continue;
        }
        if (c < 0x80) {
            out.push_back(static_cast<char>(c));
            ++i;
            continue;
        }
        if ((c & 0xE0) == 0xC0 && i + 1 < n) {
            out.push_back(raw[i++]);
            out.push_back(raw[i++]);
            continue;
        }
        if ((c & 0xF0) == 0xE0 && i + 2 < n) {
            out.push_back(raw[i++]);
            out.push_back(raw[i++]);
            out.push_back(raw[i++]);
            continue;
        }
        if ((c & 0xF8) == 0xF0 && i + 3 < n) {
            out.push_back(raw[i++]);
            out.push_back(raw[i++]);
            out.push_back(raw[i++]);
            out.push_back(raw[i++]);
            continue;
        }
        ++i;
    }

    while (!out.empty() && out.front() == ' ') {
        out.erase(out.begin());
    }
    while (!out.empty() && out.back() == ' ') {
        out.pop_back();
    }
    // 合并重复中文逗号 U+FF0C（，，）
    std::string collapsed;
    collapsed.reserve(out.size());
    for (size_t i = 0; i < out.size();) {
        if (i + 2 < out.size() && static_cast<unsigned char>(out[i]) == 0xEF &&
            static_cast<unsigned char>(out[i + 1]) == 0xBC && static_cast<unsigned char>(out[i + 2]) == 0x8C) {
            collapsed.push_back(out[i]);
            collapsed.push_back(out[i + 1]);
            collapsed.push_back(out[i + 2]);
            i += 3;
            while (i + 2 < out.size() && static_cast<unsigned char>(out[i]) == 0xEF &&
                   static_cast<unsigned char>(out[i + 1]) == 0xBC && static_cast<unsigned char>(out[i + 2]) == 0x8C) {
                i += 3;
            }
            continue;
        }
        collapsed.push_back(out[i++]);
    }
    return collapsed;
}

} // namespace emote
