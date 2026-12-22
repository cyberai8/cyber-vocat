#include "dictation_forward.h"
#include "settings.h"
#include "psram_task.h"

#include <sdkconfig.h>

#include <cJSON.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <string_view>

#include <arpa/inet.h>
#include <errno.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {
constexpr const char* TAG = "DictationFwd";
constexpr int kQueueLen = 8;
constexpr int kWorkerStack = 6144;

QueueHandle_t g_queue = nullptr;
std::atomic<bool> g_enabled{false};
std::atomic<uint32_t> g_seq{0};

static std::string EffectiveHost()
{
    Settings st("dictation", false);
    std::string h = st.GetString("pc_host");
#if defined(CONFIG_DICTATION_FORWARD_DEFAULT_HOST)
    if (h.empty() && CONFIG_DICTATION_FORWARD_DEFAULT_HOST[0] != '\0') {
        h = CONFIG_DICTATION_FORWARD_DEFAULT_HOST;
    }
#endif
    return h;
}

/** Cloud may reuse type "stt" for tool-status lines; do not TCP-forward those. */
static bool ShouldTcpForwardUserStt(const std::string& t)
{
    static constexpr std::string_view kSkipPrefixes[] = {
        "正在调用工具",
        "Calling tool",
    };
    for (std::string_view p : kSkipPrefixes) {
        if (t.size() >= p.size() && t.compare(0, p.size(), p) == 0) {
            return false;
        }
    }
    return true;
}

static int EffectivePort()
{
    Settings st("dictation", false);
    int p = st.GetInt("pc_port", 0);
    if (p > 0 && p <= 65535) {
        return p;
    }
#if defined(CONFIG_DICTATION_FORWARD_DEFAULT_PORT)
    return CONFIG_DICTATION_FORWARD_DEFAULT_PORT;
#else
    return 2323;
#endif
}

static void CloseFd(int& fd)
{
    if (fd >= 0) {
        close(fd);
        fd = -1;
    }
}

static bool EnsureConnected(int& fd, std::string& cur_host, int& cur_port,
                            const std::string& want_host, int want_port)
{
    if (want_host.empty() || want_port <= 0 || want_port > 65535) {
        CloseFd(fd);
        cur_host.clear();
        cur_port = 0;
        return false;
    }
    if (fd >= 0 && cur_host == want_host && cur_port == want_port) {
        return true;
    }
    // Target changed: reconnect.
    CloseFd(fd);
    cur_host = want_host;
    cur_port = want_port;

    char port_buf[8];
    snprintf(port_buf, sizeof(port_buf), "%d", want_port);

    struct addrinfo hints {};
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_INET;

    struct addrinfo* res = nullptr;
    int gai = getaddrinfo(want_host.c_str(), port_buf, &hints, &res);
    if (gai != 0 || res == nullptr) {
        ESP_LOGW(TAG, "getaddrinfo(%s:%s) failed: %d", want_host.c_str(), port_buf, gai);
        return false;
    }

    fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        ESP_LOGW(TAG, "socket errno=%d", errno);
        freeaddrinfo(res);
        return false;
    }

    // Lower latency: disable Nagle.
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    struct timeval tv {};
    tv.tv_sec = 3;
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    if (connect(fd, res->ai_addr, res->ai_addrlen) != 0) {
        ESP_LOGW(TAG, "connect %s:%d errno=%d", want_host.c_str(), want_port, errno);
        CloseFd(fd);
        freeaddrinfo(res);
        return false;
    }
    freeaddrinfo(res);
    return true;
}

static bool TcpSendOnFd(int& fd, const void* data, size_t len)
{
    if (fd < 0 || data == nullptr || len == 0) {
        return false;
    }
    const char* p = static_cast<const char*>(data);
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(fd, p + off, len - off, 0);
        if (n <= 0) {
            ESP_LOGW(TAG, "send errno=%d", errno);
            CloseFd(fd);
            return false;
        }
        off += static_cast<size_t>(n);
    }
    return true;
}

static void Worker(void* /*arg*/)
{
    int fd = -1;
    std::string cur_host;
    int cur_port = 0;

    for (;;) {
        char* line = nullptr;
        if (xQueueReceive(g_queue, &line, portMAX_DELAY) != pdTRUE || line == nullptr) {
            continue;
        }

        const std::string host = EffectiveHost();
        const int port = EffectivePort();
        if (host.empty()) {
            ESP_LOGD(TAG, "skip send: pc_host empty");
            free(line);
            continue;
        }

        const size_t len = strlen(line);
        if (!EnsureConnected(fd, cur_host, cur_port, host, port) ||
            !TcpSendOnFd(fd, line, len)) {
            // Retry once: reconnect then send.
            if (EnsureConnected(fd, cur_host, cur_port, host, port)) {
                (void)TcpSendOnFd(fd, line, len);
            }
        }
        free(line);
    }
}

}  // namespace

bool DictationUsesCloudRelay()
{
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
    return true;
#else
    return false;
#endif
}

