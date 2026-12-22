#pragma once

#include <string>

namespace emote {

/** 折叠空白/换行并去掉简单 Markdown 残留，供 OpenClaw 等设备字幕显示。 */
std::string SanitizeSubtitleForDisplay(const char* raw);

} // namespace emote
