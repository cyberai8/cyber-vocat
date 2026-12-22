#include "esp32_music.h"
#include "board.h"
#include "dual_network_board.h"
#include "system_info.h"
#include "audio/audio_codec.h"
#include "application.h"
#include "protocols/protocol.h"
#include "display/display.h"
#include "display/vocat_ui_display.h"
#include "assets/lang_config.h"

#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_pthread.h>
#include <esp_timer.h>
#include <mbedtls/sha256.h>
#include <cJSON.h>
#include <cstring>
#include <chrono>
#include <sstream>
#include <vector>
#include <algorithm>
#include <cctype>  // 为isdigit函数
#include <thread>   // 为线程ID比较
#include <sys/stat.h>
#include <cerrno>
#include <cstdio>
#include <fstream>
#include <unistd.h>
#include "TF_menthod.h"
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include "lvgl_display.h"

/* 单文件日志开关：1=开启本文件全部日志，0=静音本文件全部日志。 */
#ifndef ESP32_MUSIC_LOG_ENABLE
#define ESP32_MUSIC_LOG_ENABLE 0
#endif

#if !ESP32_MUSIC_LOG_ENABLE
#undef ESP_LOGE
#undef ESP_LOGW
#undef ESP_LOGI
#undef ESP_LOGD
#undef ESP_LOGV
#define ESP_LOGE(tag, format, ...) do { (void)sizeof(tag); } while (0)
#define ESP_LOGW(tag, format, ...) do { (void)sizeof(tag); } while (0)
#define ESP_LOGI(tag, format, ...) do { (void)sizeof(tag); } while (0)
#define ESP_LOGD(tag, format, ...) do { (void)sizeof(tag); } while (0)
#define ESP_LOGV(tag, format, ...) do { (void)sizeof(tag); } while (0)
#endif

#define TAG "Esp32Music"

//#define LV_COLOR_FORMAT_RGB565 0x12
//#define LV_COLOR_FORMAT_RGB565A8 0x0A


// ========== 简单的ESP32认证函数 ==========

static cJSON* select_song_from_results(cJSON* response_json,
                                     const std::string& artist_name,
                                     const std::string& song_name);
static std::string NormalizeSongMatchKey(std::string s);
static int ScoreSongTitleMatch(const std::string& title, const std::string& query);
/** Music API search URL. Prefer song name; artist is used for result selection. */
static std::string BuildMusicApiSearchUrl(const std::string& base_url,
                                          const std::string& song_name,
                                          const std::string& artist_name,
                                          bool* search_by_singer);

/** Splits CONFIG_MUSIC_API_URLS; entries still containing the placeholder key are skipped. */
static std::vector<std::string> ParseMusicApiUrls(const std::string& list)
{
    std::vector<std::string> urls;
    std::stringstream ss(list);
    std::string item;
    while (std::getline(ss, item, ',')) {
        const size_t begin = item.find_first_not_of(" \t");
        const size_t end = item.find_last_not_of(" \t");
        if (begin == std::string::npos) {
            continue;
        }
        item = item.substr(begin, end - begin + 1);
        if (item.find("YOUR_API_KEY") != std::string::npos) {
            continue;
        }
        urls.push_back(item);
    }
    return urls;
}

static std::string AppendMusicQuery(const std::string& url, const std::string& query)
{
    if (query.empty()) {
        return url;
    }
    return url + (url.find('?') == std::string::npos ? "?" : "&") + query;
}

static bool IsCurrentNetwork4G()
{
    auto* dual_board = dynamic_cast<DualNetworkBoard*>(&Board::GetInstance());
    return dual_board != nullptr && dual_board->GetNetworkType() == NetworkType::ML307;
}

static bool LooksLikeMp3FrameHeader(const uint8_t* data, int size)
{
    if (data == nullptr || size < 4) {
        return false;
    }
    const uint32_t header = (static_cast<uint32_t>(data[0]) << 24) |
                            (static_cast<uint32_t>(data[1]) << 16) |
                            (static_cast<uint32_t>(data[2]) << 8) |
                            static_cast<uint32_t>(data[3]);
    if ((header & 0xFFE00000U) != 0xFFE00000U) {
        return false;
    }
    const uint32_t version = (header >> 19) & 0x3U;
    const uint32_t layer = (header >> 17) & 0x3U;
    const uint32_t bitrate_index = (header >> 12) & 0xFU;
    const uint32_t sample_rate_index = (header >> 10) & 0x3U;
    const uint32_t emphasis = header & 0x3U;
    return version != 0x1U &&
           layer != 0x0U &&
           bitrate_index != 0x0U &&
           bitrate_index != 0xFU &&
           sample_rate_index != 0x3U &&
           emphasis != 0x2U;
}

static size_t ParseId3v2TagSize(const uint8_t* data, size_t size)
{
    if (data == nullptr || size < 10 ||
        data[0] != 'I' || data[1] != 'D' || data[2] != '3') {
        return 0;
    }
    const size_t tag_size = ((data[6] & 0x7F) << 21) |
                            ((data[7] & 0x7F) << 14) |
                            ((data[8] & 0x7F) << 7) |
                            (data[9] & 0x7F);
    const bool has_footer = (data[5] & 0x10) != 0;
    return 10 + tag_size + (has_footer ? 10 : 0);
}

static bool LooksLikePlayableMp3File(const std::string& file_path)
{
    FILE* file = fopen(file_path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }

    constexpr size_t kProbeBytes = 128 * 1024;
    constexpr size_t kChunkSize = 4096;
    uint8_t* buffer = static_cast<uint8_t*>(heap_caps_malloc(kChunkSize + 3, MALLOC_CAP_8BIT));
    if (buffer == nullptr) {
        fclose(file);
        return true;
    }

    size_t read_bytes = fread(buffer, 1, 10, file);
    const size_t id3_skip = ParseId3v2TagSize(buffer, read_bytes);
    if (id3_skip > 0) {
        ESP_LOGI(TAG, "MP3 preflight: skip ID3v2 tag %u bytes", static_cast<unsigned>(id3_skip));
        fseek(file, static_cast<long>(id3_skip), SEEK_SET);
    } else {
        fseek(file, 0, SEEK_SET);
    }

    size_t carry_len = 0;
    size_t scanned = 0;
    int valid_headers = 0;
    bool ok = false;
    while (scanned < kProbeBytes) {
        read_bytes = fread(buffer + carry_len, 1, kChunkSize, file);
        if (read_bytes == 0) {
            break;
        }
        const size_t total = carry_len + read_bytes;
        for (size_t i = 0; i + 4 <= total; ++i) {
            if (LooksLikeMp3FrameHeader(buffer + i, static_cast<int>(total - i))) {
                valid_headers++;
                if (valid_headers >= 2) {
                    ok = true;
                    break;
                }
                i += 3;
            }
        }
        if (ok) {
            break;
        }
        carry_len = std::min<size_t>(3, total);
        memmove(buffer, buffer + total - carry_len, carry_len);
        scanned += read_bytes;
    }

    heap_caps_free(buffer);
    fclose(file);
    if (!ok) {
        ESP_LOGE(TAG, "MP3 preflight failed, no valid frame headers: %s", file_path.c_str());
    }
    return ok;
}

/**
 * @brief 获取设备MAC地址
 * @return MAC地址字符串
 */
static std::string get_device_mac() {
    return SystemInfo::GetMacAddress();
}

/**
 * @brief 获取设备芯片ID
 * @return 芯片ID字符串
 */
static std::string get_device_chip_id() {
    // 使用MAC地址作为芯片ID，去除冒号分隔符
    std::string mac = SystemInfo::GetMacAddress();
    // 去除所有冒号
    mac.erase(std::remove(mac.begin(), mac.end(), ':'), mac.end());
    return mac;
}

/**
 * @brief 生成动态密钥
 * @param timestamp 时间戳
 * @return 动态密钥字符串
 */
static std::string generate_dynamic_key(int64_t timestamp) {
    // 密钥（请修改为与服务端一致）
    const std::string secret_key = "your-esp32-secret-key-2024";
    
    // 获取设备信息
    std::string mac = get_device_mac();
    std::string chip_id = get_device_chip_id();
    
    // 组合数据：MAC:芯片ID:时间戳:密钥
    std::string data = mac + ":" + chip_id + ":" + std::to_string(timestamp) + ":" + secret_key;
    
    // SHA256哈希
    unsigned char hash[32];
    mbedtls_sha256((unsigned char*)data.c_str(), data.length(), hash, 0);
    
    // 转换为十六进制字符串（前16字节）
    std::string key;
    for (int i = 0; i < 16; i++) {
        char hex[3];
        snprintf(hex, sizeof(hex), "%02X", hash[i]);
        key += hex;
    }
    
    return key;
}

/**
 * @brief 为HTTP请求添加认证头
 * @param http HTTP客户端指针
 */
static void add_auth_headers(Http* http) {
    // 获取当前时间戳
    int64_t timestamp = esp_timer_get_time() / 1000000;  // 转换为秒
    
    // 生成动态密钥
    std::string dynamic_key = generate_dynamic_key(timestamp);
    
    // 获取设备信息
    std::string mac = get_device_mac();
    std::string chip_id = get_device_chip_id();
    
    // 添加认证头
    if (http) {
        http->SetHeader("X-MAC-Address", mac);
        http->SetHeader("X-Chip-ID", chip_id);
        http->SetHeader("X-Timestamp", std::to_string(timestamp));
        http->SetHeader("X-Dynamic-Key", dynamic_key);
        
        //ESP_LOGI(TAG, "Added auth headers - MAC: %s, ChipID: %s, Timestamp: %lld", 
        //         mac.c_str(), chip_id.c_str(), timestamp);
    }
}

static void* MusicJsonMalloc(size_t size)
{
    void* ptr = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ptr == nullptr) {
        ptr = heap_caps_malloc(size, MALLOC_CAP_8BIT);
    }
    return ptr;
}

static void MusicJsonFree(void* ptr)
{
    heap_caps_free(ptr);
}

static void InitMusicJsonHooks()
{
    static bool initialized = false;
    if (!initialized) {
        cJSON_Hooks hooks = {
            .malloc_fn = MusicJsonMalloc,
            .free_fn = MusicJsonFree,
        };
        cJSON_InitHooks(&hooks);
        initialized = true;
    }
}

static std::string SanitizeFilename(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|' ||
            c == '\r' || c == '\n' || c == '\t') {
            out.push_back('_');
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    // trim spaces/dots at ends
    while (!out.empty() && (out.back() == ' ' || out.back() == '.')) out.pop_back();
    size_t start = 0;
    while (start < out.size() && out[start] == ' ') start++;
    if (start > 0) out.erase(0, start);
    if (out.empty()) out = "unknown";
    return out;
}

static void EnsureDirExists(const char* dir)
{
    struct stat st;
    if (stat(dir, &st) == 0 && S_ISDIR(st.st_mode)) {
        return;
    }
    mkdir(dir, 0777);
}

static std::string ClassifySdOpenFailure(const char* path)
{
    if (!TF_IsSdCardMounted()) {
        return Lang::Strings::MUSIC_DOWNLOAD_NO_SD_SAVE;
    }
    switch (errno) {
    case ENOSPC:
        return Lang::Strings::MUSIC_DOWNLOAD_SD_FULL;
    case EROFS:
    case EACCES:
        return Lang::Strings::MUSIC_DOWNLOAD_SD_READ_ONLY;
    case EMFILE:
    case ENFILE:
        return Lang::Strings::MUSIC_DOWNLOAD_STORAGE_BUSY;
    default:
        ESP_LOGE(TAG, "fopen(%s) failed: errno=%d (%s)", path, errno, strerror(errno));
        return Lang::Strings::MUSIC_DOWNLOAD_WRITE_FAILED;
    }
}

static bool CanWriteToSdMusicDir(std::string* err_msg)
{
    if (!TF_IsSdCardMounted()) {
        if (err_msg != nullptr) {
            *err_msg = Lang::Strings::MUSIC_DOWNLOAD_NO_SD_SAVE;
        }
        return false;
    }
    EnsureDirExists("/sdcard/music");
    constexpr const char* kProbePath = "/sdcard/music/.dl_probe";
    FILE* probe = fopen(kProbePath, "wb");
    if (probe == nullptr) {
        if (err_msg != nullptr) {
            *err_msg = ClassifySdOpenFailure(kProbePath);
        }
        return false;
    }
    fclose(probe);
    (void)unlink(kProbePath);
    return true;
}

static bool IsNetworkRelatedDownloadMessage(const std::string& message)
{
    return message == Lang::Strings::MUSIC_DOWNLOAD_NETWORK_UNAVAILABLE ||
           message == Lang::Strings::MUSIC_DOWNLOAD_CONNECT_FAILED ||
           message == Lang::Strings::MUSIC_DOWNLOAD_READ_FAILED ||
           message == Lang::Strings::MUSIC_DOWNLOAD_REDIRECT_FAILED ||
           message == Lang::Strings::MUSIC_DOWNLOAD_SERVER_ERROR ||
           message == Lang::Strings::MUSIC_DOWNLOAD_FAILED;
}

static std::string FinalizeMusicDownloadFailureMessage(const std::string& message, bool streaming_active)
{
    if (!IsNetworkRelatedDownloadMessage(message)) {
        return message;
    }
    if (streaming_active) {
        return Lang::Strings::MUSIC_DOWNLOAD_NETWORK_SLOW_PLAY_ONLY;
    }
    return Lang::Strings::MUSIC_DOWNLOAD_NETWORK_SAVE_FAILED;
}

static std::string FormatLrcLengthTag(int total_ms)
{
    if (total_ms <= 0) return {};
    const int total_cs = total_ms / 10; // centiseconds
    const int mm = total_cs / 6000;
    const int ss = (total_cs / 100) % 60;
    const int cs = total_cs % 100;
    char buf[32];
    snprintf(buf, sizeof(buf), "[length:%02d:%02d.%02d]", mm, ss, cs);
    return std::string(buf);
}

struct LyricsSaveJob {
    std::string artist;
    std::string title;
    int total_duration_ms = 0;
    std::vector<std::pair<int, std::string>> lines;
};

static void SaveLyricsTask(void* arg)
{
    std::unique_ptr<LyricsSaveJob> job(static_cast<LyricsSaveJob*>(arg));
    EnsureDirExists("/sdcard/music");
    const std::string base = SanitizeFilename(job->artist) + "-" + SanitizeFilename(job->title);
    const std::string lrc_path = std::string("/sdcard/music/") + base + ".lrc";

    std::ofstream ofs(lrc_path, std::ios::out | std::ios::trunc);
    if (!ofs.is_open()) {
        ESP_LOGE(TAG, "SaveLyricsTask: open failed: %s", lrc_path.c_str());
        vTaskDelete(nullptr);
        return;
    }
    ofs << "[ar:" << job->artist << "]\n";
    ofs << "[ti:" << job->title << "]\n";
    const std::string len_tag = FormatLrcLengthTag(job->total_duration_ms);
    if (!len_tag.empty()) {
        ofs << len_tag << "\n";
    }
    for (const auto& it : job->lines) {
        const int ms = it.first;
        const int total_cs = ms / 10;
        const int mm = total_cs / 6000;
        const int ss = (total_cs / 100) % 60;
        const int cs = total_cs % 100;
        char tbuf[24];
        snprintf(tbuf, sizeof(tbuf), "[%02d:%02d.%02d]", mm, ss, cs);
        ofs << tbuf << it.second << "\n";
    }
    ofs.close();
    ESP_LOGI(TAG, "Saved lrc: %s (lines=%u)", lrc_path.c_str(), static_cast<unsigned>(job->lines.size()));
    vTaskDelete(nullptr);
}

