#ifndef MUSIC_H
#define MUSIC_H

#include <string>

class Music {
public:
 // 显示模式控制 - 移动到public区域
    enum DisplayMode {
        DISPLAY_MODE_SPECTRUM = 0,  // 默认显示频谱
        DISPLAY_MODE_LYRICS = 1     // 显示歌词
    };
    virtual ~Music() = default;  // 添加虚析构函数
    
    virtual bool Download(const std::string& song_name, const std::string& artist_name = "") = 0;
    virtual std::string GetDownloadResult() = 0;
    
    // 新增流式播放相关方法
    virtual bool StartStreaming(const std::string& music_url) = 0;
    virtual bool StopStreaming() = 0;  // 停止流式播放
    virtual size_t GetBufferSize() const = 0;
    virtual bool IsDownloading() const = 0;
    virtual int16_t* GetAudioData() = 0;
    virtual bool MusicPlaying()=0;
    virtual bool PlayLocalFile(const std::string& file_path)=0;
    virtual DisplayMode GetDisplayMode() const = 0;
    virtual int GetTotalDuration() const =0;
    /**
     * 返回当前真实音频播放进度，单位毫秒。
     * 与"软件 1Hz 计时器"不同，这个值跟随 MP3 解码帧实时累计，
     * 已经在内部对解码 → 扬声器之间的 PCM 缓冲做了延迟补偿，
     * 适合直接用于驱动歌词同步。未实现的派生类返回 -1。
     */
    virtual int64_t GetPlayedTimeMs() const { return -1; }
    // 暂停/继续：用于“暂停后从当前位置继续播放”。
    // 默认未实现返回 false；实现类可用 IsPaused() 区分暂停与停止。
    virtual bool Pause() { return false; }
    virtual bool Resume() { return false; }
    virtual bool IsPaused() const { return false; }
    // 音乐请求期（解析/重试/拿链接阶段）：用于屏蔽“中途插话”。
    // 与 IsDownloading() 不同，它覆盖从开始请求 API 到成功开始播放/最终失败的整个阶段。
    virtual bool IsRequestingMusic() const { return false; }
    virtual std::string Get_song_name() = 0;
    virtual std::string Get_artist_name() = 0;
    virtual void ResetSampleRate() = 0;
    /** Local SD file path is active (not HTTP stream). */
    virtual bool IsLocalPlayback() const { return false; }
    /** Online HTTP stream is playing or buffering. */
    virtual bool IsOnlinePlayback() const { return false; }
    virtual std::string GetCoverUrl() const { return {}; }
};

#endif // MUSIC_H 