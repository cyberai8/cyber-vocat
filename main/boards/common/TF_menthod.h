#ifndef _TF_MENTHOD_H_
#define _TF_MENTHOD_H_
#include <stdio.h>
#include <string>
#include <string.h>
#include <dirent.h>
#include <strings.h>
#include <vector>
#include <sys/stat.h>
#include <sys/types.h>
#include <errno.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_err.h"
#include "esp_vfs.h"
#include "esp_vfs_fat.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
#include "boards/common/esp32_music.h"
#define MOUNT_POINT              "/sdcard"
// 默认从 SD 卡的 music/ 目录读取本地歌曲（可按需改成其他目录）
#define MUSIC_DIR                "/sdcard"
#define EXAMPLE_MAX_CHAR_SIZE    256
#define ESP_FAIL -1
esp_err_t s_example_write_file(const char *path, char *data);
esp_err_t s_example_read_file(const char *path);
esp_err_t Get_random_mp3_file();
std::string Get_mp3_files_json(); 
esp_err_t TF_InitMp3Cache();
/** Returns true when /sdcard is mounted and accessible. */
bool TF_IsSdCardMounted();
std::vector<std::string> TF_GetMp3TrackNames();

// 定义MP3文件信息结构体
struct Mp3FileInfo {
    std::string filename;    // 文件名（不含扩展名）
    size_t filesize;        // 文件大小
    std::string longname;   // 完整文件路径
};

// 辅助函数：获取长文件名
std::string GetLongFileName(const char* dirPath, const char* shortName);
bool TF_Music_play(std::string music_name);
bool TF_Music_play_async(const std::string& music_name);
void SyncMusicUiForCurrentTrack();
#endif