static bool QueueSaveLyricsTask(std::unique_ptr<LyricsSaveJob> job)
{
    if (!job || job->lines.empty()) {
        return false;
    }
    constexpr uint32_t kStack = 8192;
    constexpr UBaseType_t kPrio = 4;
    if (xTaskCreatePinnedToCore(SaveLyricsTask, "save_lrc", kStack, job.release(), kPrio, nullptr, 0) != pdPASS) {
        ESP_LOGE(TAG, "QueueSaveLyricsTask: create task failed");
        return false;
    }
    ESP_LOGI(TAG, "Queued lyric save task");
    return true;
}

bool Esp32Music::DownloadCurrentLyricsToSdcardAsync()
{
    // 只支持在线播放（或至少是“当前有歌名”）
    if (current_song_name_.empty()) {
        ESP_LOGW(TAG, "DownloadCurrentLyricsToSdcardAsync: no current song");
        return false;
    }
    auto job = std::make_unique<LyricsSaveJob>();
    job->artist = current_artist_name_.empty() ? Lang::Strings::MUSIC_UNKNOWN_ARTIST : current_artist_name_;
    job->title = current_song_name_.empty() ? Lang::Strings::MUSIC_UNKNOWN_TITLE : current_song_name_;
    job->total_duration_ms = total_duration_ms_;
    {
        std::lock_guard<std::mutex> lock(lyrics_mutex_);
        job->lines = lyrics_;
    }
    if (job->lines.empty()) {
        ESP_LOGW(TAG, "DownloadCurrentLyricsToSdcardAsync: lyric empty, skip save");
        return false;
    }

    // 在独立任务中写 SD（避免 touch 任务 4KB 栈溢出导致崩溃）
    return QueueSaveLyricsTask(std::move(job));
}

// URL编码函数
bool Esp32Music::StartDownloadCurrentMusicToSdcardAsync()
{
    if (music_file_download_running_.load()) {
        return true;
    }
    if (music_file_download_thread_.joinable()) {
        music_file_download_thread_.join();
    }
    if (IsCurrentNetwork4G()) {
        {
            std::lock_guard<std::mutex> lock(music_file_download_mutex_);
            music_file_download_finished_ = true;
            music_file_download_success_ = false;
            music_file_download_message_ = Lang::Strings::MUSIC_4G_UNAVAILABLE;
        }
        ESP_LOGW(TAG, "Skip online music download on 4G network");
        return false;
    }
    if (current_music_url_.empty() || current_song_name_.empty()) {
        std::lock_guard<std::mutex> lock(music_file_download_mutex_);
        music_file_download_finished_ = true;
        music_file_download_success_ = false;
        music_file_download_message_ = Lang::Strings::MUSIC_DOWNLOAD_NO_SONG;
        return false;
    }

    std::string sd_err;
    if (!CanWriteToSdMusicDir(&sd_err)) {
        std::lock_guard<std::mutex> lock(music_file_download_mutex_);
        music_file_download_finished_ = true;
        music_file_download_success_ = false;
        music_file_download_title_ = current_song_name_;
        music_file_download_message_ = sd_err;
        ESP_LOGW(TAG, "Skip music download: %s", sd_err.c_str());
        return false;
    }

    EnsureDirExists("/sdcard/music");
    const std::string base = SanitizeFilename(current_artist_name_.empty() ? Lang::Strings::MUSIC_UNKNOWN_ARTIST
                                                                           : current_artist_name_) + "-" +
                             SanitizeFilename(current_song_name_.empty() ? Lang::Strings::MUSIC_UNKNOWN_TITLE
                                                                         : current_song_name_);
    const std::string final_path = std::string("/sdcard/music/") + base + ".mp3";
    struct stat st;
    if (stat(final_path.c_str(), &st) == 0 && st.st_size > 0) {
        (void)DownloadCurrentLyricsToSdcardAsync();
        {
            std::lock_guard<std::mutex> lock(music_file_download_mutex_);
            music_file_download_finished_ = true;
            music_file_download_success_ = true;
            music_file_download_title_ = current_song_name_;
            music_file_download_path_ = final_path;
            music_file_download_message_ = Lang::Strings::MUSIC_ALREADY_LOCAL;
        }
        if (auto* display = Board::GetInstance().GetDisplay(); display != nullptr) {
            display->ShowNotification(Lang::Strings::MUSIC_ALREADY_LOCAL, 2500);
        }
        ESP_LOGI(TAG, "Skip music download, file already exists: %s", final_path.c_str());
        return false;
    }

    music_file_download_cancel_ = false;
    music_file_download_running_ = true;
    music_file_download_percent_ = 0;
    music_file_download_received_ = 0;
    music_file_download_total_ = 0;
    {
        std::lock_guard<std::mutex> lock(music_file_download_mutex_);
        music_file_download_finished_ = false;
        music_file_download_success_ = false;
        music_file_download_title_ = current_song_name_;
        music_file_download_path_.clear();
        music_file_download_message_ = Lang::Strings::MUSIC_DOWNLOADING;
    }

    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.stack_size = 24576;
    cfg.thread_name = "music_file_dl";
    cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    esp_pthread_set_cfg(&cfg);

    music_file_download_thread_ = std::thread(&Esp32Music::DownloadCurrentMusicFileTask, this,
                                              current_music_url_, current_artist_name_, current_song_name_);
    ESP_LOGI(TAG, "Started current music file download task");
    return true;
}

void Esp32Music::CancelCurrentMusicDownload()
{
    if (music_file_download_running_.load()) {
        music_file_download_cancel_ = true;
        std::lock_guard<std::mutex> lock(music_file_download_mutex_);
        music_file_download_message_ = Lang::Strings::MUSIC_DOWNLOAD_CANCELING;
    }
}

void Esp32Music::CancelAndJoinCurrentMusicDownload()
{
    CancelCurrentMusicDownload();
    if (music_file_download_thread_.joinable()) {
        ESP_LOGI(TAG, "Waiting for music file download task to finish...");
        music_file_download_thread_.join();
        ESP_LOGI(TAG, "Music file download task finished");
    }
}

Esp32Music::MusicFileDownloadProgress Esp32Music::GetCurrentMusicDownloadProgress() const
{
    MusicFileDownloadProgress out;
    out.running = music_file_download_running_.load();
    out.canceling = music_file_download_cancel_.load();
    out.percent = music_file_download_percent_.load();
    out.received_bytes = music_file_download_received_.load();
    out.total_bytes = music_file_download_total_.load();
    std::lock_guard<std::mutex> lock(music_file_download_mutex_);
    out.finished = music_file_download_finished_;
    out.success = music_file_download_success_;
    out.title = music_file_download_title_;
    out.path = music_file_download_path_;
    out.message = music_file_download_message_;
    return out;
}

void Esp32Music::DownloadCurrentMusicFileTask(std::string music_url, std::string artist, std::string title)
{
    EnsureDirExists("/sdcard/music");
    const std::string base = SanitizeFilename(artist.empty() ? Lang::Strings::MUSIC_UNKNOWN_ARTIST : artist) + "-" +
                             SanitizeFilename(title.empty() ? Lang::Strings::MUSIC_UNKNOWN_TITLE : title);
    const std::string final_path = std::string("/sdcard/music/") + base + ".mp3";
    const std::string part_path = final_path + ".part";
    {
        std::lock_guard<std::mutex> lock(music_file_download_mutex_);
        music_file_download_path_ = final_path;
        music_file_download_message_ = Lang::Strings::MUSIC_DOWNLOADING;
    }

    bool success = false;
    std::string message = Lang::Strings::MUSIC_DOWNLOAD_FAILED;
    const bool streaming_active = is_playing_.load() || is_downloading_.load();
    FILE* fp = fopen(part_path.c_str(), "wb");
    if (fp == nullptr) {
        message = ClassifySdOpenFailure(part_path.c_str());
    } else {
        std::string current_url = music_url;
        int redirect_count = 0;
        int retry_count = 0;
        size_t resume_pos = 0;
        constexpr int kMaxRedirects = 5;
        constexpr int kMaxRetries = 4;
        while (!music_file_download_cancel_.load() && redirect_count <= kMaxRedirects && retry_count <= kMaxRetries) {
            auto network = Board::GetInstance().GetNetwork();
            auto http = network ? network->CreateHttp(0) : nullptr;
            if (!http) {
                message = Lang::Strings::MUSIC_DOWNLOAD_NETWORK_UNAVAILABLE;
                break;
            }
            http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
            http->SetHeader("Accept", "*/*");
            if (resume_pos > 0) {
                http->SetHeader("Range", "bytes=" + std::to_string(resume_pos) + "-");
            }
            add_auth_headers(http.get());
            if (!http->Open("GET", current_url)) {
                message = Lang::Strings::MUSIC_DOWNLOAD_CONNECT_FAILED;
                retry_count++;
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            const int status_code = http->GetStatusCode();
            if (status_code == 301 || status_code == 302 || status_code == 303 ||
                status_code == 307 || status_code == 308) {
                std::string location = http->GetResponseHeader("Location");
                http->Close();
                if (location.empty()) {
                    message = Lang::Strings::MUSIC_DOWNLOAD_REDIRECT_FAILED;
                    break;
                }
                current_url = location;
                redirect_count++;
                continue;
            }
            if (status_code != 200 && status_code != 206) {
                ESP_LOGE(TAG, "Music file download HTTP status: %d", status_code);
                http->Close();
                message = Lang::Strings::MUSIC_DOWNLOAD_SERVER_ERROR;
                retry_count++;
                vTaskDelay(pdMS_TO_TICKS(500));
                continue;
            }
            if (resume_pos > 0 && status_code == 200) {
                ESP_LOGW(TAG, "Server ignored Range, restart music file download from 0");
                FILE* new_fp = freopen(part_path.c_str(), "wb", fp);
                if (new_fp == nullptr) {
                    message = ClassifySdOpenFailure(part_path.c_str());
                    break;
                }
                fp = new_fp;
                resume_pos = 0;
                music_file_download_received_ = 0;
            }

            const size_t total = http->GetBodyLength();
            if (total > 0) {
                music_file_download_total_ = resume_pos + total;
            }
            int playback_pause_log_count = 0;
            auto yield_to_playback = [this, &playback_pause_log_count]() {
                if (!is_playing_.load() || !is_downloading_.load()) {
                    return true;
                }

                size_t buffered = 0;
                {
                    std::lock_guard<std::mutex> lock(buffer_mutex_);
                    buffered = buffer_size_;
                }

                constexpr size_t kPauseDownloadBuffer = 384 * 1024;
                constexpr size_t kSlowDownloadBuffer = 512 * 1024;
                if (buffered < kPauseDownloadBuffer) {
                    if ((playback_pause_log_count++ % 8) == 0) {
                        ESP_LOGW(TAG, "Pause music file download for playback buffer: %u/%u",
                                 static_cast<unsigned>(buffered),
                                 static_cast<unsigned>(kPauseDownloadBuffer));
                    }
                    vTaskDelay(pdMS_TO_TICKS(600));
                    return false;
                }
                if (buffered < kSlowDownloadBuffer) {
                    vTaskDelay(pdMS_TO_TICKS(250));
                } else if (buffered < (MAX_BUFFER_SIZE * 3 / 4)) {
                    vTaskDelay(pdMS_TO_TICKS(80));
                }
                return true;
            };

            char buffer[2048];
            while (!music_file_download_cancel_.load()) {
                if (!yield_to_playback()) {
                    continue;
                }
                const int bytes_read = http->Read(buffer, sizeof(buffer));
                if (bytes_read > 0) {
                    if (fwrite(buffer, 1, bytes_read, fp) != static_cast<size_t>(bytes_read)) {
                        message = ClassifySdOpenFailure(part_path.c_str());
                        break;
                    }
                    const size_t received = music_file_download_received_.load() + bytes_read;
                    music_file_download_received_ = received;
                    resume_pos = received;
                    const size_t full_total = music_file_download_total_.load();
                    if (full_total > 0) {
                        music_file_download_percent_ = std::min(99, static_cast<int>((received * 100) / full_total));
                    }
                    yield_to_playback();
                } else if (bytes_read == 0) {
                    success = true;
                    message = Lang::Strings::MUSIC_DOWNLOAD_DONE;
                    break;
                } else {
                    message = Lang::Strings::MUSIC_DOWNLOAD_READ_FAILED;
                    retry_count++;
                    break;
                }
            }
            http->Close();
            if (success || music_file_download_cancel_.load()) {
                break;
            }
            if (retry_count <= kMaxRetries) {
                {
                    std::lock_guard<std::mutex> lock(music_file_download_mutex_);
                    music_file_download_message_ = streaming_active ? Lang::Strings::MUSIC_DOWNLOAD_RETRY_SAVE
                                                                    : Lang::Strings::MUSIC_DOWNLOAD_RETRY;
                }
                ESP_LOGW(TAG, "Retry music file download: retry=%d resume=%u",
                         retry_count, static_cast<unsigned>(resume_pos));
                vTaskDelay(pdMS_TO_TICKS(800));
            }
        }
        if (!success && !music_file_download_cancel_.load()) {
            message = FinalizeMusicDownloadFailureMessage(message, streaming_active);
        }
    }

    if (fp != nullptr) {
        fclose(fp);
        fp = nullptr;
    }
    const bool canceled = music_file_download_cancel_.load();
    bool should_save_lrc = false;
    if (success && !canceled) {
        std::remove(final_path.c_str());
        if (std::rename(part_path.c_str(), final_path.c_str()) == 0) {
            music_file_download_percent_ = 100;
            should_save_lrc = true;
        } else {
            success = false;
            message = ClassifySdOpenFailure(final_path.c_str());
            std::remove(part_path.c_str());
        }
    } else {
        std::remove(part_path.c_str());
        if (canceled) {
            message = Lang::Strings::MUSIC_DOWNLOAD_CANCELED;
        } else if (!success) {
            message = FinalizeMusicDownloadFailureMessage(message, streaming_active);
        }
    }

    {
        std::lock_guard<std::mutex> lock(music_file_download_mutex_);
        music_file_download_finished_ = true;
        music_file_download_success_ = success && !canceled;
        music_file_download_message_ = message;
    }

    if (should_save_lrc) {
        std::vector<std::pair<int, std::string>> lines_snapshot;
        for (int i = 0; i < 20 && !music_file_download_cancel_.load(); ++i) {
            {
                std::lock_guard<std::mutex> lock(lyrics_mutex_);
                if (artist == current_artist_name_ && title == current_song_name_) {
                    lines_snapshot = lyrics_;
                }
            }
            if (!lines_snapshot.empty()) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(250));
        }
        if (!lines_snapshot.empty()) {
            auto job = std::make_unique<LyricsSaveJob>();
            job->artist = artist.empty() ? Lang::Strings::MUSIC_UNKNOWN_ARTIST : artist;
            job->title = title.empty() ? Lang::Strings::MUSIC_UNKNOWN_TITLE : title;
            job->total_duration_ms = total_duration_ms_;
            job->lines = std::move(lines_snapshot);
            (void)QueueSaveLyricsTask(std::move(job));
        } else {
            ESP_LOGW(TAG, "Music file downloaded but lyric snapshot is empty, skip lrc save: %s", final_path.c_str());
        }
    }

    music_file_download_running_ = false;
    music_file_download_cancel_ = false;

    if (auto* display = Board::GetInstance().GetDisplay(); display != nullptr) {
        display->ShowNotification(message.c_str(), 2500);
    }
    ESP_LOGI(TAG, "Music file download finished: success=%d canceled=%d path=%s",
             success, canceled, final_path.c_str());
}

