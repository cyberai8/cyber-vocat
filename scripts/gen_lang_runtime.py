#!/usr/bin/env python3
"""Generate runtime multi-locale lang_config.h and lang_config_data.cc."""

import argparse
import json
import os
import re

RUNTIME_LOCALES = ["zh-CN", "en-US", "ru-RU"]

# Per-locale voice prompts embedded in the app (errors not included).
SOUND_WHITELIST = [
    "activation",
    "welcome",
    "wificonfig",
    "upgrade",
    "scan_bind_cyberpet",
    "net_ok_bind_cyberpet",
]

DIGIT_SOUNDS = ["0", "1", "2", "3", "4", "5", "6", "7", "8", "9"]

LOCALE_EMBEDDED_SOUNDS = SOUND_WHITELIST + DIGIT_SOUNDS

COMMON_SOUNDS = [
    "clock",
    "exclamation",
    "low_battery",
    "popup",
    "success",
    "vibration",
]

HEADER_TEMPLATE = """// Auto-generated runtime language config (zh-CN / en-US / ru-RU)
#pragma once

#include <cstddef>
#include <string_view>

namespace Lang {{
    constexpr const char* DEFAULT_CODE = "{default_code}";

    enum LocaleIndex : int {{
        LOCALE_ZH_CN = 0,
        LOCALE_EN_US = 1,
        LOCALE_RU_RU = 2,
        LOCALE_COUNT = 3,
    }};

    LocaleIndex LocaleIndexFromCode(const char* code);
    const char* CodeFromLocaleIndex(LocaleIndex index);

    extern const char* CODE;

    void ApplyLocale(const char* code);

    void InitFromStorage();
    bool SetLocaleAndRestart(const char* code);
    bool CycleLocaleAndRestart();
    const char* GetCode();

    namespace Strings {{
        enum Key : int {{
{key_enum}
            KEY_COUNT
        }};

{extern_ptrs}
    }}

    namespace Sounds {{
{sound_declarations}
    }}
}}
"""

IMPL_TEMPLATE = """// Auto-generated runtime language data
#include "assets/lang_config.h"

#include <cstring>

namespace Lang {{
namespace {{

constexpr LocaleIndex kDefaultIndex = LOCALE_{default_index};

LocaleIndex g_active_index = kDefaultIndex;

{string_tables}

{sound_tables}

const char* kCodes[LOCALE_COUNT] = {{
    "zh-CN",
    "en-US",
    "ru-RU",
}};

const char* const* kStringTables[LOCALE_COUNT] = {{
{table_ptrs}
}};

}}  // namespace

LocaleIndex LocaleIndexFromCode(const char* code) {{
    if (code == nullptr) {{
        return kDefaultIndex;
    }}
    for (int i = 0; i < LOCALE_COUNT; ++i) {{
        if (std::strcmp(code, kCodes[i]) == 0) {{
            return static_cast<LocaleIndex>(i);
        }}
    }}
    return kDefaultIndex;
}}

const char* CodeFromLocaleIndex(LocaleIndex index) {{
    if (index < 0 || index >= LOCALE_COUNT) {{
        index = kDefaultIndex;
    }}
    return kCodes[index];
}}

static void ApplyLocaleIndex(LocaleIndex index) {{
    if (index < 0 || index >= LOCALE_COUNT) {{
        index = kDefaultIndex;
    }}
    g_active_index = index;
    const char* const* table = kStringTables[g_active_index];
{bind_ptrs}
{bind_sounds}
}}

void ApplyLocale(const char* code) {{
    ApplyLocaleIndex(LocaleIndexFromCode(code));
}}

const char* GetCode() {{
    return CodeFromLocaleIndex(g_active_index);
}}

const char* CODE = kCodes[kDefaultIndex];

namespace Strings {{
{ptr_defs}
}}

namespace Sounds {{
{sound_impl}
}}

}}  // namespace Lang
"""


