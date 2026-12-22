#include "TF_menthod.h"
#include "application.h"
#include "display/vocat_ui_display.h"
#include <array>
#include <fstream>
#include <algorithm>
#include <cctype>
#include <mutex>
#include <memory>
#include <new>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/idf_additions.h>
#include <esp_heap_caps.h>
static const char *TAG = "TF_METHOD";

namespace {
std::vector<Mp3FileInfo> s_mp3_cache;
bool s_mp3_cache_ready = false;
std::mutex s_mp3_cache_mutex;

static std::string StripMp3Ext(const std::string& name) {
    auto dot = name.find_last_of('.');
    if (dot == std::string::npos) return name;
    std::string ext = name.substr(dot + 1);
    std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return std::tolower(c); });
    if (ext == "mp3") {
        return name.substr(0, dot);
    }
    return name;
}

static bool ScanMp3FilesInDir(const char* dir_path, std::vector<Mp3FileInfo>& out_files, int depth)
{
    if (dir_path == nullptr || depth < 0) {
        return true;
    }
    DIR* dir = opendir(dir_path);
    if (dir == nullptr) {
        ESP_LOGW(TAG, "Failed to open directory: %s", dir_path);
        return false;
    }

    struct dirent* entry = nullptr;
    while ((entry = readdir(dir)) != nullptr) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) {
            continue;
        }

        char full_path[512];
        snprintf(full_path, sizeof(full_path), "%s/%s", dir_path, entry->d_name);

        struct stat st;
        if (stat(full_path, &st) != 0) {
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            // 递归扫描子目录（防止目录层级太深）
            if (depth > 0) {
                ScanMp3FilesInDir(full_path, out_files, depth - 1);
            }
            continue;
        }

        if (!S_ISREG(st.st_mode)) {
            continue;
        }

        // 仅收集 .mp3
        const char* ext = strrchr(entry->d_name, '.');
        if (ext == nullptr || strcasecmp(ext, ".mp3") != 0) {
            continue;
        }

        Mp3FileInfo file_info;
        const std::string original_filename = entry->d_name;
        size_t dot_pos = original_filename.rfind('.');
        file_info.filename = (dot_pos != std::string::npos) ? original_filename.substr(0, dot_pos) : original_filename;
        file_info.longname = full_path;
        file_info.filesize = st.st_size;
        out_files.push_back(std::move(file_info));
    }

    closedir(dir);
    return true;
}

static bool ScanMp3Files(std::vector<Mp3FileInfo>& out_files)
{
    out_files.clear();
    // 默认扫描 /sdcard/music；如果目录不存在或为空，你也可以把 MUSIC_DIR 改回 "/sdcard"
    // 这里允许递归扫描子目录（深度 4），例如 /sdcard/music/专辑A/*.mp3
    const bool ok = ScanMp3FilesInDir(MUSIC_DIR, out_files, 4);
    if (!ok) {
        return false;
    }
    if (out_files.empty()) {
        ESP_LOGW(TAG, "No MP3 files found under %s", MUSIC_DIR);
    }
    return true;
}

// 给定 MP3 完整路径，尝试在同目录下找同名 .lrc（不区分大小写）。
// 找到返回完整路径；找不到返回空字符串。
static std::string FindMatchingLrcPath(const std::string& mp3_full_path)
{
    if (mp3_full_path.empty()) {
        return {};
    }
    const auto dot = mp3_full_path.find_last_of('.');
    if (dot == std::string::npos) {
        return {};
    }
    const std::string base = mp3_full_path.substr(0, dot);
    static const std::array<const char*, 4> kCandidates = {".lrc", ".LRC", ".Lrc", ".lRc"};
    for (const char* ext : kCandidates) {
        std::string candidate = base + ext;
        struct stat st;
        if (stat(candidate.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
            return candidate;
        }
    }
    return {};
}
} // namespace

void SyncMusicUiForCurrentTrack()
{
    auto& board = Board::GetInstance();
    auto* music_player = board.GetMusic();
    auto* emote_display = vocat::GetVocatUiDisplay(board.GetDisplay());
    if (music_player == nullptr || emote_display == nullptr) {
        return;
    }
    const std::string song_name = music_player->Get_song_name();
    int duration_seconds = music_player->GetTotalDuration() / 1000;
    // 本地 SD 播放：总时长优先从 .lrc 的 [length:..] 读取；Music 侧可能为 0。
    // 这里用 0 表示“没有新的准确时长，不覆盖 UI 侧已有值”。
    if (duration_seconds <= 0) {
        duration_seconds = 0;
    }
    const bool is_playing = music_player->MusicPlaying();
    emote_display->SyncMusicPlayback(song_name, duration_seconds, is_playing);
    emote_display->ShowMusicPage(true);
}