static std::string url_encode(const std::string& str) {
    std::string encoded;
    char hex[4];
    
    for (size_t i = 0; i < str.length(); i++) {
        unsigned char c = str[i];
        
        if ((c >= 'A' && c <= 'Z') ||
            (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') ||
            c == '-' || c == '_' || c == '.' || c == '~') {
            encoded += c;
        } else if (c == ' ') {
            encoded += '+';  // 空格编码为'+'或'%20'
        } else {
            snprintf(hex, sizeof(hex), "%%%02X", c);
            encoded += hex;
        }
    }
    return encoded;
}

// 在文件开头添加一个辅助函数，统一处理URL构建
static std::string buildUrlWithParams(const std::string& base_url, const std::string& path, const std::string& query) {
    std::string result_url = base_url + path + "?";
    size_t pos = 0;
    size_t amp_pos = 0;
    
    while ((amp_pos = query.find("&", pos)) != std::string::npos) {
        std::string param = query.substr(pos, amp_pos - pos);
        size_t eq_pos = param.find("=");
        
        if (eq_pos != std::string::npos) {
            std::string key = param.substr(0, eq_pos);
            std::string value = param.substr(eq_pos + 1);
            result_url += key + "=" + url_encode(value) + "&";
        } else {
            result_url += param + "&";
        }
        
        pos = amp_pos + 1;
    }
    
    // 处理最后一个参数
    std::string last_param = query.substr(pos);
    size_t eq_pos = last_param.find("=");
    
    if (eq_pos != std::string::npos) {
        std::string key = last_param.substr(0, eq_pos);
        std::string value = last_param.substr(eq_pos + 1);
        result_url += key + "=" + url_encode(value);
    } else {
        result_url += last_param;
    }
    
    return result_url;
}

Esp32Music::Esp32Music() : last_downloaded_data_(), current_music_url_(), current_song_name_(),
                         song_name_displayed_(false), current_lyric_url_(), lyrics_(), 
                         current_lyric_index_(-1), lyric_thread_(), is_lyric_running_(false),
                         display_mode_(DISPLAY_MODE_LYRICS), is_playing_(false), is_downloading_(false), 
                         play_thread_(), download_thread_(), audio_buffer_(), buffer_mutex_(), 
                         buffer_cv_(), buffer_size_(0), mp3_decoder_(nullptr), mp3_frame_info_(), 
                         mp3_decoder_initialized_(false),network_recovery_in_progress_(false) {
    ESP_LOGI(TAG, "Music player initialized with default spectrum display mode");
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.stack_size = 16384;
    cfg.prio = 3;
    cfg.thread_name = "music_player";
    cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    esp_pthread_set_cfg(&cfg);
}

Esp32Music::~Esp32Music() {
            ESP_LOGI(TAG, "Destroying music player");
        
        // 停止所有操作
        is_downloading_ = false;
        is_playing_ = false;
        is_lyric_running_ = false;
        music_file_download_cancel_ = true;
        
        // 通知所有等待的线程
        {
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            buffer_cv_.notify_all();
        }
        
        // 等待线程结束
        WaitForThreadsToFinish();
        if (music_file_download_thread_.joinable()) {
            music_file_download_thread_.join();
        }
        
        // 安全清理内存
        SafeMemoryCleanup();
        
        ESP_LOGI(TAG, "Music player destroyed successfully");
}

bool Esp32Music::Download(const std::string& song_name, const std::string& artist_name) {
    ESP_LOGI(TAG, "Starting to get music details for: %s", song_name.c_str());
    
    // 重要：不要在“尝试备用域名”的过程中提前返回失败，否则上层会误以为播放失败而提前说话。
    // 这里改为等待 DownloadInternal 完整跑完（成功或全部域名失败）再返回。
    is_requesting_music_ = true;
    const bool ok = DownloadWithTimeout(song_name, artist_name, 30000); // 仅作为总超时参考
    if (!ok) {
        is_requesting_music_ = false;
    }
    return ok;
}

bool Esp32Music::DownloadWithTimeout(const std::string& song_name, const std::string& artist_name, int timeout_ms) {
    // 这里不要“超时就立刻 return false”，否则会在备用域名尝试过程中提前触发失败播报。
    // 采用同步方式：让 DownloadInternal 自己完成（内部已做多域名 failover）。
    // timeout_ms 仅用于日志提示（未来如需可做真正的取消机制）。
    const auto start = std::chrono::steady_clock::now();
    const bool ok = DownloadInternal(song_name, artist_name);
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    if (!ok && timeout_ms > 0 && elapsed.count() >= timeout_ms) {
        ESP_LOGW(TAG, "Download finished but exceeded timeout (%d ms): cost=%lld ms song=%s",
                 timeout_ms, static_cast<long long>(elapsed.count()), song_name.c_str());
    }
    return ok;
}
// bool Esp32Music::DownloadInternal(const std::string& song_name, const std::string& artist_name) {
//     // 这里放置原来的Download函数的主体代码
//     // 但去掉最外层的函数签名
//     // ... [原来的Download函数代码] ...
    
//     // 注意：这个函数应该是原来Download函数的拷贝，只是改了个名字
// }
bool Esp32Music::DownloadInternal(const std::string& song_name, const std::string& artist_name) {
    ESP_LOGI(TAG, "Starting to get music details for: %s", song_name.c_str());
    if (IsCurrentNetwork4G()) {
        is_requesting_music_ = false;
        ESP_LOGW(TAG, "Skip online music playback on 4G network");
        return false;
    }
    
    // 清空之前的下载数据
    last_downloaded_data_.clear();
    
    // 保存歌名用于后续显示
    current_song_name_ = song_name;
    // 第一步：请求接口获取音频信息（主域名失败则依次尝试备用域名）
    const std::vector<std::string> api_urls = ParseMusicApiUrls(CONFIG_MUSIC_API_URLS);
    if (api_urls.empty()) {
        ESP_LOGW(TAG, "Online music disabled: set CONFIG_MUSIC_API_URLS in menuconfig");
        is_requesting_music_ = false;
        return false;
    }
    const std::string media_query = CONFIG_MUSIC_MEDIA_QUERY;

    std::string full_url;
    bool fetched = false;
    bool search_by_singer = false;
    for (size_t i = 0; i < api_urls.size(); ++i) {
        const std::string& base_url = api_urls[i];
        full_url = BuildMusicApiSearchUrl(base_url, song_name, artist_name, &search_by_singer);
        ESP_LOGI(TAG, "Music API try[%u] mode=%s: %s",
                 static_cast<unsigned>(i),
                 search_by_singer ? "singer" : "song",
                 full_url.c_str());

        // 使用Board提供的HTTP客户端
        auto network = Board::GetInstance().GetNetwork();
        auto http = network->CreateHttp(0);
        http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
        http->SetHeader("Accept", "application/json");
        add_auth_headers(http.get());

        if (!http->Open("GET", full_url)) {
            ESP_LOGW(TAG, "Music API connect failed, try next");
            continue;
        }
        int status_code = http->GetStatusCode();
        if (status_code != 200) {
            ESP_LOGW(TAG, "Music API http status=%d, try next", status_code);
            http->Close();
            continue;
        }
        last_downloaded_data_ = http->ReadAll();
        http->Close();
        if (last_downloaded_data_.empty()) {
            ESP_LOGW(TAG, "Music API empty body, try next");
            continue;
        }
        ESP_LOGI(TAG, "Music API response len=%u first=%.*s",
                 static_cast<unsigned>(last_downloaded_data_.size()),
                 static_cast<int>(std::min<size_t>(96, last_downloaded_data_.size())),
                 last_downloaded_data_.c_str());
        if (last_downloaded_data_.find("ESP32动态密钥验证失败") != std::string::npos) {
            ESP_LOGE(TAG, "Music API auth failed, abort");
            is_requesting_music_ = false;
            return false;
        }
        fetched = true;
        break;
    }
    if (!fetched) {
        ESP_LOGE(TAG, "Music API all endpoints failed");
        is_requesting_music_ = false;
        return false;
    }
    
    //ESP_LOGI(TAG, "HTTP GET Status = %d, content_length = %d", status_code, last_downloaded_data_.length());
    //ESP_LOGD(TAG, "Complete music details response: %s", last_downloaded_data_.c_str());
    
    if (!last_downloaded_data_.empty()) {
        // 解析响应JSON以提取音频URL
        InitMusicJsonHooks();
        cJSON* response_json = cJSON_Parse(last_downloaded_data_.c_str());
        if (response_json) {
            // 提取关键信息
            ESP_LOGI(TAG,"开始解析音乐信息...");
            cJSON* selected_item = select_song_from_results(response_json, artist_name, song_name);
            ESP_LOGI(TAG,"完成解析音乐信息");
            if (selected_item == nullptr) {
                ESP_LOGE(TAG, "No matching song in API results for: %s / %s", song_name.c_str(),
                         artist_name.c_str());
                cJSON_Delete(response_json);
                is_requesting_music_ = false;
                return false;
            }

            cJSON* artist = cJSON_GetObjectItem(selected_item, "singer");
            cJSON* title = cJSON_GetObjectItem(selected_item, "name");
            cJSON* audio_url = cJSON_GetObjectItem(selected_item, "url");
            cJSON* lyric_url = cJSON_GetObjectItem(selected_item, "url_lrc");
            cJSON* img_url = cJSON_GetObjectItem(selected_item, "pic");
            cJSON* duration = cJSON_GetObjectItem(selected_item, "duration");

            if (cJSON_IsString(artist)) {
                ESP_LOGI(TAG, "Artist: %s", artist->valuestring);
                current_artist_name_ = artist->valuestring;
            }
            if (cJSON_IsString(title)) {
                ESP_LOGI(TAG, "Title: %s", title->valuestring);
                current_song_name_ = title->valuestring;
            }
            if (cJSON_IsNumber(duration) && duration->valueint > 0) {
                total_duration_ms_ = duration->valueint * 1000;
                ESP_LOGI(TAG, "Music total duration: %d seconds", duration->valueint);
            } else {
                total_duration_ms_ = 0;
            }

            // Copy out of cJSON before free — StartStreaming must not run while the tree is alive
            // (PSRAM heap races with download/play buffers).
            std::string audio_path;
            std::string lyric_path;
            std::string cover_path;
            if (cJSON_IsString(audio_url) && audio_url->valuestring != nullptr &&
                audio_url->valuestring[0] != '\0') {
                audio_path = audio_url->valuestring;
            }
            if (cJSON_IsString(lyric_url) && lyric_url->valuestring != nullptr &&
                lyric_url->valuestring[0] != '\0') {
                lyric_path = lyric_url->valuestring;
            }
            if (cJSON_IsString(img_url) && img_url->valuestring != nullptr &&
                img_url->valuestring[0] != '\0') {
                cover_path = img_url->valuestring;
            }

            cJSON_Delete(response_json);
            response_json = nullptr;
            last_downloaded_data_.clear();
            last_downloaded_data_.shrink_to_fit();

            if (!audio_path.empty()) {
                ESP_LOGI(TAG, "Audio URL path: %s", audio_path.c_str());

                current_music_url_ = AppendMusicQuery(audio_path, media_query);

                if (!lyric_path.empty()) {
                    current_lyric_url_ = AppendMusicQuery(lyric_path, media_query);
                    ESP_LOGI(TAG, "Final Lyric URL: %s", current_lyric_url_.c_str());
                } else {
                    current_lyric_url_.clear();
                    ESP_LOGW(TAG, "No lyric URL found for this song");
                }

                if (!cover_path.empty()) {
                    current_cover_url_ = cover_path;
                    ESP_LOGI(TAG, "Cover pic URL: %s", current_cover_url_.c_str());
                } else {
                    current_cover_url_.clear();
                    ESP_LOGW(TAG, "No cover URL (pic) for this song");
                }

                ESP_LOGI(TAG, "Final Audio URL: %s", current_music_url_.c_str());
                ESP_LOGI(TAG, "Starting streaming playback for: %s", song_name.c_str());
                song_name_displayed_ = false;
                is_requesting_music_ = false;
                StartStreaming(current_music_url_);
                /* Lyric HTTP starts after audio stream is connected (see DownloadAudioStream)
                 * to avoid concurrent sockets exhausting / corrupting internal DRAM. */
                return true;
            }

            ESP_LOGE(TAG, "Audio URL not found or empty for song: %s", song_name.c_str());
            ESP_LOGE(TAG, "Failed to find music: 没有找到歌曲 '%s'", song_name.c_str());
            is_requesting_music_ = false;
            return false;
        } else {
            ESP_LOGE(TAG, "Failed to parse JSON response, len=%u first=%.*s",
                     static_cast<unsigned>(last_downloaded_data_.size()),
                     static_cast<int>(std::min<size_t>(128, last_downloaded_data_.size())),
                     last_downloaded_data_.c_str());
        }
    } else {
        ESP_LOGE(TAG, "Empty response from music API");
    }
    
    is_requesting_music_ = false;
    return false;
}



std::string Esp32Music::GetDownloadResult() {
    return last_downloaded_data_;
}

std::string Esp32Music::GetCoverUrl() const {
    return current_cover_url_;
}

void Esp32Music::YieldAudioChannelForMusicStream() {
    auto& app = Application::GetInstance();
    auto& audio = app.GetAudioService();
    const DeviceState state = app.GetDeviceState();
    if (state != kDeviceStateSpeaking &&
        state != kDeviceStateListening &&
        state != kDeviceStateConnecting) {
        return;
    }

    /* Let the current TTS sentence finish, then drop the UDP audio channel
     * before opening the QQ Music HTTP stream. Otherwise TTS UDP and music
     * TCP fight over the same WiFi radio and the spoken reply sounds broken. */
    if (state == kDeviceStateSpeaking) {
        ESP_LOGI(TAG, "Waiting for TTS playback before music HTTP stream");
        (void)audio.WaitForPlaybackQueueEmpty(4000);
    }

    ESP_LOGI(TAG, "Closing UDP audio channel before music HTTP stream");
    app.SwitchToIdle();
    for (int i = 0; i < 20 && app.GetDeviceState() != kDeviceStateIdle; ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    (void)audio.WaitForPlaybackQueueEmpty(200);
}

// 开始流式播放
bool Esp32Music::StartStreaming(const std::string& music_url) {
    if (music_url.empty()) {
        ESP_LOGE(TAG, "Music URL is empty");
        is_requesting_music_ = false;
        return false;
    }
    if (IsCurrentNetwork4G()) {
        is_requesting_music_ = false;
        ESP_LOGW(TAG, "Skip audio streaming on 4G network");
        return false;
    }

    YieldAudioChannelForMusicStream();
    
    ESP_LOGD(TAG, "Starting streaming for URL: %s", music_url.c_str());
    Application::GetInstance().GetAudioService().EnableWakeWordDetection(false);
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
    current_local_file_path_.clear();
    current_file_size_bytes_ = 0;
    
    // 停止之前的播放和下载
    is_downloading_ = false;
    is_playing_ = false;
    
    // 等待之前的线程完全结束
    if (download_thread_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            buffer_cv_.notify_all();  // 通知线程退出
        }
        download_thread_.join();
    }
    if (play_thread_.joinable()) {
        {
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            buffer_cv_.notify_all();  // 通知线程退出
        }
        play_thread_.join();
    }
    
    // 清空缓冲区
    ClearAudioBuffer();

    CleanupMp3Decoder();
    if (!InitializeMp3Decoder()) {
        ESP_LOGE(TAG, "Failed to initialize MP3 decoder for streaming");
        is_requesting_music_ = false;
        return false;
    }
    
    // 配置线程栈大小以避免栈溢出
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.stack_size = 24576; /* 12KB overflowed with 4KB RX buffer + HTTP */
    cfg.prio = 3;
    cfg.thread_name = "audio_stream";
    cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    esp_pthread_set_cfg(&cfg);
    
    // 开始下载线程
    is_downloading_ = true;
    download_thread_ = std::thread(&Esp32Music::DownloadAudioStream, this, music_url);
    vTaskDelay(pdMS_TO_TICKS(100));
    // 开始播放线程（会等待缓冲区有足够数据）
    is_playing_ = true;
    play_task_handle_.store(nullptr);
    play_thread_ = std::thread([this]() {
        play_task_handle_.store(xTaskGetCurrentTaskHandle());
        PlayAudioStream();
        play_task_handle_.store(nullptr);
    });
    
    ESP_LOGI(TAG, "Streaming threads started successfully");
    
    return true;
}

// 停止流式播放
bool Esp32Music::StopStreaming() {
    ESP_LOGI(TAG, "Stopping music streaming - current state: downloading=%d, playing=%d", 
            is_downloading_.load(), is_playing_.load());
    is_requesting_music_ = false;
    if (is_playing_.load() && !current_local_file_path_.empty() && current_play_time_ms_ > 0) {
        resumable_local_file_path_ = current_local_file_path_;
        resume_position_ms_ = static_cast<int>(current_play_time_ms_);
        ESP_LOGI(TAG, "Save local resume point: %d ms for %s", resume_position_ms_, resumable_local_file_path_.c_str());
    }

    // 解除暂停等待，确保线程能退出
    is_paused_ = false;
    pause_cv_.notify_all();

    // 立即设置停止标志
    is_downloading_ = false;
    is_playing_ = false;
    is_cover_running_ = false;
    is_lyric_running_ = false;


    // 强制通知所有等待的线程
    {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        buffer_cv_.notify_all();
    }

    // 等待线程结束，确保线程完全退出释放堆栈
    WaitForThreadsToFinish();

    // 强制清空音频缓冲区
    ClearAudioBuffer();
    
    // 给音频系统一点时间处理完最后的残留数据
    vTaskDelay(pdMS_TO_TICKS(50));
    
    // 重置采样率到原始值 (一般是 16000Hz)
    ResetSampleRate();
    
    // 再次给 I2S 总线一点时间稳定，避免采样率切换瞬间影响录音
    vTaskDelay(pdMS_TO_TICKS(50));
    
    auto& board = Board::GetInstance();
    if (board.IsPowerOffInProgress()) {
        ESP_LOGW(TAG, "StopStreaming: skip wake-word restore during power-off");
        CleanupMp3Decoder();
        ESP_LOGI(TAG, "Music streaming stop signal sent");
        return true;
    }
    auto* emote_display = vocat::GetVocatUiDisplay(board.GetDisplay());
    const bool can_listen =
        emote_display == nullptr ||
        (!emote_display->IsRingMenuVisible() &&
         !emote_display->IsMusicPageVisible() &&
         !emote_display->IsPicturePageVisible() &&
         !emote_display->IsClockPageVisible() &&
         !emote_display->IsSettingsPageVisible() &&
         !emote_display->IsIntimacyPageVisible() &&
         !emote_display->IsTelnetDictationPageVisible() &&
         !emote_display->IsOpenClawPageVisible() &&
         !emote_display->IsHourglassPageVisible());
    auto& audio_service = Application::GetInstance().GetAudioService();
    if (can_listen) {
        // 重新确保编解码器输入开启，以防其在切换过程中被关闭或进入低功耗。
        auto codec = board.GetAudioCodec();
        if (codec && !codec->input_enabled()) {
            codec->EnableInput(true);
            ESP_LOGI(TAG, "恢复音频编解码器输入以支持聆听");
        }
        audio_service.EnableWakeWordDetection(audio_service.IsAfeWakeWord());
    } else {
        audio_service.EnableWakeWordDetection(false);
        ESP_LOGI(TAG, "StopStreaming: keep wake word disabled on non-chat UI");
    }
    
    // 清空歌名显示
    // auto display = board.GetDisplay();
    // if (display) {
    //     display->SetMusicInfo("");  // 清空歌名显示
    //     ESP_LOGI(TAG, "Cleared song name display");
    // }
    
    // 清理全局FFT数据指针
    if (final_pcm_data_fft) {
        heap_caps_free(final_pcm_data_fft);
        final_pcm_data_fft = nullptr;
        final_pcm_data_fft_samples_ = 0;
    }
    CleanupMp3Decoder();
    ESP_LOGI(TAG, "Music streaming stop signal sent");
    return true;
}

bool Esp32Music::Pause()
{
    if (!is_playing_.load()) {
        return false;
    }
    if (is_paused_.exchange(true)) {
        return true;
    }
    if (auto* codec = Board::GetInstance().GetAudioCodec(); codec != nullptr) {
        codec->EnableOutput(false);
    }
    return true;
}

bool Esp32Music::Resume()
{
    if (!is_playing_.load()) {
        return false;
    }
    if (!is_paused_.exchange(false)) {
        return true;
    }
    if (auto* codec = Board::GetInstance().GetAudioCodec(); codec != nullptr) {
        codec->EnableOutput(true);
    }
    pause_cv_.notify_all();
    return true;
}
// 流式下载音频数据
void Esp32Music::DownloadAudioStream(const std::string& music_url) {
    ESP_LOGD(TAG, "Starting audio stream download from: %s", music_url.c_str());
    
    if (music_url.empty() || music_url.find("http") != 0) {
        ESP_LOGE(TAG, "Invalid URL format: %s", music_url.c_str());
        is_downloading_ = false;
        return;
    }
    
    // 添加断点续传相关变量
    size_t total_bytes_received = 0;
    size_t last_successful_position = 0;
    int consecutive_failures = 0;
    const int MAX_CONSECUTIVE_FAILURES = 3;
    
    const int max_retries = 5;
    int retry_count = 0;
    bool download_success = false;
    std::string current_url = music_url;
    int redirect_count = 0;
    const int max_redirects = 5;
    
    // 状态变量用于跟踪网络状况
    enum DownloadState {
        STATE_NORMAL,
        STATE_RECOVERING,
        STATE_FAILED
    };
    
    DownloadState download_state = STATE_NORMAL;
    
    while (retry_count < max_retries && !download_success && is_downloading_ && redirect_count < max_redirects) {
        if (retry_count > 0) {
            ESP_LOGI(TAG, "Retrying audio download (attempt %d of %d), last position: %d bytes", 
                    retry_count + 1, max_retries, last_successful_position);
            vTaskDelay(pdMS_TO_TICKS(1000 * retry_count));
        }
        
        auto network = Board::GetInstance().GetNetwork();
        auto http = network->CreateHttp(0);
        if (!http) {
            ESP_LOGE(TAG, "Failed to create HTTP client");
            retry_count++;
            continue;
        }
        
        // 设置基本请求头
        http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
        http->SetHeader("Accept", "audio/mpeg,audio/*;q=0.9,*/*;q=0.8");
        http->SetHeader("Connection", "close");
        
        // 首次请求不发 Range。部分音乐 CDN 对 "bytes=0-" 会返回 206 但出数据很慢，
        // 导致播放线程首缓冲超时；只有恢复下载时才请求断点续传。
        if (last_successful_position > 0 && download_state == STATE_RECOVERING) {
            std::string range_header = "bytes=" + std::to_string(last_successful_position) + "-";
            http->SetHeader("Range", range_header.c_str());
            ESP_LOGI(TAG, "Attempting resume from position: %d bytes", last_successful_position);
        }
        
        // 添加ESP32认证头
        add_auth_headers(http.get());
        
        ESP_LOGI(TAG, "Opening HTTP connection to: %s", current_url.c_str());
        if (!http->Open("GET", current_url)) {
            ESP_LOGE(TAG, "Failed to connect to music stream URL");
            http->Close();
            http.reset();
            vTaskDelay(pdMS_TO_TICKS(100));
            retry_count++;
            download_state = STATE_FAILED;
            continue;
        }

        int status_code = http->GetStatusCode();
        ESP_LOGI(TAG, "Audio stream HTTP status: %d", status_code);
        
        // 处理重定向
        if (status_code == 301 || status_code == 302 || status_code == 303 || 
            status_code == 307 || status_code == 308) {
            
            std::string location = http->GetResponseHeader("Location");
            ESP_LOGI(TAG, "Redirect received, Location header: %s", location.c_str());
            
            http->Close();
            http.reset();
            /* Let lwIP free the socket/mbox before opening the CDN connection. */
            vTaskDelay(pdMS_TO_TICKS(80));
            
            if (!location.empty()) {
                // 处理相对路径重定向
                if (location.find("http") != 0) {
                    size_t last_slash = current_url.find_last_of('/');
                    if (last_slash != std::string::npos) {
                        std::string base_url = current_url.substr(0, last_slash + 1);
                        if (location[0] == '/') {
                            size_t protocol_end = current_url.find("://");
                            if (protocol_end != std::string::npos) {
                                size_t domain_start = protocol_end + 3;
                                size_t domain_end = current_url.find('/', domain_start);
                                if (domain_end != std::string::npos) {
                                    base_url = current_url.substr(0, domain_end);
                                }
                            }
                            current_url = base_url + location;
                        } else {
                            current_url = base_url + location;
                        }
                    } else {
                        current_url = location;
                    }
                } else {
                    current_url = location;
                }
                
                redirect_count++;
                ESP_LOGI(TAG, "Following redirect to: %s (redirect %d of %d)", 
                         current_url.c_str(), redirect_count, max_redirects);
                continue;
            } else {
                ESP_LOGE(TAG, "Redirect received but no Location header found");
                retry_count++;
                continue;
            }
        }
        
        // 处理206 Partial Content（断点续传）
        if (status_code == 206) {
            ESP_LOGI(TAG, "Server accepted resume request (206 Partial Content)");
        }
        
        // 检查是否是成功的状态码
        if (status_code != 200 && status_code != 206) {
            ESP_LOGE(TAG, "HTTP GET failed with status code: %d", status_code);
            http->Close();
            retry_count++;
            download_state = STATE_FAILED;
            continue;
        }
        
        ESP_LOGI(TAG, "Started downloading audio stream, status: %d", status_code);

        // 分块读取音频数据（堆上分配，避免 PSRAM pthread 栈溢出）
        const size_t chunk_size = 4096;
        uint8_t* read_buf =
            static_cast<uint8_t*>(heap_caps_malloc(chunk_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (read_buf == nullptr) {
            ESP_LOGE(TAG, "Failed to allocate stream read buffer");
            http->Close();
            retry_count++;
            download_state = STATE_FAILED;
            continue;
        }
        size_t session_bytes_received = 0;
        bool connection_ok = true;
        consecutive_failures = 0;

        while (is_downloading_ && is_playing_ && connection_ok) {
            int bytes_read = http->Read(reinterpret_cast<char*>(read_buf), chunk_size);
            
            if (bytes_read > 0) {
                // 成功读取数据，重置失败计数
                consecutive_failures = 0;
                session_bytes_received += bytes_read;
                total_bytes_received += bytes_read;
                last_successful_position = total_bytes_received;
                download_state = STATE_NORMAL;
                
                // 创建音频数据块
                uint8_t* chunk_data = (uint8_t*)heap_caps_malloc(bytes_read, MALLOC_CAP_SPIRAM);
                if (!chunk_data) {
                    ESP_LOGE(TAG, "Failed to allocate memory for audio chunk");
                    connection_ok = false;
                    break;
                }
                memcpy(chunk_data, read_buf, bytes_read);
                
                // 等待缓冲区有空间
                {
                    std::unique_lock<std::mutex> lock(buffer_mutex_);
                    
                    // if (buffer_size_ > MAX_BUFFER_SIZE * 0.8) {
                    //     // 缓冲区使用率超过80%，减缓下载速度
                    //     std::this_thread::sleep_for(std::chrono::milliseconds(50));
                    // }

                    // 添加缓冲区管理策略
                    // if (buffer_size_ >= MAX_BUFFER_SIZE * 0.9) {
                    //     // 缓冲区接近满，暂停下载一小会儿让播放线程消耗
                    //     lock.unlock();
                    //     std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    //     lock.lock();
                    // }
                    
                    buffer_cv_.wait(lock, [this] { 
                        return buffer_size_ < MAX_BUFFER_SIZE || !is_downloading_; 
                    });
                    
                    if (is_downloading_) {
                        audio_buffer_.push(AudioChunk(chunk_data, bytes_read));
                        buffer_size_ += bytes_read;
                        
                        // 通知播放线程有新数据
                        buffer_cv_.notify_one();
                        
                        if (total_bytes_received <= MIN_BUFFER_SIZE) {
                            ESP_LOGI(TAG, "Initial audio buffer: received=%u buffer=%u target=%u",
                                     static_cast<unsigned>(total_bytes_received),
                                     static_cast<unsigned>(buffer_size_),
                                     static_cast<unsigned>(MIN_BUFFER_SIZE));
                        }
                        // 定期打印进度，但不要太频繁
                        if (total_bytes_received % (512 * 1024) == 0) {
                            ESP_LOGI(TAG, "Downloaded %d bytes total, buffer size: %d", 
                                    total_bytes_received, buffer_size_);
                        }
                    } else {
                        heap_caps_free(chunk_data);
                        break;
                    }
                }
                
            } else if (bytes_read == 0) {
                // 正常结束
                ESP_LOGI(TAG, "Audio stream download completed, total: %d bytes", total_bytes_received);
                download_success = true;
                break;
            } else if (bytes_read == -1) {
                // HTTP错误-1
                ESP_LOGW(TAG, "HTTP read returned -1 (likely connection issue)");
                consecutive_failures++;
                
                // 检查是否连续失败次数过多
                if (consecutive_failures >= MAX_CONSECUTIVE_FAILURES) {
                    ESP_LOGW(TAG, "Too many consecutive failures (%d), will try to resume", 
                            consecutive_failures);
                    
                    // 标记为恢复状态，下次重试时从当前位置续传
                    download_state = STATE_RECOVERING;
                    connection_ok = false;
                    break;
                }
                
                // 短暂延迟后重试读取
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                continue;
            } else {
                // 其他错误
                ESP_LOGE(TAG, "Failed to read audio data: error code %d", bytes_read);
                connection_ok = false;
                break;
            }
        }

        heap_caps_free(read_buf);
        read_buf = nullptr;
        
        http->Close();
        
        if (!download_success) {
            retry_count++;
            // 如果不是恢复状态，重置成功位置
            if (download_state != STATE_RECOVERING) {
                last_successful_position = 0;
            }
        }
    }
    
    if (!download_success) {
        ESP_LOGE(TAG, "Failed to download audio after %d attempts and %d redirects", 
                retry_count, redirect_count);
        Application::GetInstance().TriggerWakeWord(Lang::Strings::MUSIC_FETCH_FAILED);
    }

    is_downloading_ = false;
    
    // 通知播放线程下载完成
    {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        buffer_cv_.notify_all();
    }
    
    ESP_LOGI(TAG, "Audio stream download thread finished, total downloaded: %d bytes", 
            total_bytes_received);
}
// 流式播放音频数据
void Esp32Music::PlayAudioStream() {
    ESP_LOGI(TAG, "Starting audio stream playback");
        // 使用智能指针或确保单次释放的内存管理
    // 播放状态管理
    enum PlaybackState {
        PLAYBACK_PLAYING,
        PLAYBACK_BUFFERING,
        PLAYBACK_PAUSED,
        PLAYBACK_FINISHED
    };
    
    PlaybackState playback_state = PLAYBACK_BUFFERING;
    int buffer_starvation_count = 0;
    const int MAX_BUFFER_STARVATION = 10;  // 最多等待10次

    int16_t* pcm_buffer = nullptr;
    uint8_t* mp3_input_buffer = nullptr;
    
    // 分配内存
    pcm_buffer = (int16_t*)heap_caps_malloc(2304 * sizeof(int16_t), MALLOC_CAP_SPIRAM);
    mp3_input_buffer = (uint8_t*)heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    
    if (!pcm_buffer || !mp3_input_buffer) {
        ESP_LOGE(TAG, "Failed to allocate playback buffers");
        // 安全释放
        if (pcm_buffer) {
            heap_caps_free(pcm_buffer);
            pcm_buffer = nullptr;
        }
        if (mp3_input_buffer) {
            heap_caps_free(mp3_input_buffer);
            mp3_input_buffer = nullptr;
        }
        is_playing_ = false;
        return;
    }
    
   // 检查必要的组件
    auto codec = Board::GetInstance().GetAudioCodec();
    if (!codec) {
        ESP_LOGE(TAG, "Audio codec not available");
        // 直接清理并返回
        if (pcm_buffer) {
            heap_caps_free(pcm_buffer);
            pcm_buffer = nullptr;
        }
        if (mp3_input_buffer) {
            heap_caps_free(mp3_input_buffer);
            mp3_input_buffer = nullptr;
        }
        is_playing_ = false;
        return;
    }
    // 有时 codec 已创建但输出还没 enable（例如 audio service 尚未 Start 或被省电关闭）。
    // 这里尽量自愈：尝试启动并打开输出，失败再退出。
    if (!codec->output_enabled()) {
        ESP_LOGW(TAG, "Audio codec output disabled, trying to enable");
        codec->EnableOutput(true);
    }
    if (!codec->output_enabled()) {
        ESP_LOGE(TAG, "Audio codec not enabled (after retry)");
        if (pcm_buffer) {
            heap_caps_free(pcm_buffer);
            pcm_buffer = nullptr;
        }
        if (mp3_input_buffer) {
            heap_caps_free(mp3_input_buffer);
            mp3_input_buffer = nullptr;
        }
        is_playing_ = false;
        return;
    }
    
    if (!mp3_decoder_initialized_ || !mp3_decoder_) {
        ESP_LOGE(TAG, "MP3 decoder not initialized");
        // 直接清理并返回
        if (pcm_buffer) {
            heap_caps_free(pcm_buffer);
            pcm_buffer = nullptr;
        }
        if (mp3_input_buffer) {
            heap_caps_free(mp3_input_buffer);
            mp3_input_buffer = nullptr;
        }
        is_playing_ = false;
        return;
    }
     
    // 初始化时间跟踪变量
    current_play_time_ms_ = 0;
    last_frame_time_ms_ = 0;
    total_frames_decoded_ = 0;
    // 等待缓冲区有足够数据开始播放
    {
        std::unique_lock<std::mutex> lock(buffer_mutex_);
        // 使用超时等待，避免无限期阻塞
        const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        bool buffer_ready = false;
        while (!buffer_ready) {
            const auto now = std::chrono::steady_clock::now();
            if (now >= wait_deadline) {
                break;
            }
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(wait_deadline - now);
            const auto wait_slice = std::min<std::chrono::milliseconds>(remaining, std::chrono::seconds(5));
            buffer_ready = buffer_cv_.wait_for(lock, wait_slice, [this] {
                return buffer_size_ >= MIN_BUFFER_SIZE ||
                       (!is_downloading_ && !audio_buffer_.empty()) ||
                       !is_playing_;
            });
            if (!buffer_ready && is_downloading_) {
                ESP_LOGW(TAG, "Still waiting for initial buffer: %u/%u bytes",
                         static_cast<unsigned>(buffer_size_),
                         static_cast<unsigned>(MIN_BUFFER_SIZE));
            }
        }
        if (!buffer_ready) {
            ESP_LOGE(TAG, "Timeout waiting for initial buffer data: %u/%u bytes",
                     static_cast<unsigned>(buffer_size_),
                     static_cast<unsigned>(MIN_BUFFER_SIZE));
            is_playing_ = false;
            // 清理内存...
            if (pcm_buffer) {
                heap_caps_free(pcm_buffer);
                pcm_buffer = nullptr;
            }
            if (mp3_input_buffer) {
                heap_caps_free(mp3_input_buffer);
                mp3_input_buffer = nullptr;
            }
            return;
        }
        // 再次检查是否应该继续
        if (!is_playing_) {
            ESP_LOGI(TAG, "Playback stopped before starting");
            // 清理内存
            if (pcm_buffer) {
                heap_caps_free(pcm_buffer);
                pcm_buffer = nullptr;
            }
            if (mp3_input_buffer) {
                heap_caps_free(mp3_input_buffer);
                mp3_input_buffer = nullptr;
            }
            return;
        }
    }
    
    ESP_LOGI(TAG, "Starting playback with buffer size: %d", buffer_size_);
    
    size_t total_played = 0;
    int bytes_left = 0;
    uint8_t* read_ptr = nullptr;
    
    // 分配MP3输入缓冲区
    //mp3_input_buffer = (uint8_t*)heap_caps_malloc(8192, MALLOC_CAP_SPIRAM);
    if (!mp3_input_buffer) {
        ESP_LOGE(TAG, "Failed to allocate MP3 input buffer");
        is_playing_ = false;
        return;
    }
    
    // 标记是否已经处理过ID3标签
    bool id3_processed = false;
    bool change_onece = false;
    bool lyric_kickoff_done = false;
    int speaking_wait_ticks = 0;
    bool resume_pending = active_resume_target_ms_ > 0;
    int consecutive_sync_failures = 0;
    int consecutive_decode_failures = 0;
    constexpr int kMaxConsecutiveSyncFailures = 64;
    constexpr int kMaxInitialDecodeFailures = 8;
    constexpr int kMaxConsecutiveDecodeFailures = 32;
    if (resume_pending) {
        ESP_LOGI(TAG, "Resuming local playback from %d ms", active_resume_target_ms_);
    }
    while (is_playing_) {
        // 用户暂停：阻塞解码/播放循环，继续时从当前位置往下走
        if (is_paused_.load()) {
            std::unique_lock<std::mutex> lk(pause_mutex_);
            pause_cv_.wait(lk, [this] { return !is_paused_.load() || !is_playing_.load(); });
            if (!is_playing_.load()) {
                break;
            }
        }
        // 设备状态：说话中先等 TTS 说完，再播音乐；聆听中切 idle 后开播。
        auto& app = Application::GetInstance();
        DeviceState current_state = app.GetDeviceState();

        if (current_state == kDeviceStateSpeaking) {
            // Keep streaming/download alive; do not AbortSpeaking via SwitchToIdle.
            ++speaking_wait_ticks;
            if (speaking_wait_ticks == 1) {
                ESP_LOGI(TAG, "Waiting for device TTS to finish before music playback");
            }
            if (speaking_wait_ticks > 1200) { /* ~60s @ 50ms */
                ESP_LOGW(TAG, "TTS wait timeout, forcing idle for music playback");
                app.SwitchToIdle();
                speaking_wait_ticks = 0;
                vTaskDelay(pdMS_TO_TICKS(300));
                Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
            } else {
                vTaskDelay(pdMS_TO_TICKS(50));
            }
            continue;
        }
        speaking_wait_ticks = 0;

        if (current_state == kDeviceStateListening) {
            if (!change_onece) {
                change_onece = true;
            }
            ESP_LOGI(TAG, "Device is in listening state, switching to idle state for music playback");
            app.SwitchToIdle();
            ESP_LOGI(TAG, "Switched device to idle state for music playback");
            vTaskDelay(pdMS_TO_TICKS(300));
            Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::PERFORMANCE);
            continue;
        }

        if (current_state != kDeviceStateIdle) {
            ESP_LOGD(TAG, "Device state is %d, pausing music playback", current_state);
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        /* Start lyrics after TTS ends — avoid concurrent HTTP + small-stack parse mid-buffer. */
        if (!lyric_kickoff_done && !current_lyric_url_.empty() && !is_lyric_running_.load()) {
            lyric_kickoff_done = true;
            if (lyric_thread_.joinable()) {
                lyric_thread_.join();
            }
            {
                std::lock_guard<std::mutex> lock(lyrics_mutex_);
                lyrics_.clear();
                current_lyric_index_ = -1;
            }
            esp_pthread_cfg_t lyric_cfg = esp_pthread_get_default_config();
            lyric_cfg.stack_size = 24576;
            lyric_cfg.prio = 3;
            lyric_cfg.thread_name = "music_lyric";
            lyric_cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
            esp_pthread_set_cfg(&lyric_cfg);
            is_lyric_running_ = true;
            lyric_thread_ = std::thread(&Esp32Music::LyricDisplayThread, this);
            ESP_LOGI(TAG, "Lyric thread started after TTS (stack=24KB)");
        }
        
        // 设备状态检查通过，显示当前播放的歌名
        if (!song_name_displayed_ && !current_song_name_.empty()) {
            auto& board = Board::GetInstance();
            auto display = board.GetDisplay();
            // 优先把歌名同步到音乐页（自带标题区+CJK 字体），不再触发表情层
            // 的“说话气泡”，避免左上角循环刷新且缺字的歌名图标。
            auto* emote_display = vocat::GetVocatUiDisplay(display);
            if (emote_display != nullptr) {
                // Never touch LVGL from the audio play thread — schedule onto app loop.
                const std::string song = current_song_name_;
                const int duration_sec = total_duration_ms_ / 1000;
                Application::GetInstance().Schedule([emote_display, song, duration_sec]() {
                    emote_display->ShowMusicPage(true);
                    Application::GetInstance().Schedule([emote_display, song, duration_sec]() {
                        emote_display->SyncMusicPlayback(song, duration_sec, true);
                        ESP_LOGI(TAG, "Sync song name to music page: %s", song.c_str());
                    });
                });
            }
            song_name_displayed_ = true;

            // 根据显示模式启动相应的显示功能
            // if (display) {
            //     if (display_mode_ == DISPLAY_MODE_SPECTRUM) {
            //         display->start();
            //         ESP_LOGI(TAG, "Display start() called for spectrum visualization");
            //     } else {
            //         ESP_LOGI(TAG, "Lyrics display mode active, FFT visualization disabled");
            //     }
            // }
        }
        // 检查缓冲区状态
        {
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            if (audio_buffer_.empty() && buffer_size_ == 0 && !is_downloading_) {
                // 下载完成且缓冲区为空，播放结束
                ESP_LOGI(TAG, "Playback finished normally");
                playback_state = PLAYBACK_FINISHED;
                break;
            }
            
            // 检查缓冲区是否饥饿
            if (audio_buffer_.empty() || buffer_size_ < MIN_BUFFER_SIZE / 2) {
                if (playback_state == PLAYBACK_PLAYING) {
                    playback_state = PLAYBACK_BUFFERING;
                    buffer_starvation_count++;
                    ESP_LOGW(TAG, "Buffer starvation detected, count: %d, buffer size: %d", 
                            buffer_starvation_count, buffer_size_);
                }
            } else {
                playback_state = PLAYBACK_PLAYING;
                buffer_starvation_count = 0;
            }
            
            // 如果缓冲区饥饿次数过多，可能需要采取措施
            if (buffer_starvation_count >= MAX_BUFFER_STARVATION) {
                ESP_LOGW(TAG, "Too many buffer starvations, checking download state");
                if (is_downloading_) {
                    // 下载仍在进行，但数据没到达，可能是网络问题
                    ESP_LOGW(TAG, "Download is active but buffer is starving, waiting...");
                }
            }
        }

        // 如果需要更多MP3数据，从缓冲区读取
        if (bytes_left < 4096) {  // 保持至少4KB数据用于解码
            AudioChunk chunk;
            bool got_chunk = false;
            // 从缓冲区获取音频数据
            {
                std::unique_lock<std::mutex> lock(buffer_mutex_);
                if (audio_buffer_.empty()) {
                    if (!is_downloading_) {
                        // 下载完成且缓冲区为空，播放结束
                        ESP_LOGI(TAG, "Playback finished, total played: %d bytes", total_played);
                        playback_state = PLAYBACK_FINISHED;
                        break;
                    }
                     // 使用超时等待，避免无限期阻塞
                    auto wait_result = buffer_cv_.wait_for(lock, std::chrono::seconds(2));
                    
                    if (wait_result == std::cv_status::timeout) {
                        ESP_LOGW(TAG, "Timeout waiting for audio data");
                        // 检查是否应该继续
                        if (!is_downloading_) {
                            ESP_LOGI(TAG, "Download stopped, ending playback");
                            break;
                        }
                        // 继续等待下一轮
                        continue;
                    }
                    
                    if (audio_buffer_.empty()) {
                        continue;
                    }
                }
                
                chunk = audio_buffer_.front();
                audio_buffer_.pop();
                buffer_size_ -= chunk.size;
                got_chunk = true;
                // 通知下载线程缓冲区有空间
                buffer_cv_.notify_one();
            }
            
            // 将新数据添加到MP3输入缓冲区
            if (got_chunk && chunk.data && chunk.size > 0) {
                // 移动剩余数据到缓冲区开头
                if (bytes_left > 0 && read_ptr != mp3_input_buffer) {
                    memmove(mp3_input_buffer, read_ptr, bytes_left);
                }
                
                // 检查缓冲区空间
                size_t space_available = 8192 - bytes_left;
                size_t copy_size = std::min(chunk.size, space_available);
                
                // 复制新数据
                memcpy(mp3_input_buffer + bytes_left, chunk.data, copy_size);
                bytes_left += copy_size;
                read_ptr = mp3_input_buffer;
                
                // 检查并跳过ID3标签（仅在开始时处理一次）
                if (!id3_processed && bytes_left >= 10) {
                    size_t id3_skip = SkipId3Tag(read_ptr, bytes_left);
                    if (id3_skip > 0) {
                        read_ptr += id3_skip;
                        bytes_left -= id3_skip;
                        ESP_LOGI(TAG, "Skipped ID3 tag: %u bytes", (unsigned int)id3_skip);
                    }
                    id3_processed = true;
                }
                
                // 释放chunk内存
                heap_caps_free(chunk.data);
            }
        }
        
        // 尝试找到MP3帧同步
        int sync_offset = MP3FindSyncWord(read_ptr, bytes_left);
        if (sync_offset < 0) {
            ESP_LOGW(TAG, "No MP3 sync word found, skipping %d bytes", bytes_left);
            bytes_left = 0;
            consecutive_sync_failures++;
            if (consecutive_sync_failures >= kMaxConsecutiveSyncFailures) {
                ESP_LOGE(TAG, "Too many missing MP3 sync words, aborting current track: %s",
                         current_song_name_.c_str());
                is_downloading_ = false;
                buffer_cv_.notify_all();
                break;
            }
            continue;
        }
        consecutive_sync_failures = 0;
        
        // 跳过到同步位置
        if (sync_offset > 0) {
            read_ptr += sync_offset;
            bytes_left -= sync_offset;
        }

        if (!LooksLikeMp3FrameHeader(read_ptr, bytes_left)) {
            consecutive_decode_failures++;
            ESP_LOGW(TAG, "Invalid MP3 frame header, failures=%d, bytes_left=%d",
                     consecutive_decode_failures, bytes_left);
            if ((total_frames_decoded_ == 0 &&
                 consecutive_decode_failures >= kMaxInitialDecodeFailures) ||
                consecutive_decode_failures >= kMaxConsecutiveDecodeFailures) {
                ESP_LOGE(TAG, "Too many invalid MP3 frame headers, aborting current track: %s",
                         current_song_name_.c_str());
                is_downloading_ = false;
                buffer_cv_.notify_all();
                break;
            }
            if (bytes_left > 1) {
                read_ptr++;
                bytes_left--;
            } else {
                bytes_left = 0;
            }
            continue;
        }
        
        // 解码MP3帧
        int decode_result = MP3Decode(mp3_decoder_, &read_ptr, &bytes_left, pcm_buffer, 0);
        
        if (decode_result == 0) {
            consecutive_decode_failures = 0;
            // 解码成功，获取帧信息
            MP3GetLastFrameInfo(mp3_decoder_, &mp3_frame_info_);
            total_frames_decoded_++;
            
            // 基本的帧信息有效性检查，防止除零错误
            if (mp3_frame_info_.samprate == 0 || mp3_frame_info_.nChans == 0) {
                ESP_LOGW(TAG, "Invalid frame info: rate=%d, channels=%d, skipping", 
                        mp3_frame_info_.samprate, mp3_frame_info_.nChans);
                continue;
            }
            // 本地文件总时长：不做估算。若 .lrc 含 [length:..]，由 UI 侧显示。
            if ((total_frames_decoded_ & 0x07) == 0) {
                vTaskDelay(pdMS_TO_TICKS(1));
            } else {
                taskYIELD();
            }
            
            // 计算当前帧的持续时间(毫秒)
            int frame_duration_ms = (mp3_frame_info_.outputSamps * 1000) / 
                                  (mp3_frame_info_.samprate * mp3_frame_info_.nChans);
            
            // 更新当前播放时间
            current_play_time_ms_ += frame_duration_ms;

            // 本地文件总时长：不做估算。若 .lrc 含 [length:..]，由 UI 侧显示。
            if (resume_pending && current_play_time_ms_ < active_resume_target_ms_) {
                continue;
            } else if (resume_pending) {
                resume_pending = false;
                resume_position_ms_ = 0;
                resumable_local_file_path_.clear();
                ESP_LOGI(TAG, "Resume target reached at %lld ms", current_play_time_ms_);
            }
            
            ESP_LOGD(TAG, "Frame %d: time=%lldms, duration=%dms, rate=%d, ch=%d", 
                    total_frames_decoded_, current_play_time_ms_, frame_duration_ms,
                    mp3_frame_info_.samprate, mp3_frame_info_.nChans);
            
            // 更新歌词显示
            int buffer_latency_ms = 600; // 实测调整值
            UpdateLyricDisplay(current_play_time_ms_ + buffer_latency_ms);
            
            // 将PCM数据发送到Application的音频解码队列
            if (mp3_frame_info_.outputSamps > 0) {
                int16_t* final_pcm_data = pcm_buffer;
                int final_sample_count = mp3_frame_info_.outputSamps;
                std::vector<int16_t> mono_buffer;
                
                // 如果是双通道，转换为单通道混合
                if (mp3_frame_info_.nChans == 2) {
                    // 双通道转单通道：将左右声道混合
                    int stereo_samples = mp3_frame_info_.outputSamps;  // 包含左右声道的总样本数
                    int mono_samples = stereo_samples / 2;  // 实际的单声道样本数
                    
                    mono_buffer.resize(mono_samples);
                    
                    for (int i = 0; i < mono_samples; ++i) {
                        // 混合左右声道 (L + R) / 2
                        int left = pcm_buffer[i * 2];      // 左声道
                        int right = pcm_buffer[i * 2 + 1]; // 右声道
                        mono_buffer[i] = (int16_t)((left + right) / 2);
                    }
                    
                    final_pcm_data = mono_buffer.data();
                    final_sample_count = mono_samples;

                    ESP_LOGD(TAG, "Converted stereo to mono: %d -> %d samples", 
                            stereo_samples, mono_samples);
                } else if (mp3_frame_info_.nChans == 1) {
                    // 已经是单声道，无需转换
                    ESP_LOGD(TAG, "Already mono audio: %d samples", final_sample_count);
                } else {
                    ESP_LOGW(TAG, "Unsupported channel count: %d, treating as mono", 
                            mp3_frame_info_.nChans);
                }
                
                // 创建AudioStreamPacket
                AudioStreamPacket packet;
                packet.sample_rate = mp3_frame_info_.samprate;
                packet.frame_duration = 60;  // 使用Application默认的帧时长
                packet.timestamp = 0;
                
                // 将int16_t PCM数据转换为uint8_t字节数组
                size_t pcm_size_bytes = final_sample_count * sizeof(int16_t);
                packet.payload.resize(pcm_size_bytes);
                memcpy(packet.payload.data(), final_pcm_data, pcm_size_bytes);

                if (final_pcm_data_fft_samples_ < static_cast<size_t>(final_sample_count)) {
                    int16_t* resized_fft = (int16_t*)heap_caps_realloc(
                        final_pcm_data_fft,
                        final_sample_count * sizeof(int16_t),
                        MALLOC_CAP_SPIRAM
                    );
                    if (resized_fft == nullptr) {
                        ESP_LOGW(TAG, "Failed to resize FFT PCM buffer to %d samples", final_sample_count);
                        final_pcm_data_fft_samples_ = 0;
                    } else {
                        final_pcm_data_fft = resized_fft;
                        final_pcm_data_fft_samples_ = static_cast<size_t>(final_sample_count);
                    }
                }
                
                if (final_pcm_data_fft != nullptr &&
                    final_pcm_data_fft_samples_ >= static_cast<size_t>(final_sample_count)) {
                    memcpy(
                        final_pcm_data_fft,
                        final_pcm_data,
                        final_sample_count * sizeof(int16_t)
                    );
                }
                
                ESP_LOGD(TAG, "Sending %d PCM samples (%d bytes, rate=%d, channels=%d->1) to Application", 
                        final_sample_count, pcm_size_bytes, mp3_frame_info_.samprate, mp3_frame_info_.nChans);
                
                // 发送到Application的音频解码队列
                app.AddAudioData(std::move(packet));
                total_played += pcm_size_bytes;
                
                // 打印播放进度
                if (total_played % (128 * 1024) == 0) {
                    ESP_LOGI(TAG, "Played %d bytes, buffer size: %d", total_played, buffer_size_);
                }
            }
            
        } else {
            // 解码失败
            ESP_LOGW(TAG, "MP3 decode failed with error: %d", decode_result);
            consecutive_decode_failures++;
            if ((total_frames_decoded_ == 0 &&
                 consecutive_decode_failures >= kMaxInitialDecodeFailures) ||
                consecutive_decode_failures >= kMaxConsecutiveDecodeFailures) {
                ESP_LOGE(TAG, "Too many MP3 decode failures, aborting current track: %s",
                         current_song_name_.c_str());
                is_downloading_ = false;
                buffer_cv_.notify_all();
                break;
            }
            
            // 跳过一些字节继续尝试
            if (bytes_left > 1) {
                read_ptr++;
                bytes_left--;
            } else {
                bytes_left = 0;
            }
        }
    }
    
    // 清理
     // 安全释放内存
    if (pcm_buffer) {
        heap_caps_free(pcm_buffer);
        pcm_buffer = nullptr;
    }
    if (mp3_input_buffer) {
        heap_caps_free(mp3_input_buffer);
        mp3_input_buffer = nullptr;
    }
    
    // 清理全局FFT数据指针
    if (final_pcm_data_fft) {
        heap_caps_free(final_pcm_data_fft);
        final_pcm_data_fft = nullptr;
        final_pcm_data_fft_samples_ = 0;
    }
    
    const bool playback_finished_normally = (playback_state == PLAYBACK_FINISHED);
    const bool is_local_playback = !current_local_file_path_.empty();
    const std::string finished_song_name = current_song_name_;
    ESP_LOGI(TAG, "Audio stream playback finished, total played: %d bytes, finished=%d",
             total_played, playback_finished_normally ? 1 : 0);
    ESP_LOGI(TAG, "Performing basic cleanup from play thread");
    Board::GetInstance().SetPowerSaveLevel(PowerSaveLevel::LOW_POWER);
    
    // 停止播放标志
    is_playing_ = false;
    active_resume_target_ms_ = 0;
    resume_position_ms_ = 0;
    resumable_local_file_path_.clear();
    if (is_local_playback) {
        current_local_file_path_.clear();
    }
    
    // 只在频谱显示模式下才停止FFT显示
    // if (display_mode_ == DISPLAY_MODE_SPECTRUM) {
    //     auto& board = Board::GetInstance();
    //     auto display = board.GetDisplay();
    //     if (display) {
    //         display->stopFft();
    //         ESP_LOGI(TAG, "Stopped FFT display from play thread (spectrum mode)");
    //     }
    // } else {
    //     ESP_LOGI(TAG, "Not in spectrum mode, skipping FFT stop");
    // }
    ResetSampleRate();
    // 自然播完：在线音乐回 AI 聊天页；本地 SD 音乐留在音乐页。
    if (!is_local_playback) {
        Application::GetInstance().GetAudioService().EnableWakeWordDetection(true);
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    auto& app = Application::GetInstance();
    if (playback_finished_normally) {
        app.Schedule([is_local_playback, finished_song_name]() {
            auto& app = Application::GetInstance();
            auto* display = Board::GetInstance().GetDisplay();
            auto* emote_display = vocat::GetVocatUiDisplay(display);
            if (is_local_playback) {
                if (emote_display != nullptr) {
                    emote_display->SyncMusicPlayback(finished_song_name, -1, false);
                }
                app.GetAudioService().EnableWakeWordDetection(false);
                app.SwitchToIdle();
                ESP_LOGI(TAG, "Local playback finished, staying on music page");
                return;
            }
            if (emote_display != nullptr) {
                emote_display->EnterHomeChatFromRing();
            }
            app.SetChatRouteMode("xiaozhi");
            app.SendChatRouteUpdate();
            app.SwitchToIdle();
            app.ArmHomeChatIdle();
            ESP_LOGI(TAG, "Playback finished, returned to AI chat page");
        });
        return;
    }
    app.SwitchToIdle();
    ESP_LOGI(TAG, "Playback finished, switching to idle state");
}

// 清空音频缓冲区
void Esp32Music::ClearAudioBuffer() {
    std::lock_guard<std::mutex> lock(buffer_mutex_);
    
    while (!audio_buffer_.empty()) {
        AudioChunk chunk = audio_buffer_.front();
        audio_buffer_.pop();
        if (chunk.data) {
            heap_caps_free(chunk.data);
            chunk.data = nullptr;  // 避免悬空指针
        }
    }
    
    buffer_size_ = 0;
    ESP_LOGI(TAG, "Audio buffer cleared");
}

// 初始化MP3解码器
bool Esp32Music::InitializeMp3Decoder() {
    mp3_decoder_ = MP3InitDecoder();
    if (mp3_decoder_ == nullptr) {
        ESP_LOGE(TAG, "Failed to initialize MP3 decoder");
        mp3_decoder_initialized_ = false;
        return false;
    }
    
    mp3_decoder_initialized_ = true;
    ESP_LOGI(TAG, "MP3 decoder initialized successfully");
    return true;
}

// 清理MP3解码器
void Esp32Music::CleanupMp3Decoder() {
    if (mp3_decoder_ != nullptr) {
        MP3FreeDecoder(mp3_decoder_);
        mp3_decoder_ = nullptr;
    }
    mp3_decoder_initialized_ = false;
    ESP_LOGI(TAG, "MP3 decoder cleaned up");
}

// 重置采样率到原始值
void Esp32Music::ResetSampleRate() {
    auto& board = Board::GetInstance();
    auto codec = board.GetAudioCodec();
    if (codec && codec->original_output_sample_rate() > 0 && 
        codec->output_sample_rate() != codec->original_output_sample_rate()) {
        ESP_LOGI(TAG, "重置采样率：从 %d Hz 重置到原始值 %d Hz", 
                codec->output_sample_rate(), codec->original_output_sample_rate());
        if (codec->SetOutputSampleRate(-1)) {  // -1 表示重置到原始值
            ESP_LOGI(TAG, "成功重置采样率到原始值: %d Hz", codec->output_sample_rate());
        } else {
            ESP_LOGW(TAG, "无法重置采样率到原始值");
        }
    }
}

// 跳过MP3文件开头的ID3标签
size_t Esp32Music::SkipId3Tag(uint8_t* data, size_t size) {
    if (!data || size < 10) {
        return 0;
    }
    
    // 检查ID3v2标签头 "ID3"
    if (memcmp(data, "ID3", 3) != 0) {
        return 0;
    }
    
    // 计算标签大小（synchsafe integer格式）
    uint32_t tag_size = ((uint32_t)(data[6] & 0x7F) << 21) |
                        ((uint32_t)(data[7] & 0x7F) << 14) |
                        ((uint32_t)(data[8] & 0x7F) << 7)  |
                        ((uint32_t)(data[9] & 0x7F));
    
    // ID3v2头部(10字节) + 标签内容
    size_t total_skip = 10 + tag_size;
    
    // 确保不超过可用数据大小
    if (total_skip > size) {
        total_skip = size;
    }
    
    ESP_LOGI(TAG, "Found ID3v2 tag, skipping %u bytes", (unsigned int)total_skip);
    return total_skip;
}

// 下载歌词
bool Esp32Music::DownloadLyrics(const std::string& lyric_url) {
    ESP_LOGI(TAG, "Downloading lyrics from: %s", lyric_url.c_str());
    
    // 检查URL是否为空
    if (lyric_url.empty()) {
        ESP_LOGE(TAG, "Lyric URL is empty!");
        return false;
    }
    
    // 添加重试逻辑
    const int max_retries = 3;
    int retry_count = 0;
    bool success = false;
    std::string lyric_content;
    std::string current_url = lyric_url;
    int redirect_count = 0;
    const int max_redirects = 5;  // 最多允许5次重定向
    
    while (retry_count < max_retries && !success && redirect_count < max_redirects) {
        if (retry_count > 0) {
            ESP_LOGI(TAG, "Retrying lyric download (attempt %d of %d)", retry_count + 1, max_retries);
            // 重试前暂停一下
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        
        // 使用Board提供的HTTP客户端
        auto network = Board::GetInstance().GetNetwork();
        auto http = network->CreateHttp(0);
        if (!http) {
            ESP_LOGE(TAG, "Failed to create HTTP client for lyric download");
            retry_count++;
            continue;
        }
        
        // 设置基本请求头
        http->SetHeader("User-Agent", "ESP32-Music-Player/1.0");
        http->SetHeader("Accept", "text/plain");
        
        // 添加ESP32认证头
        add_auth_headers(http.get());
        
        // 打开GET连接
        if (!http->Open("GET", current_url)) {
            ESP_LOGE(TAG, "Failed to open HTTP connection for lyrics");
            // 移除delete http; 因为unique_ptr会自动管理内存
            retry_count++;
            continue;
        }
        
        // 检查HTTP状态码
        int status_code = http->GetStatusCode();
        ESP_LOGI(TAG, "Lyric download HTTP status code: %d", status_code);
        
        // 处理重定向 - 由于Http类没有GetHeader方法，我们只能根据状态码判断
        if (status_code == 301 || status_code == 302 || status_code == 303 || status_code == 307 || status_code == 308) {
            // 由于无法获取Location头，只能报告重定向但无法继续
            ESP_LOGW(TAG, "Received redirect status %d but cannot follow redirect (no GetHeader method)", status_code);
            http->Close();
            retry_count++;
            continue;
        }
        
        // 非200系列状态码视为错误
        if (status_code < 200 || status_code >= 300) {
            ESP_LOGE(TAG, "HTTP GET failed with status code: %d", status_code);
            http->Close();
            retry_count++;
            continue;
        }
        
        // 读取响应
        lyric_content.clear();
        char* buffer = static_cast<char*>(heap_caps_malloc(1024, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (buffer == nullptr) {
            ESP_LOGE(TAG, "Failed to allocate lyric read buffer");
            http->Close();
            retry_count++;
            continue;
        }
        int bytes_read;
        bool read_error = false;
        int total_read = 0;
        
        // 由于无法获取Content-Length和Content-Type头，我们不知道预期大小和内容类型
        ESP_LOGD(TAG, "Starting to read lyric content");
        
        while (true) {
            bytes_read = http->Read(buffer, 1023);
            // ESP_LOGD(TAG, "Lyric HTTP read returned %d bytes", bytes_read); // 注释掉以减少日志输出
            
            if (bytes_read > 0) {
                buffer[bytes_read] = '\0';
                lyric_content += buffer;
                total_read += bytes_read;
                
                // 定期打印下载进度 - 改为DEBUG级别减少输出
                if (total_read % 4096 == 0) {
                    ESP_LOGD(TAG, "Downloaded %d bytes so far", total_read);
                }
            } else if (bytes_read == 0) {
                // 正常结束，没有更多数据
                ESP_LOGD(TAG, "Lyric download completed, total bytes: %d", total_read);
                success = true;
                break;
            } else {
                // bytes_read < 0，可能是ESP-IDF的已知问题
                // 如果已经读取到了一些数据，则认为下载成功
                if (!lyric_content.empty()) {
                    ESP_LOGW(TAG, "HTTP read returned %d, but we have data (%d bytes), continuing", bytes_read, lyric_content.length());
                    success = true;
                    break;
                } else {
                    ESP_LOGE(TAG, "Failed to read lyric data: error code %d", bytes_read);
                    read_error = true;
                    break;
                }
            }
        }

        heap_caps_free(buffer);
        buffer = nullptr;
        
        http->Close();
        
        if (read_error) {
            retry_count++;
            continue;
        }
        
        // 如果成功读取数据，跳出重试循环
        if (success) {
            break;
        }
    }
    
    // 检查是否超过了最大重试次数
    if (retry_count >= max_retries) {
        ESP_LOGE(TAG, "Failed to download lyrics after %d attempts", max_retries);
        return false;
    }
    
    // 记录前几个字节的数据，帮助调试
    if (!lyric_content.empty()) {
        size_t preview_size = std::min(lyric_content.size(), size_t(50));
        std::string preview = lyric_content.substr(0, preview_size);
        ESP_LOGD(TAG, "Lyric content preview (%d bytes): %s", lyric_content.length(), preview.c_str());
    } else {
        ESP_LOGE(TAG, "Failed to download lyrics or lyrics are empty");
        return false;
    }
    
    ESP_LOGI(TAG, "Lyrics downloaded successfully, size: %d bytes", lyric_content.length());
    return ParseLyrics(lyric_content);
}

// 解析歌词
bool Esp32Music::ParseLyrics(const std::string& lyric_content) {
    ESP_LOGI(TAG, "Parsing lyrics content, size: %d bytes", lyric_content.size());
    
    std::vector<std::pair<int, std::string>> snapshot;
    int parsed_lines = 0;
    {
        // 使用锁保护lyrics_数组访问
        std::lock_guard<std::mutex> lock(lyrics_mutex_);
        lyrics_.clear();
    
    std::string lrc_text;
    
    // 首先尝试解析JSON格式
    if (lyric_content.find("{\"lyric\":") == 0) {
        ESP_LOGI(TAG, "Detected JSON format lyrics, extracting lyric field");
        
        try {
            // 简单的JSON解析，提取lyric字段
            size_t lyric_start = lyric_content.find("\"lyric\":\"");
            if (lyric_start != std::string::npos) {
                lyric_start += 9; // 跳过 "\"lyric\":\""
                size_t lyric_end = lyric_content.find("\"", lyric_start);
                if (lyric_end != std::string::npos) {
                    lrc_text = lyric_content.substr(lyric_start, lyric_end - lyric_start);
                    
                    // 处理转义字符
                    size_t pos = 0;
                    while ((pos = lrc_text.find("\\n", pos)) != std::string::npos) {
                        lrc_text.replace(pos, 2, "\n");
                        pos += 1;
                    }
                    
                    ESP_LOGI(TAG, "Extracted LRC text, size: %d bytes", lrc_text.size());
                }
            }
        } catch (const std::exception& e) {
            ESP_LOGW(TAG, "JSON parsing failed: %s", e.what());
        }
    } else {
        // 如果不是JSON，直接使用原内容
        lrc_text = lyric_content;
    }
    
    if (lrc_text.empty()) {
        ESP_LOGE(TAG, "No LRC text extracted");
        return false;
    }
    
    // 按行分割歌词内容
    std::istringstream stream(lrc_text);
    std::string line;
    
    while (std::getline(stream, line)) {
        // 去除行尾的回车符
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        
        // 跳过空行
        if (line.empty()) {
            continue;
        }
        
        ESP_LOGD(TAG, "Processing line: %s", line.c_str());
        
        // 解析LRC格式: [mm:ss.xx]歌词文本
        if (line.length() > 10 && line[0] == '[') {
            size_t close_bracket = line.find(']');
            if (close_bracket != std::string::npos && close_bracket > 1) {
                std::string time_str = line.substr(1, close_bracket - 1);
                std::string content = line.substr(close_bracket + 1);
                
                // 检查是否是元数据标签而不是时间戳
                // 元数据标签通常是 [ti:标题], [ar:艺术家], [al:专辑] 等
                size_t colon_pos = time_str.find(':');
                if (colon_pos != std::string::npos) {
                    std::string left_part = time_str.substr(0, colon_pos);
                    
                    // 检查冒号左边是否是字母（元数据标签）
                    bool is_metadata = false;
                    for (char c : left_part) {
                        if (isalpha(c)) {
                            is_metadata = true;
                            break;
                        }
                    }
                    
                    // 如果是元数据标签，跳过这一行
                    if (is_metadata) {
                        ESP_LOGD(TAG, "Skipping metadata: [%s]%s", time_str.c_str(), content.c_str());
                        continue;
                    }
                    
                    // 是时间格式，解析时间戳
                    try {
                        int minutes = std::stoi(left_part);
                        float seconds = std::stof(time_str.substr(colon_pos + 1));
                        int timestamp_ms = minutes * 60 * 1000 + (int)(seconds * 1000);
                        
                        // 去除歌词文本前后的空白字符
                        size_t first_non_space = content.find_first_not_of(" \t\r\n");
                        size_t last_non_space = content.find_last_not_of(" \t\r\n");
                        
                        if (first_non_space != std::string::npos) {
                            content = content.substr(first_non_space, last_non_space - first_non_space + 1);
                        } else {
                            content.clear();
                        }
                        
                        // 过滤“只有时间戳没有歌词文本”的空行
                        if (!content.empty()) {
                            lyrics_.push_back(std::make_pair(timestamp_ms, content));
                            parsed_lines++;
                        }
                        
                        if (!content.empty()) {
                            // 限制日志输出长度
                            size_t log_len = std::min(content.length(), size_t(30));
                            std::string log_text = content.substr(0, log_len);
                            ESP_LOGD(TAG, "Parsed lyric: [%02d:%06.3f] %s", 
                                    minutes, seconds, log_text.c_str());
                        }
                    } catch (const std::exception& e) {
                        ESP_LOGW(TAG, "Failed to parse time '%s': %s", time_str.c_str(), e.what());
                    }
                }
            }
        }
    }
    
        // 按时间戳排序
        std::sort(lyrics_.begin(), lyrics_.end());
        snapshot = lyrics_;
    }
    
    ESP_LOGI(TAG, "Successfully parsed %d lyric lines, total=%u",
             parsed_lines, static_cast<unsigned>(snapshot.size()));
    
    // 输出前几行歌词用于调试
    for (size_t i = 0; i < std::min(snapshot.size(), size_t(5)); i++) {
        int minutes = snapshot[i].first / 60000;
        int seconds = (snapshot[i].first % 60000) / 1000;
        int ms = snapshot[i].first % 1000;
        ESP_LOGI(TAG, "Lyric %d: [%02d:%02d.%03d] %s", 
                 i, minutes, seconds, ms, snapshot[i].second.c_str());
    }
    
    // 同步在线歌词到音乐页（如果音乐页已打开/即将打开）
    {
        auto& board = Board::GetInstance();
        auto* emote_display = vocat::GetVocatUiDisplay(board.GetDisplay());
        if (emote_display != nullptr) {
            emote_display->SetMusicLyricsFromTimestampedLines(snapshot);
        }
    }
    return !snapshot.empty();
}

// 歌词显示线程
void Esp32Music::LyricDisplayThread() {
    ESP_LOGI(TAG, "Lyric display thread started");
    
    if (!DownloadLyrics(current_lyric_url_)) {
        ESP_LOGE(TAG, "Failed to download or parse lyrics");
        is_lyric_running_ = false;
        return;
    }
    // 下载与解析完成后即可退出；播放线程每帧都会调用 UpdateLyricDisplay 驱动滚动。
    is_lyric_running_ = false;
    ESP_LOGI(TAG, "Lyric download finished");
}

void Esp32Music::UpdateLyricDisplay(int64_t current_time_ms) {
    std::lock_guard<std::mutex> lock(lyrics_mutex_);
    
    if (lyrics_.empty()) {
        return;
    }
    
    // 查找当前应该显示的歌词
    int new_lyric_index = -1;
    
    // 从当前歌词索引开始查找，提高效率
    int start_index = (current_lyric_index_.load() >= 0) ? current_lyric_index_.load() : 0;
    
    // 正向查找：找到最后一个时间戳小于等于当前时间的歌词
    for (int i = start_index; i < (int)lyrics_.size(); i++) {
        if (lyrics_[i].first <= current_time_ms) {
            new_lyric_index = i;
        } else {
            break;  // 时间戳已超过当前时间
        }
    }
    
    // 如果没有找到(可能当前时间比第一句歌词还早)，显示空
    if (new_lyric_index == -1) {
        new_lyric_index = -1;
    }
    
    // 如果歌词索引发生变化，更新显示
    if (new_lyric_index != current_lyric_index_) {
        current_lyric_index_ = new_lyric_index;
        
        // 音乐页歌词已由 EmoteDisplay 按真实进度同步滚动，这里不再往气泡刷歌词，
        // 否则会造成界面闪烁/叠加。
        ESP_LOGD(TAG, "Lyric index=%d at %lldms", (int)current_lyric_index_.load(), current_time_ms);
    }
}

// 删除复杂的认证初始化方法，使用简单的静态函数

// 删除复杂的类方法，使用简单的静态函数

/**
 * @brief 添加认证头到HTTP请求
 * @param http_client HTTP客户端指针
 * 
 * 添加的认证头包括：
 * - X-MAC-Address: 设备MAC地址
 * - X-Chip-ID: 设备芯片ID
 * - X-Timestamp: 当前时间戳
 * - X-Dynamic-Key: 动态生成的密钥
 */
// 删除复杂的AddAuthHeaders方法，使用简单的静态函数

// 删除复杂的认证验证和配置方法，使用简单的静态函数

// 显示模式控制方法实现
void Esp32Music::SetDisplayMode(DisplayMode mode) {
    DisplayMode old_mode = display_mode_.load();
    display_mode_ = mode;
    
    ESP_LOGI(TAG, "Display mode changed from %s to %s", 
            (old_mode == DISPLAY_MODE_SPECTRUM) ? "SPECTRUM" : "LYRICS",
            (mode == DISPLAY_MODE_SPECTRUM) ? "SPECTRUM" : "LYRICS");
}




bool Esp32Music::PlayLocalFile(const std::string& file_path) {
    // 检查文件是否存在
    struct stat st;
    if (stat(file_path.c_str(), &st) != 0) {
        ESP_LOGE(TAG, "File does not exist: %s", file_path.c_str());
        return false;
    }
    
    if (st.st_size == 0) {
        ESP_LOGE(TAG, "File is empty: %s", file_path.c_str());
        return false;
    }
    current_file_size_bytes_ = static_cast<size_t>(st.st_size);
    total_duration_ms_ = 0;

    if (!LooksLikePlayableMp3File(file_path)) {
        ESP_LOGE(TAG, "Reject invalid/corrupt MP3 before playback: %s", file_path.c_str());
        return false;
    }

    // 停止之前的播放
    StopStreaming();
    Application::GetInstance().PrepareForLocalMusicPlayback("PlayLocalFile");
    Application::GetInstance().GetAudioService().EnableWakeWordDetection(false);

    // 等待所有线程完全停止
    WaitForThreadsToFinish();

    // 清空缓冲区
    ClearAudioBuffer();

    // 重置MP3解码器
    CleanupMp3Decoder();
    if (!InitializeMp3Decoder()) {
        ESP_LOGE(TAG, "Failed to reinitialize MP3 decoder");
        return false;
    }
    // 配置线程栈大小
    esp_pthread_cfg_t cfg = esp_pthread_get_default_config();
    cfg.stack_size = 24576;
    cfg.prio = 3;
    cfg.thread_name = "file_reader";
    cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT; // 将堆栈分配到 PSRAM 中
    esp_pthread_set_cfg(&cfg);

    current_song_name_.clear();
    current_artist_name_.clear();
    // 本地播放时从路径提取文件名，供音乐页面显示
    size_t slash = file_path.find_last_of("/\\");
    std::string filename = (slash == std::string::npos) ? file_path : file_path.substr(slash + 1);
    size_t dot = filename.find_last_of('.');
    current_song_name_ = (dot == std::string::npos) ? filename : filename.substr(0, dot);
    current_artist_name_ = "";
    current_local_file_path_ = file_path;
    if (resume_position_ms_ > 0 && resumable_local_file_path_ == file_path) {
        active_resume_target_ms_ = resume_position_ms_;
    } else {
        active_resume_target_ms_ = 0;
    }
    // 启动文件读取线程
    is_downloading_ = true;
    is_playing_ = true;
    
    download_thread_ = std::thread([this, file_path]() {
        FileReadingTask(file_path);
    });

    // 配置播放线程栈大小
    cfg.stack_size = 24576;
    cfg.thread_name = "audio_player";
    cfg.stack_alloc_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT; // 将堆栈分配到 PSRAM 中
    esp_pthread_set_cfg(&cfg);

    play_thread_ = std::thread(&Esp32Music::PlayAudioStream, this);

    ESP_LOGI(TAG, "Local file playback started successfully");
    return true;
}
//优化文件读取任务
void Esp32Music::FileReadingTask(const std::string& file_path) {
    ESP_LOGI(TAG, "File reading thread started for: %s", file_path.c_str());
    
    FILE* file = nullptr;
    uint8_t* buffer = nullptr;
    
    file = fopen(file_path.c_str(), "rb");
    if (!file) {
        ESP_LOGE(TAG, "Failed to open file: %s, error: %s", 
                 file_path.c_str(), strerror(errno));
        is_downloading_ = false;
        return;
    }
    
    const size_t chunk_size = 2048;
    buffer = (uint8_t*)heap_caps_malloc(chunk_size, MALLOC_CAP_SPIRAM);
    if (!buffer) {
        ESP_LOGE(TAG, "Failed to allocate file read buffer");
        fclose(file);
        is_downloading_ = false;
        return;
    }
    
    size_t total_read = 0;
    
    while (is_downloading_ && is_playing_) {
        if (is_paused_.load()) {
            std::unique_lock<std::mutex> lk(pause_mutex_);
            pause_cv_.wait(lk, [this] { return !is_paused_.load() || !is_playing_.load() || !is_downloading_.load(); });
            if (!is_playing_.load() || !is_downloading_.load()) {
                break;
            }
        }
        size_t bytes_read = fread(buffer, 1, chunk_size, file);
        if (bytes_read == 0) {
            if (feof(file)) {
                ESP_LOGI(TAG, "File reading completed, total: %d bytes", total_read);
                break;
            } else if (ferror(file)) {
                ESP_LOGE(TAG, "File read error");
                break;
            }
        }
        
        // 创建音频数据块
        uint8_t* chunk_data = (uint8_t*)heap_caps_malloc(bytes_read, MALLOC_CAP_SPIRAM);
        if (!chunk_data) {
            ESP_LOGE(TAG, "Failed to allocate memory for audio chunk");
            break;
        }
        memcpy(chunk_data, buffer, bytes_read);
        
        // 添加到缓冲区
        {
            std::unique_lock<std::mutex> lock(buffer_mutex_);
            buffer_cv_.wait(lock, [this] { 
                return buffer_size_ < MAX_BUFFER_SIZE || !is_downloading_; 
            });
            
            if (is_downloading_) {
                audio_buffer_.push(AudioChunk(chunk_data, bytes_read));
                buffer_size_ += bytes_read;
                total_read += bytes_read;
                
                buffer_cv_.notify_one();
                
                if (total_read % (128 * 1024) == 0) {
                    ESP_LOGI(TAG, "Read %d bytes from file", total_read);
                }
            } else {
                // 如果停止下载，释放刚分配的内存
                heap_caps_free(chunk_data);
                break;
            }
        }
    }
    
    // 安全清理
    if (buffer) {
        heap_caps_free(buffer);
        buffer = nullptr;
    }
    if (file) {
        fclose(file);
        file = nullptr;
    }
    
    is_downloading_ = false;
    
    ESP_LOGI(TAG, "File reading finished, total bytes read: %d", total_read);
    
    // 通知播放线程下载完成
    {
        std::lock_guard<std::mutex> lock(buffer_mutex_);
        buffer_cv_.notify_all();
    }
}

void Esp32Music::WaitForThreadsToFinish() {
    auto join_or_detach = [](std::thread& th, const char* name) {
        if (!th.joinable()) {
            return;
        }
        try {
            th.join();
        } catch (const std::system_error& e) {
            ESP_LOGE(TAG, "Join %s thread failed (%d): %s; detaching",
                     name, e.code().value(), e.what());
            try {
                if (th.joinable()) {
                    th.detach();
                }
            } catch (...) {
                // Best effort; avoid throwing across C boundary.
            }
        } catch (...) {
            ESP_LOGE(TAG, "Join %s thread failed (unknown); detaching", name);
            try {
                if (th.joinable()) {
                    th.detach();
                }
            } catch (...) {
            }
        }
    };

    // 等待下载线程结束
    if (download_thread_.joinable()) {
        ESP_LOGI(TAG, "Waiting for download thread to finish...");
        
        is_downloading_ = false;
        
        {
            std::lock_guard<std::mutex> lock(buffer_mutex_);
            buffer_cv_.notify_all();
        }
        
        join_or_detach(download_thread_, "download");
        ESP_LOGI(TAG, "Download thread finished");
    }
    
    // 等待播放线程结束 — never join ourselves (deadlock / crash).
    if (play_thread_.joinable()) {
        const TaskHandle_t play_handle = play_task_handle_.load();
        const bool called_from_play =
            play_handle != nullptr && play_handle == xTaskGetCurrentTaskHandle();
        if (called_from_play) {
            ESP_LOGW(TAG, "StopStreaming called from play thread — detaching instead of join");
            is_playing_ = false;
            {
                std::lock_guard<std::mutex> lock(buffer_mutex_);
                buffer_cv_.notify_all();
            }
            try {
                play_thread_.detach();
            } catch (...) {
            }
            play_task_handle_.store(nullptr);
        } else {
            ESP_LOGI(TAG, "Waiting for playback thread to finish...");
            is_playing_ = false;
            {
                std::lock_guard<std::mutex> lock(buffer_mutex_);
                buffer_cv_.notify_all();
            }
            join_or_detach(play_thread_, "playback");
            play_task_handle_.store(nullptr);
            ESP_LOGI(TAG, "Playback thread finished");
        }
    }
    // 等待歌词线程结束
    if (lyric_thread_.joinable()) {
        ESP_LOGI(TAG, "Waiting for lyric thread to finish");
        join_or_detach(lyric_thread_, "lyric");
       
        ESP_LOGI(TAG, "Lyric thread finished");
    }

    // 等待封面线程结束
    if (cover_thread_.joinable()) {
        ESP_LOGI(TAG, "Waiting for cover thread to finish");
        is_cover_running_ = false;
        join_or_detach(cover_thread_, "cover");
        ESP_LOGI(TAG, "Cover thread finished");
    }
}
// 添加安全检查方法
void Esp32Music::SafeMemoryCleanup() {
    if (!memory_cleaned_.exchange(true)) {
        // 只执行一次清理
        ClearAudioBuffer();
        CleanupMp3Decoder();
        // 清理封面数据
        if (final_pcm_data_fft) {
            heap_caps_free(final_pcm_data_fft);
            final_pcm_data_fft = nullptr;
            final_pcm_data_fft_samples_ = 0;
        }
    }
}

static std::string BuildMusicApiSearchUrl(const std::string& base_url,
                                          const std::string& song_name,
                                          const std::string& artist_name,
                                          bool* search_by_singer)
{
    if (search_by_singer != nullptr) {
        *search_by_singer = song_name.empty() && !artist_name.empty();
    }
    if (!song_name.empty()) {
        return base_url + "&name=" + url_encode(song_name);
    }
    if (!artist_name.empty()) {
        return base_url + "&singer&name=" + url_encode(artist_name);
    }
    return base_url;
}

static std::string NormalizeSongMatchKey(std::string s)
{
    s.erase(std::remove_if(s.begin(), s.end(), [](unsigned char c) { return std::isspace(c); }), s.end());
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    const size_t paren = s.find('(');
    if (paren != std::string::npos) {
        s.resize(paren);
    }
    static const char k_cn_lparen[] = "（";
    const size_t paren_cn = s.find(k_cn_lparen);
    if (paren_cn != std::string::npos) {
        s.resize(paren_cn);
    }
    return s;
}

static int ScoreSongTitleMatch(const std::string& title, const std::string& query)
{
    if (query.empty()) {
        return 0;
    }
    const std::string t = NormalizeSongMatchKey(title);
    const std::string q = NormalizeSongMatchKey(query);
    if (t.empty() || q.empty()) {
        return -1;
    }
    if (t == q) {
        return 100;
    }
    // 优先 studio 版：歌名后接 (Live)/（Live）降权
    const bool title_is_live =
        (title.find("(Live)") != std::string::npos) || (title.find("（Live）") != std::string::npos) ||
        (title.find("Live") != std::string::npos);
    if (t.find(q) != std::string::npos) {
        return title_is_live ? 75 : 85;
    }
    if (q.find(t) != std::string::npos && t.size() >= 2) {
        return 60;
    }
    return -1;
}

static cJSON* select_song_from_results(cJSON* response_json,
                                       const std::string& artist_name,
                                       const std::string& song_name)
{
    if (!response_json || !cJSON_IsArray(response_json)) {
        return nullptr;
    }

    const int array_size = cJSON_GetArraySize(response_json);
    if (array_size == 0) {
        return nullptr;
    }

    cJSON* best_item = nullptr;
    int best_score = -1;
    int best_index = -1;
    int index = 0;

    cJSON* item = nullptr;
    cJSON_ArrayForEach(item, response_json) {
        cJSON* artist_json = cJSON_GetObjectItem(item, "singer");
        cJSON* title_json = cJSON_GetObjectItem(item, "name");
        if (!cJSON_IsString(title_json)) {
            ++index;
            continue;
        }

        const std::string title = title_json->valuestring;
        const std::string singers = cJSON_IsString(artist_json) ? artist_json->valuestring : "";
        int score = 0;

        if (!artist_name.empty()) {
            if (singers.find(artist_name) == std::string::npos) {
                ++index;
                continue;
            }
            score += 20;
        }

        if (!song_name.empty()) {
            const int title_score = ScoreSongTitleMatch(title, song_name);
            if (title_score < 0) {
                ++index;
                continue;
            }
            score += title_score;
        } else if (!artist_name.empty()) {
            score += 1;
        }

        if (score > best_score) {
            best_score = score;
            best_item = item;
            best_index = index;
        }
        ++index;
    }

    if (best_item != nullptr) {
        cJSON* picked_title = cJSON_GetObjectItem(best_item, "name");
        cJSON* picked_singer = cJSON_GetObjectItem(best_item, "singer");
        ESP_LOGI(TAG,
                 "Picked music result[%d] score=%d query_song=%s query_artist=%s -> %s / %s",
                 best_index,
                 best_score,
                 song_name.c_str(),
                 artist_name.c_str(),
                 cJSON_IsString(picked_title) ? picked_title->valuestring : "?",
                 cJSON_IsString(picked_singer) ? picked_singer->valuestring : "?");
        return best_item;
    }

    if (!artist_name.empty()) {
        cJSON_ArrayForEach(item, response_json) {
            cJSON* artist_json = cJSON_GetObjectItem(item, "singer");
            if (cJSON_IsString(artist_json) &&
                std::string(artist_json->valuestring).find(artist_name) != std::string::npos) {
                ESP_LOGW(TAG, "No title match for '%s', fallback to first artist hit", song_name.c_str());
                return item;
            }
        }
    }

    ESP_LOGW(TAG, "No match for song='%s' artist='%s', use API first result",
             song_name.c_str(), artist_name.c_str());
    return cJSON_GetArrayItem(response_json, 0);
}

// 网络监控线程
void Esp32Music::NetworkMonitorThread() {
    ESP_LOGI(TAG, "Network monitor thread started");
    
    int consecutive_failures = 0;
    const int MAX_FAILURES = 5;
    
    while (is_playing_ && is_downloading_) {
        std::this_thread::sleep_for(std::chrono::seconds(2));
        
        // 检查网络连接
        if (!CheckNetworkConnection()) {
            consecutive_failures++;
            ESP_LOGW(TAG, "Network check failed %d times", consecutive_failures);
            
            if (consecutive_failures >= MAX_FAILURES && !network_recovery_in_progress_) {
                ESP_LOGW(TAG, "Network seems disconnected, attempting recovery");
                network_recovery_in_progress_ = true;
                
                // 这里可以添加网络恢复逻辑，比如：
                // 1. 重新初始化WiFi
                // 2. 等待网络恢复
                // 3. 重新开始下载（从断点）
                network_recovery_in_progress_ = false;
                consecutive_failures = 0;
            }
        } else {
            consecutive_failures = 0;
        }
    }
    
    ESP_LOGI(TAG, "Network monitor thread finished");
}

bool Esp32Music::CheckNetworkConnection() {
    auto network = Board::GetInstance().GetNetwork();
    if (!network) {
        return false;
    }
    
    // 简单的ping测试（可以根据需要实现）
    // 这里简化处理，返回网络接口是否活跃
    return false;
}