def load_merged_strings(assets_dir, lang_code):
    base_path = os.path.join(assets_dir, "locales", "en-US", "language.json")
    lang_path = os.path.join(assets_dir, "locales", lang_code, "language.json")
    with open(base_path, encoding="utf-8") as f:
        base = json.load(f).get("strings", {})
    with open(lang_path, encoding="utf-8") as f:
        user = json.load(f).get("strings", {})
    merged = base.copy()
    merged.update(user)
    return merged


def collect_all_keys(assets_dir, locales):
    keys = set()
    for loc in locales:
        keys.update(load_merged_strings(assets_dir, loc).keys())
    return sorted(keys)


def slug_locale(code):
    return code.replace("-", "_").lower()


def embed_basename(locale_code, sound_name):
    return f"loc_{slug_locale(locale_code)}_{sound_name}"


def escape_c(s):
    return (
        s.replace('\\', '\\\\')
        .replace('"', '\\"')
        .replace('\n', '\\n')
        .replace('\r', '\\r')
        .replace('\t', '\\t')
    )


def generate(default_code, assets_dir, header_path, impl_path, locales):
    keys = collect_all_keys(assets_dir, locales)
    default_index = slug_locale(default_code).upper()

    key_enum_lines = []
    for i, key in enumerate(keys):
        key_enum_lines.append(f"            KEY_{key} = {i},")

    extern_ptrs = []
    for key in keys:
        extern_ptrs.append(f"        extern const char* {key};")

    sound_decl_lines = []
    for sound in LOCALE_EMBEDDED_SOUNDS:
        const = sound.upper()
        sound_decl_lines.append(
            f"        std::string_view OGG_{const}();"
        )
    for sound in COMMON_SOUNDS:
        const = sound.upper()
        sound_decl_lines.append(
            f"        std::string_view OGG_{const}();"
        )
    # Stubs for sounds we no longer embed (call sites keep compiling).
    stub_sounds = [
        "ERR_PIN", "ERR_REG",
    ]
    for stub in stub_sounds:
        sound_decl_lines.append(
            f"        inline std::string_view OGG_{stub}() {{ return std::string_view{{}}; }}"
        )
    sound_decl_lines.append("""
        inline std::string_view OGG_BOOT() {
            extern const char boot_ogg_start[] asm("_binary_boot_ogg_start");
            extern const char boot_ogg_end[] asm("_binary_boot_ogg_end");
            const char* start = boot_ogg_start;
            const char* end = boot_ogg_end;
            if (end == nullptr || start == nullptr || end <= start) {
                return std::string_view{};
            }
            return std::string_view{start, static_cast<size_t>(end - start)};
        }""")

    header = HEADER_TEMPLATE.format(
        default_code=default_code,
        key_enum="\n".join(key_enum_lines),
        extern_ptrs="\n".join(extern_ptrs),
        sound_declarations="\n".join(sound_decl_lines),
    )

    string_table_blocks = []
    table_ptr_lines = []
    for loc in locales:
        merged = load_merged_strings(assets_dir, loc)
        lines = []
        for key in keys:
            val = escape_c(merged.get(key, ""))
            lines.append(f'    "{val}",')
        var = f"kStrings_{slug_locale(loc)}"
        string_table_blocks.append(
            f"alignas(4) const char* {var}[] = {{\n" + "\n".join(lines) + "\n};"
        )
        table_ptr_lines.append(f"    {var},")

    sound_extern_lines = []
    for loc in locales:
        for sound in LOCALE_EMBEDDED_SOUNDS:
            base = embed_basename(loc, sound)
            sound_extern_lines.append(
                f'extern const char _binary_{base}_ogg_start[] asm("_binary_{base}_ogg_start");'
            )
            sound_extern_lines.append(
                f'extern const char _binary_{base}_ogg_end[] asm("_binary_{base}_ogg_end");'
            )
    for sound in COMMON_SOUNDS:
        base = sound
        sound_extern_lines.append(
            f'extern const char _binary_{base}_ogg_start[] asm("_binary_{base}_ogg_start");'
        )
        sound_extern_lines.append(
            f'extern const char _binary_{base}_ogg_end[] asm("_binary_{base}_ogg_end");'
        )

    sound_table_blocks = [
        "struct SoundBlob { const char* start; const char* end; };",
        "\n".join(sound_extern_lines),
    ]
    sound_table_ptr_lines = []
    for loc in locales:
        rows = []
        for sound in LOCALE_EMBEDDED_SOUNDS:
            base = embed_basename(loc, sound)
            rows.append(
                f'    {{ _binary_{base}_ogg_start, _binary_{base}_ogg_end }},'
            )
        var = f"kSounds_{slug_locale(loc)}"
        sound_table_blocks.append(f"const SoundBlob {var}[] = {{\n" + "\n".join(rows) + "\n};")
        sound_table_ptr_lines.append(f"    {var},")
    sound_table_blocks.append(
        "const SoundBlob* kSoundTables[LOCALE_COUNT] = {\n"
        + "\n".join(sound_table_ptr_lines)
        + "\n};"
    )

    bind_ptr_lines = []
    for key in keys:
        bind_ptr_lines.append(
            f"    Strings::{key} = table[Strings::KEY_{key}];"
        )

    ptr_def_lines = []
    for key in keys:
        ptr_def_lines.append(f"const char* {key} = nullptr;")

    sound_impl_lines = []
    for sound in LOCALE_EMBEDDED_SOUNDS:
        const = sound.upper()
        idx = LOCALE_EMBEDDED_SOUNDS.index(sound)
        sound_impl_lines.append(
            f"""std::string_view OGG_{const}() {{
    const SoundBlob* table = kSoundTables[g_active_index];
    if (table == nullptr) {{
        return std::string_view{{}};
    }}
    const SoundBlob& b = table[{idx}];
    if (b.start == nullptr || b.end == nullptr || b.end <= b.start) {{
        return std::string_view{{}};
    }}
    return std::string_view{{b.start, static_cast<size_t>(b.end - b.start)}};
}}"""
        )
    for sound in COMMON_SOUNDS:
        const = sound.upper()
        base = sound
        sound_impl_lines.append(
            f"""std::string_view OGG_{const}() {{
    const char* start = _binary_{base}_ogg_start;
    const char* end = _binary_{base}_ogg_end;
    if (start == nullptr || end == nullptr || end <= start) {{
        return std::string_view{{}};
    }}
    return std::string_view{{start, static_cast<size_t>(end - start)}};
}}"""
        )

    bind_ptr_lines.append("    CODE = kCodes[g_active_index];")
    bind_ptr_block = "\n".join(bind_ptr_lines)

    impl = IMPL_TEMPLATE.format(
        default_index=default_index,
        string_tables="\n\n".join(string_table_blocks),
        sound_tables="\n\n".join(sound_table_blocks),
        table_ptrs="\n".join(table_ptr_lines),
        bind_ptrs=bind_ptr_block,
        bind_sounds="    (void)0;",
        ptr_defs="\n".join(ptr_def_lines),
        sound_impl="\n\n".join(sound_impl_lines),
    )

    os.makedirs(os.path.dirname(header_path), exist_ok=True)
    with open(header_path, "w", encoding="utf-8") as f:
        f.write(header)
    with open(impl_path, "w", encoding="utf-8") as f:
        f.write(impl)
    print(f"Generated {header_path} and {impl_path} ({len(keys)} keys, {len(locales)} locales)")


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--default-language", required=True)
    parser.add_argument("--assets-dir", required=True)
    parser.add_argument("--header", required=True)
    parser.add_argument("--impl", required=True)
    args = parser.parse_args()
    generate(args.default_language, args.assets_dir, args.header, args.impl, RUNTIME_LOCALES)


if __name__ == "__main__":
    main()