void DictationForwardInit()
{
    if (g_queue != nullptr) {
        return;
    }
    g_queue = xQueueCreate(kQueueLen, sizeof(char*));
    if (g_queue == nullptr) {
        ESP_LOGE(TAG, "queue create failed");
        return;
    }
    const BaseType_t ok = CreatePsramStackTask(Worker, "dict_fwd", kWorkerStack, nullptr, 5, nullptr);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "task create failed");
    }
}

void DictationForwardSetEnabled(bool enabled)
{
    g_enabled.store(enabled, std::memory_order_release);
    if (enabled) {
        const std::string host = EffectiveHost();
        ESP_LOGI(TAG, "forward enabled (pc_host=%s port=%d)", host.c_str(), EffectivePort());
        if (host.empty()) {
            ESP_LOGW(TAG, "pc_host empty: STT will not be TCP-sent; set NVS dictation/pc_host or "
                          "menuconfig Dictation TCP forward default host");
        }
    } else {
        ESP_LOGI(TAG, "forward disabled");
    }
}

bool DictationForwardIsEnabled()
{
    return g_enabled.load(std::memory_order_acquire);
}

bool DictationForwardHasPcTarget()
{
    return !EffectiveHost().empty();
}

std::string DictationForwardGetPcHost()
{
    return EffectiveHost();
}

int DictationForwardGetPcPort()
{
    return EffectivePort();
}

void DictationForwardSetPcTarget(const std::string& host, int port)
{
    Settings st("dictation", true);
    if (!host.empty()) {
        st.SetString("pc_host", host);
    }
    if (port > 0 && port <= 65535) {
        st.SetInt("pc_port", port);
    }
}

void DictationForwardEnqueueStt(const std::string& utf8_text, bool is_final)
{
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
    (void)utf8_text;
    (void)is_final;
    return;
#endif
    if (!g_enabled.load(std::memory_order_acquire)) {
        return;
    }
    if (g_queue == nullptr) {
        return;
    }
    if (EffectiveHost().empty()) {
        return;
    }
    if (!ShouldTcpForwardUserStt(utf8_text)) {
        return;
    }

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return;
    }
    cJSON_AddNumberToObject(root, "v", 1);
    cJSON_AddStringToObject(root, "text", utf8_text.c_str());
    cJSON_AddNumberToObject(root, "seq", static_cast<double>(++g_seq));
    cJSON_AddBoolToObject(root, "final", is_final ? (cJSON_bool)1 : (cJSON_bool)0);

    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == nullptr) {
        return;
    }

    const size_t jl = strlen(json);
    char* line = static_cast<char*>(malloc(jl + 2));
    if (line == nullptr) {
        cJSON_free(json);
        return;
    }
    memcpy(line, json, jl);
    line[jl] = '\n';
    line[jl + 1] = '\0';
    cJSON_free(json);

    if (xQueueSend(g_queue, &line, 0) != pdTRUE) {
        ESP_LOGW(TAG, "queue full, drop stt");
        free(line);
    }
}

void DictationForwardEnqueueControl(const std::string& event)
{
#if defined(CONFIG_DICTATION_RELAY_VIA_CLOUD) && CONFIG_DICTATION_RELAY_VIA_CLOUD
    (void)event;
    return;
#endif
    if (!g_enabled.load(std::memory_order_acquire)) {
        return;
    }
    if (g_queue == nullptr) {
        return;
    }
    if (EffectiveHost().empty()) {
        return;
    }
    if (event.empty()) {
        return;
    }

    cJSON* root = cJSON_CreateObject();
    if (root == nullptr) {
        return;
    }
    cJSON_AddNumberToObject(root, "v", 1);
    cJSON_AddStringToObject(root, "type", "control");
    cJSON_AddStringToObject(root, "event", event.c_str());
    cJSON_AddNumberToObject(root, "seq", static_cast<double>(++g_seq));

    char* json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (json == nullptr) {
        return;
    }

    const size_t jl = strlen(json);
    char* line = static_cast<char*>(malloc(jl + 2));
    if (line == nullptr) {
        cJSON_free(json);
        return;
    }
    memcpy(line, json, jl);
    line[jl] = '\n';
    line[jl + 1] = '\0';
    cJSON_free(json);

    if (xQueueSend(g_queue, &line, 0) != pdTRUE) {
        ESP_LOGW(TAG, "queue full, drop control");
        free(line);
    }
}

std::string DictationForwardGetPcDisplayMode()
{
    Settings st("dictation", false);
    const std::string m = st.GetString("pc_display_mode");
    if (m == "inject" || m == "both") {
        return m;
    }
    return "subtitle";
}

void DictationForwardSetPcDisplayMode(const std::string& mode)
{
    Settings st("dictation", true);
    std::string v = "subtitle";
    if (mode == "inject" || mode == "both") {
        v = mode;
    }
    st.SetString("pc_display_mode", v);
}
