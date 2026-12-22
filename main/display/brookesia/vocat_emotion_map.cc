#include "vocat_emotion_map.h"

#include <cstring>

namespace vocat {

const char* MapEmotionToEafFile(const char* emotion)
{
    if (emotion == nullptr || emotion[0] == '\0') {
        return "neutral.eaf";
    }

    struct Entry {
        const char* name;
        const char* file;
    };

    static constexpr Entry kMap[] = {
        {"happy", "Happy.eaf"}, {"laughing", "Happy.eaf"}, {"funny", "Happy.eaf"},
        {"loving", "Happy.eaf"}, {"embarrassed", "Happy.eaf"}, {"confident", "Happy.eaf"},
        {"delicious", "Happy.eaf"}, {"silly", "Happy.eaf"}, {"surprised", "Happy.eaf"},
        {"relaxed", "Happy.eaf"}, {"cool", "Happy.eaf"}, {"kissy", "Happy.eaf"},
        {"sad", "Sad.eaf"}, {"crying", "cry.eaf"}, {"sleepy", "sleep.eaf"},
        {"angry", "angry.eaf"}, {"shocked", "shocked.eaf"}, {"scared", "shocked.eaf"},
        {"thinking", "confused.eaf"}, {"confused", "confused.eaf"},
        // Preserve the original 360_360/emote.json mappings.
        {"winking", "neutral.eaf"}, {"neutral", "winking.eaf"}, {"idle", "neutral.eaf"},
        {"boot", "boot.eaf"}, {"loading", "neutral.eaf"}, {"microchip_ai", "neutral.eaf"},
        {"triangle_exclamation", "Sad.eaf"}, {"circle_xmark", "Sad.eaf"}, {"cloud_slash", "Sad.eaf"},
    };

    for (const auto& entry : kMap) {
        if (std::strcmp(emotion, entry.name) == 0) {
            return entry.file;
        }
    }

    return "neutral.eaf";
}

}  // namespace vocat