namespace {
std::mutex s_music_play_task_mutex;
std::string s_pending_music_play_name;
bool s_music_play_task_running = false;

void TfMusicPlayTask(void* arg)
{
    (void)arg;
    while (true) {
        std::string track;
        {
            std::lock_guard<std::mutex> lock(s_music_play_task_mutex);
            track = std::move(s_pending_music_play_name);
            s_pending_music_play_name.clear();
        }

        if (!track.empty()) {
            TF_Music_play(track);
        }

        {
            std::lock_guard<std::mutex> lock(s_music_play_task_mutex);
            if (s_pending_music_play_name.empty()) {
                s_music_play_task_running = false;
                break;
            }
        }
    }
    vTaskDelete(nullptr);
}
} // namespace

bool TF_Music_play_async(const std::string& music_name)
{
    if (music_name.empty()) {
        return false;
    }
    bool need_start_task = false;
    {
        std::lock_guard<std::mutex> lock(s_music_play_task_mutex);
        s_pending_music_play_name = music_name;
        if (!s_music_play_task_running) {
            s_music_play_task_running = true;
            need_start_task = true;
        }
    }
    if (!need_start_task) {
        ESP_LOGI(TAG, "Queued latest async music play request: %s", music_name.c_str());
        return true;
    }
    constexpr configSTACK_DEPTH_TYPE kPlayTaskStack = 8192;
    BaseType_t task_ret = xTaskCreateWithCaps(TfMusicPlayTask, "tf_music_play",
                                              kPlayTaskStack, nullptr, 4, nullptr,
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (task_ret != pdPASS) {
        ESP_LOGW(TAG, "Failed to create async music play task in PSRAM, retry internal");
        task_ret = xTaskCreate(TfMusicPlayTask, "tf_music_play",
                               kPlayTaskStack, nullptr, 4, nullptr);
    }
    if (task_ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create async music play task (free internal=%u, free psram=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
        std::lock_guard<std::mutex> lock(s_music_play_task_mutex);
        s_music_play_task_running = false;
        return false;
    }
    return true;
}
// 写文件内容 path是路径 data是内容
esp_err_t s_example_write_file(const char *path, char *data)
{
    ESP_LOGI(TAG, "Opening file %s", path);
    FILE *f = fopen(path, "w");   // 以只写方式打开路径中文件
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for writing"); 
        return ESP_FAIL;
    }
    fprintf(f, data); // 写入内容
    fclose(f);  // 关闭文件
    ESP_LOGI(TAG, "File written");

    return ESP_OK;
}

bool TF_IsSdCardMounted()
{
    struct stat st;
    return stat(MOUNT_POINT, &st) == 0 && S_ISDIR(st.st_mode);
}

esp_err_t TF_InitMp3Cache() {
    std::lock_guard<std::mutex> lock(s_mp3_cache_mutex);
    std::vector<Mp3FileInfo> scanned;
    const bool ok = ScanMp3Files(scanned);
    if (!ok) {
        s_mp3_cache_ready = false;
        s_mp3_cache.clear();
        return ESP_FAIL;
    }
    s_mp3_cache = std::move(scanned);
    s_mp3_cache_ready = true;
    ESP_LOGI(TAG, "MP3 cache initialized, tracks=%u", (unsigned)s_mp3_cache.size());
    return ESP_OK;
}

std::vector<std::string> TF_GetMp3TrackNames() {
    if (!TF_IsSdCardMounted()) {
        return {};
    }
    if (!s_mp3_cache_ready) {
        (void)TF_InitMp3Cache();
    }
    std::lock_guard<std::mutex> lock(s_mp3_cache_mutex);
    std::vector<std::string> names;
    names.reserve(s_mp3_cache.size());
    for (const auto& f : s_mp3_cache) {
        names.push_back(f.filename);
    }
    return names;
}

// 读文件内容 path是路径
esp_err_t s_example_read_file(const char *path)
{
    ESP_LOGI(TAG, "Reading file %s", path);
    FILE *f = fopen(path, "r");  // 以只读方式打开文件
    if (f == NULL) {
        ESP_LOGE(TAG, "Failed to open file for reading");
        return ESP_FAIL;
    }
    char line[EXAMPLE_MAX_CHAR_SIZE];  // 定义一个字符串数组
    fgets(line, sizeof(line), f); // 获取文件中的内容到字符串数组
    fclose(f); // 关闭文件

    // strip newline
    char *pos = strchr(line, '\n'); // 查找字符串中的“\n”并返回其位置
    if (pos) {
        *pos = '\0'; // 把\n替换成\0
    }
    ESP_LOGI(TAG, "Read from file: '%s'", line); // 把数组内容输出到终端

    return ESP_OK;
}

// 使用智能指针避免大型局部变量占用栈空间
std::string Get_mp3_files_json()
{
    if (!s_mp3_cache_ready) {
        if (TF_InitMp3Cache() != ESP_OK) {
            return "{\"error\": \"Failed to initialize mp3 cache\"}";
        }
    }
    std::vector<Mp3FileInfo> snapshot;
    {
        std::lock_guard<std::mutex> lock(s_mp3_cache_mutex);
        snapshot = s_mp3_cache;
    }

    // 构建JSON响应，确保正确处理特殊字符
    std::string json = "{\"success\": true, \"mp3_files\":[";
    for (size_t i = 0; i < snapshot.size(); i++) {
        if (i > 0) {
            json += ",";
        }
        
        // 对文件名进行JSON转义
        std::string escaped_name;
        for (char c : snapshot[i].filename) {
            if (c == '"' || c == '\\') {
                escaped_name += '\\';
            }
            escaped_name += c;
        }
        
        std::string escaped_path;
        for (char c : snapshot[i].longname) {
            if (c == '"' || c == '\\') {
                escaped_path += '\\';
            }
            escaped_path += c;
        }
        
        json += "{\"name\":\"" + escaped_name + "\",";
        json += "\"path\":\"" + escaped_path + "\",";
        json += "\"size\":\"" + std::to_string((int)(snapshot[i].filesize/1024.0)) + "KB\"}";
    }
    json += "]}";

    ESP_LOGI(TAG, "Found %d MP3 files (from cache)", snapshot.size());
    return json;
}

// 修改为随机选择一个MP3文件
esp_err_t Get_random_mp3_file()
{
    if (TF_InitMp3Cache() != ESP_OK) {
        ESP_LOGE(TAG, "MP3 cache not ready");
        return ESP_FAIL;
    }
    Mp3FileInfo selected{};
    {
        std::lock_guard<std::mutex> lock(s_mp3_cache_mutex);
        if (s_mp3_cache.empty()) {
            ESP_LOGE(TAG, "没有找到MP3文件");
            return ESP_FAIL;
        }
        const size_t random_index = esp_random() % s_mp3_cache.size();
        selected = s_mp3_cache[random_index];
    }

    std::string file_path = selected.longname;
    std::string song_name = selected.filename;
    
    ESP_LOGI(TAG, "随机选择: %s -> %s", song_name.c_str(), file_path.c_str());

    // 停止当前播放并开始新歌曲
    auto& board = Board::GetInstance();
    auto music_player = board.GetMusic();
    if (music_player) {
        if (music_player->PlayLocalFile(file_path)) {
            ESP_LOGI(TAG, "随机播放开始: %s", song_name.c_str());
            if (auto* emote_display = vocat::GetVocatUiDisplay(board.GetDisplay())) {
                emote_display->SyncMusicPlayback(song_name, -1, true);
                emote_display->ShowMusicPage(true);
                // 加载同名 .lrc；找不到则显示“暂无歌词”
                const std::string lrc_path = FindMatchingLrcPath(file_path);
                if (lrc_path.empty() || !emote_display->LoadMusicLyricsFromFile(lrc_path)) {
                    emote_display->ClearMusicLyrics();
                }
            }
            SyncMusicUiForCurrentTrack();
            return ESP_OK;
        }
    }
    return ESP_FAIL;
}

// 根据音乐名称播放特定音乐 - 修复版本
bool TF_Music_play(std::string music_name)
{
    ESP_LOGI(TAG, "搜索歌曲: %s", music_name.c_str());

    if (!s_mp3_cache_ready && TF_InitMp3Cache() != ESP_OK) {
        ESP_LOGE(TAG, "获取MP3文件列表失败");
        return false;
    }

    const std::string normalized_music_name = StripMp3Ext(music_name);

    std::string file_path;
    bool found = false;
    {
        std::lock_guard<std::mutex> lock(s_mp3_cache_mutex);
        for (const auto& f : s_mp3_cache) {
            if (strcasecmp(f.filename.c_str(), normalized_music_name.c_str()) == 0) {
                file_path = f.longname;
                found = true;
                break;
            }
        }
    }

    if (!found) {
        ESP_LOGE(TAG, "未找到歌曲: %s", normalized_music_name.c_str());
        return false;
    }

    // 停止当前播放并开始新歌曲
    auto& board = Board::GetInstance();
    auto music_player = board.GetMusic();
    if (music_player) {
        if (music_player->PlayLocalFile(file_path)) {
            ESP_LOGI(TAG, "开始播放: %s", file_path.c_str());
            if (auto* emote_display = vocat::GetVocatUiDisplay(board.GetDisplay())) {
                emote_display->SyncMusicPlayback(normalized_music_name, -1, true);
                emote_display->ShowMusicPage(true);
                // 在 mp3 同目录下找同名 .lrc；解析失败/不存在 → 显示“暂无歌词”
                const std::string lrc_path = FindMatchingLrcPath(file_path);
                if (lrc_path.empty()) {
                    ESP_LOGI(TAG, "未找到同名歌词文件: %s", file_path.c_str());
                    emote_display->ClearMusicLyrics();
                } else if (!emote_display->LoadMusicLyricsFromFile(lrc_path)) {
                    ESP_LOGW(TAG, "歌词解析失败，回退为暂无歌词: %s", lrc_path.c_str());
                    emote_display->ClearMusicLyrics();
                } else {
                    ESP_LOGI(TAG, "已加载歌词: %s", lrc_path.c_str());
                }
            }
            SyncMusicUiForCurrentTrack();
            return true;
        }
    }

    ESP_LOGE(TAG, "播放失败: %s", file_path.c_str());
    return false;
}
