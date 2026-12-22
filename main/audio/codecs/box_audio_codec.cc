#include "box_audio_codec.h"

#include <esp_log.h>
#include <esp_codec_dev.h>
#include <sdkconfig.h>
#include <driver/i2c_master.h>
#include <driver/i2s_tdm.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <array>
#include <cinttypes>

#define TAG "BoxAudioCodec"

BoxAudioCodec::BoxAudioCodec(void* i2c_master_handle, int input_sample_rate, int output_sample_rate,
    gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din,
    gpio_num_t pa_pin, uint8_t es8311_addr, uint8_t es7210_addr, bool input_reference) {
    duplex_ = true; // 是否双工
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    i2c_master_handle_ = i2c_master_handle;
    mclk_ = mclk;
    bclk_ = bclk;
    ws_ = ws;
    dout_ = dout;
    din_ = din;
    pa_pin_ = pa_pin;
    es8311_addr_ = es8311_addr;
    es7210_addr_ = es7210_addr;
    (void)input_reference;
    // Hardware matches CyberVoc-Board-V2_0: keep wake/chat on mic+reference.
    input_reference_ = true;
    input_channels_ = 2;
#else
    input_reference_ = input_reference; // 是否使用参考输入，实现回声消除
    input_channels_ = input_reference_ ? 2 : 1; // 输入通道数
#endif
    input_sample_rate_ = input_sample_rate;
    output_sample_rate_ = output_sample_rate;
    input_gain_ = 30;

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    if (!CreateCodecDevicesLocked()) {
        ESP_LOGE(TAG, "Failed to initialize BoxAudioDevice");
        abort();
    }
#else
    CreateDuplexChannels(mclk, bclk, ws, dout, din);

    // Do initialize of related interface: data_if, ctrl_if and gpio_if
    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = rx_handle_,
        .tx_handle = tx_handle_,
    };
    data_if_ = audio_codec_new_i2s_data(&i2s_cfg);
    assert(data_if_ != NULL);

    // Output
    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = (i2c_port_t)1,
        .addr = es8311_addr,
        .bus_handle = i2c_master_handle,
    };
    out_ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    assert(out_ctrl_if_ != NULL);

    gpio_if_ = audio_codec_new_gpio();
    assert(gpio_if_ != NULL);

    es8311_codec_cfg_t es8311_cfg = {};
    es8311_cfg.ctrl_if = out_ctrl_if_;
    es8311_cfg.gpio_if = gpio_if_;
    es8311_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
    es8311_cfg.pa_pin = pa_pin;
    es8311_cfg.use_mclk = true;
    es8311_cfg.hw_gain.pa_voltage = 5.0;
    es8311_cfg.hw_gain.codec_dac_voltage = 3.3;
    out_codec_if_ = es8311_codec_new(&es8311_cfg);
    assert(out_codec_if_ != NULL);

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = out_codec_if_,
        .data_if = data_if_,
    };
    output_dev_ = esp_codec_dev_new(&dev_cfg);
    assert(output_dev_ != NULL);

    // Input
    i2c_cfg.addr = es7210_addr;
    in_ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    assert(in_ctrl_if_ != NULL);

    es7210_codec_cfg_t es7210_cfg = {};
    es7210_cfg.ctrl_if = in_ctrl_if_;
    es7210_cfg.mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3 | ES7210_SEL_MIC4;
    in_codec_if_ = es7210_codec_new(&es7210_cfg);
    assert(in_codec_if_ != NULL);

    dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN;
    dev_cfg.codec_if = in_codec_if_;
    input_dev_ = esp_codec_dev_new(&dev_cfg);
    assert(input_dev_ != NULL);

    ESP_LOGI(TAG, "BoxAudioDevice initialized");
#endif
}

BoxAudioCodec::~BoxAudioCodec() {
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    DeleteCodecDevicesLocked();
#else
    ESP_ERROR_CHECK(esp_codec_dev_close(output_dev_));
    esp_codec_dev_delete(output_dev_);
    ESP_ERROR_CHECK(esp_codec_dev_close(input_dev_));
    esp_codec_dev_delete(input_dev_);

    audio_codec_delete_codec_if(in_codec_if_);
    audio_codec_delete_ctrl_if(in_ctrl_if_);
    audio_codec_delete_codec_if(out_codec_if_);
    audio_codec_delete_ctrl_if(out_ctrl_if_);
    audio_codec_delete_gpio_if(gpio_if_);
    audio_codec_delete_data_if(data_if_);
#endif
}

void BoxAudioCodec::CreateDuplexChannels(gpio_num_t mclk, gpio_num_t bclk, gpio_num_t ws, gpio_num_t dout, gpio_num_t din) {
    assert(input_sample_rate_ == output_sample_rate_);

    i2s_chan_config_t chan_cfg = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = AUDIO_CODEC_DMA_DESC_NUM,
        .dma_frame_num = AUDIO_CODEC_DMA_FRAME_NUM,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    ESP_ERROR_CHECK(i2s_new_channel(&chan_cfg, &tx_handle_, &rx_handle_));

    i2s_std_config_t std_cfg = {
        .clk_cfg = {
            .sample_rate_hz = (uint32_t)output_sample_rate_,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = I2S_STD_SLOT_BOTH,
            .ws_width = I2S_DATA_BIT_WIDTH_16BIT,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = true,
            .big_endian = false,
            .bit_order_lsb = false
        },
        .gpio_cfg = {
            .mclk = mclk,
            .bclk = bclk,
            .ws = ws,
            .dout = dout,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false
            }
        }
    };

    i2s_tdm_config_t tdm_cfg = {
        .clk_cfg = {
            .sample_rate_hz = (uint32_t)input_sample_rate_,
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .ext_clk_freq_hz = 0,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
            .bclk_div = 8,
        },
        .slot_cfg = {
            .data_bit_width = I2S_DATA_BIT_WIDTH_16BIT,
            .slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO,
            .slot_mode = I2S_SLOT_MODE_STEREO,
            .slot_mask = i2s_tdm_slot_mask_t(I2S_TDM_SLOT0 | I2S_TDM_SLOT1 | I2S_TDM_SLOT2 | I2S_TDM_SLOT3),
            .ws_width = I2S_TDM_AUTO_WS_WIDTH,
            .ws_pol = false,
            .bit_shift = true,
            .left_align = false,
            .big_endian = false,
            .bit_order_lsb = false,
            .skip_mask = false,
            .total_slot = I2S_TDM_AUTO_SLOT_NUM
        },
        .gpio_cfg = {
            .mclk = mclk,
            .bclk = bclk,
            .ws = ws,
            .dout = I2S_GPIO_UNUSED,
            .din = din,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false
            }
        }
    };

    ESP_ERROR_CHECK(i2s_channel_init_std_mode(tx_handle_, &std_cfg));
    ESP_ERROR_CHECK(i2s_channel_init_tdm_mode(rx_handle_, &tdm_cfg));
    ESP_LOGI(TAG, "Duplex channels created");
}

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
bool BoxAudioCodec::CreateCodecDevicesLocked() {
    CreateDuplexChannels(mclk_, bclk_, ws_, dout_, din_);

    audio_codec_i2s_cfg_t i2s_cfg = {
        .port = I2S_NUM_0,
        .rx_handle = rx_handle_,
        .tx_handle = tx_handle_,
    };
    data_if_ = audio_codec_new_i2s_data(&i2s_cfg);
    if (data_if_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create I2S data interface");
        return false;
    }

    audio_codec_i2c_cfg_t i2c_cfg = {
        .port = (i2c_port_t)1,
        .addr = es8311_addr_,
        .bus_handle = i2c_master_handle_,
    };
    out_ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (out_ctrl_if_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create ES8311 control interface");
        return false;
    }

    gpio_if_ = audio_codec_new_gpio();
    if (gpio_if_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create codec GPIO interface");
        return false;
    }

    es8311_codec_cfg_t es8311_cfg = {};
    es8311_cfg.ctrl_if = out_ctrl_if_;
    es8311_cfg.gpio_if = gpio_if_;
    es8311_cfg.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
    es8311_cfg.pa_pin = pa_pin_;
    es8311_cfg.use_mclk = true;
    es8311_cfg.hw_gain.pa_voltage = 5.0;
    es8311_cfg.hw_gain.codec_dac_voltage = 3.3;
    out_codec_if_ = es8311_codec_new(&es8311_cfg);
    if (out_codec_if_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create ES8311 codec");
        return false;
    }

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = out_codec_if_,
        .data_if = data_if_,
    };
    output_dev_ = esp_codec_dev_new(&dev_cfg);
    if (output_dev_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create output codec device");
        return false;
    }

    i2c_cfg.addr = es7210_addr_;
    in_ctrl_if_ = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (in_ctrl_if_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create ES7210 control interface");
        return false;
    }

    es7210_codec_cfg_t es7210_cfg = {};
    es7210_cfg.ctrl_if = in_ctrl_if_;
    es7210_cfg.mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2 | ES7210_SEL_MIC3 | ES7210_SEL_MIC4;
    in_codec_if_ = es7210_codec_new(&es7210_cfg);
    if (in_codec_if_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create ES7210 codec");
        return false;
    }

    dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN;
    dev_cfg.codec_if = in_codec_if_;
    input_dev_ = esp_codec_dev_new(&dev_cfg);
    if (input_dev_ == nullptr) {
        ESP_LOGE(TAG, "Failed to create input codec device");
        return false;
    }

    tdm_slot_map_ready_ = false;
    tdm_slot0_ = 0;
    tdm_slot1_ = 1;
    tdm_probe_reads_left_ = 12;
    tdm_probe_log_decimate_ = 0;
    input_read_fail_count_ = 0;
    ESP_LOGI(TAG, "BoxAudioDevice initialized");
    return true;
}

void BoxAudioCodec::DeleteCodecDevicesLocked() {
    AudioCodec::EnableInput(false);
    AudioCodec::EnableOutput(false);

    if (input_dev_ != nullptr) {
        esp_codec_dev_close(input_dev_);
        esp_codec_dev_delete(input_dev_);
        input_dev_ = nullptr;
    }
    if (output_dev_ != nullptr) {
        esp_codec_dev_close(output_dev_);
        esp_codec_dev_delete(output_dev_);
        output_dev_ = nullptr;
    }
    if (in_codec_if_ != nullptr) {
        audio_codec_delete_codec_if(in_codec_if_);
        in_codec_if_ = nullptr;
    }
    if (out_codec_if_ != nullptr) {
        audio_codec_delete_codec_if(out_codec_if_);
        out_codec_if_ = nullptr;
    }
    if (in_ctrl_if_ != nullptr) {
        audio_codec_delete_ctrl_if(in_ctrl_if_);
        in_ctrl_if_ = nullptr;
    }
    if (out_ctrl_if_ != nullptr) {
        audio_codec_delete_ctrl_if(out_ctrl_if_);
        out_ctrl_if_ = nullptr;
    }
    if (gpio_if_ != nullptr) {
        audio_codec_delete_gpio_if(gpio_if_);
        gpio_if_ = nullptr;
    }
    if (data_if_ != nullptr) {
        audio_codec_delete_data_if(data_if_);
        data_if_ = nullptr;
    }
    if (rx_handle_ != nullptr) {
        if (i2s_channel_disable(rx_handle_) != ESP_OK) {
            ESP_LOGD(TAG, "I2S rx was already disabled during full reset");
        }
        ESP_ERROR_CHECK_WITHOUT_ABORT(i2s_del_channel(rx_handle_));
        rx_handle_ = nullptr;
    }
    if (tx_handle_ != nullptr) {
        if (i2s_channel_disable(tx_handle_) != ESP_OK) {
            ESP_LOGD(TAG, "I2S tx was already disabled during full reset");
        }
        ESP_ERROR_CHECK_WITHOUT_ABORT(i2s_del_channel(tx_handle_));
        tx_handle_ = nullptr;
    }
}
#endif

void BoxAudioCodec::SetOutputVolume(int volume) {
    ESP_ERROR_CHECK(esp_codec_dev_set_out_vol(output_dev_, volume));
    AudioCodec::SetOutputVolume(volume);
}

void BoxAudioCodec::SetOutputVolumeTransient(int volume) {
    /* Live UI drag may run on LVGL's PSRAM stack — never touch NVS/flash here. */
    if (output_dev_ != nullptr) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_codec_dev_set_out_vol(output_dev_, volume));
    }
    AudioCodec::SetOutputVolumeTransient(volume);
}

bool BoxAudioCodec::OpenOutputDeviceLocked() {
    if (output_enabled_) {
        return true;
    }
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 1,
        .channel_mask = 0,
        .sample_rate = (uint32_t)output_sample_rate_,
        .mclk_multiple = 0,
    };
    if (esp_codec_dev_open(output_dev_, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Failed to open output device");
        return false;
    }
    if (esp_codec_dev_set_out_vol(output_dev_, output_volume_) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Failed to set output volume");
        esp_codec_dev_close(output_dev_);
        return false;
    }
    AudioCodec::EnableOutput(true);
    return true;
}

bool BoxAudioCodec::OpenInputDeviceLocked() {
    if (input_enabled_) {
        return true;
    }
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        // NOTE(Vocat): ES7210 TDM provides 4 slots; we open 4ch on the device and
        // down-select to 1/2ch in Read() to match AudioCodec::input_channels().
        .channel = 4,
        .channel_mask = 0,
        .sample_rate = (uint32_t)output_sample_rate_,
        .mclk_multiple = 0,
    };
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    fs.channel_mask = ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0) |
                      ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1);
    if (!input_reference_) {
        /* DOA needs the full TDM frame so Read() can pick two real mics. */
        fs.channel_mask |= ESP_CODEC_DEV_MAKE_CHANNEL_MASK(2) |
                           ESP_CODEC_DEV_MAKE_CHANNEL_MASK(3);
    }
    if (esp_codec_dev_open(input_dev_, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Failed to open input device");
        return false;
    }
    if (esp_codec_dev_set_in_gain(input_dev_, input_gain_) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Failed to set input gain");
        esp_codec_dev_close(input_dev_);
        return false;
    }
#else
    if (input_reference_) {
        fs.channel_mask |= ESP_CODEC_DEV_MAKE_CHANNEL_MASK(1);
    }
    if (esp_codec_dev_open(input_dev_, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Failed to open input device");
        return false;
    }
    if (esp_codec_dev_set_in_channel_gain(input_dev_, ESP_CODEC_DEV_MAKE_CHANNEL_MASK(0), input_gain_) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Failed to set input channel gain");
        esp_codec_dev_close(input_dev_);
        return false;
    }
#endif
    AudioCodec::EnableInput(true);
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
    input_read_fail_count_ = 0;
    ESP_LOGI(TAG, "Input device opened: fs.channel=%d mask=0x%x rate=%" PRIu32,
             fs.channel, fs.channel_mask, fs.sample_rate);
#endif
    return true;
}

void BoxAudioCodec::CloseInputDeviceLocked() {
    if (esp_codec_dev_close(input_dev_) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "Failed to close input device");
    }
}

void BoxAudioCodec::CloseOutputDeviceLocked() {
    if (esp_codec_dev_close(output_dev_) != ESP_CODEC_DEV_OK) {
        ESP_LOGW(TAG, "Failed to close output device");
    }
}

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
void BoxAudioCodec::SetDoaCaptureMode(bool doa_capture) {
    const bool want_reference = !doa_capture;
    if (input_reference_ == want_reference && input_channels_ == 2) {
        return;
    }

    std::lock_guard<std::mutex> lock(data_if_mutex_);
    const bool was_enabled = input_enabled_;
    if (was_enabled) {
        CloseInputDeviceLocked();
        AudioCodec::EnableInput(false);
    }

    input_reference_ = want_reference;
    input_channels_ = 2;
    if (doa_capture) {
        tdm_slot_map_ready_ = false;
        tdm_probe_reads_left_ = 12;
        tdm_slot0_ = 0;
        tdm_slot1_ = 1;
        tdm_probe_log_decimate_ = 0;
    }

    ESP_LOGI(TAG, "Capture profile: %s (input_reference=%d channels=%d)",
             doa_capture ? "DOA dual-mic" : "AEC mic+ref",
             input_reference_ ? 1 : 0, input_channels_);

    if (was_enabled && !OpenInputDeviceLocked()) {
        ESP_LOGE(TAG, "Failed to reopen input after capture profile switch");
    }
}

bool BoxAudioCodec::EnsureInputStreamReady(int samples) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (!input_enabled_) {
        if (!OpenInputDeviceLocked()) {
            return false;
        }
    }
    if (input_dev_ == nullptr) {
        return false;
    }
    std::vector<int16_t> probe(samples > 0 ? samples : 1536);
    const esp_err_t ret = esp_codec_dev_read(input_dev_, probe.data(),
                                             probe.size() * sizeof(int16_t));
    if (ret == ESP_OK) {
        input_read_fail_count_ = 0;
        return true;
    }
    HandleReadFailureLocked(ret, static_cast<int>(probe.size()));
    return input_enabled_ && input_dev_ != nullptr;
}

void BoxAudioCodec::HandleReadFailureLocked(esp_err_t ret, int samples) {
    input_read_fail_count_++;
    ESP_LOGW(TAG, "esp_codec_dev_read failed: %s (0x%x) samples=%d fail_count=%d",
             esp_err_to_name(ret), ret, samples, input_read_fail_count_);
    if (input_read_fail_count_ < 3) {
        return;
    }

    const TickType_t now = xTaskGetTickCount();
    if (last_input_recovery_tick_ != 0 &&
        now - last_input_recovery_tick_ < pdMS_TO_TICKS(5000)) {
        return;
    }
    last_input_recovery_tick_ = now;
    input_read_fail_count_ = 0;
    RecoverInputStreamLocked();
}

bool BoxAudioCodec::RecoverInputStreamLocked() {
    if (input_recovery_in_progress_) {
        return false;
    }
    input_recovery_in_progress_ = true;
    ESP_LOGW(TAG, "Recover ES7210 input stream after repeated read timeouts");

    const bool reopen_output = output_enabled_;
    if (input_dev_ != nullptr) {
        esp_codec_dev_close(input_dev_);
    }
    if (reopen_output && output_dev_ != nullptr) {
        esp_codec_dev_close(output_dev_);
        AudioCodec::EnableOutput(false);
    }
    AudioCodec::EnableInput(false);

    if (rx_handle_ != nullptr) {
        esp_err_t ret = i2s_channel_disable(rx_handle_);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Disable RX during recovery failed: %s", esp_err_to_name(ret));
        }
    }
    if (tx_handle_ != nullptr) {
        esp_err_t ret = i2s_channel_disable(tx_handle_);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Disable TX during recovery failed: %s", esp_err_to_name(ret));
        }
    }
    vTaskDelay(pdMS_TO_TICKS(60));
    if (tx_handle_ != nullptr) {
        esp_err_t ret = i2s_channel_enable(tx_handle_);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Enable TX during recovery failed: %s", esp_err_to_name(ret));
        }
    }
    if (rx_handle_ != nullptr) {
        esp_err_t ret = i2s_channel_enable(rx_handle_);
        if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "Enable RX during recovery failed: %s", esp_err_to_name(ret));
        }
    }
    vTaskDelay(pdMS_TO_TICKS(60));

    bool ok = OpenInputDeviceLocked();
    if (ok && reopen_output) {
        ok = OpenOutputDeviceLocked();
    }
    input_recovery_in_progress_ = false;
    ESP_LOGW(TAG, "Recover ES7210 input stream %s", ok ? "done" : "failed");
    return ok;
}
#endif

void BoxAudioCodec::EnableInput(bool enable) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (enable == input_enabled_) {
        return;
    }
    if (enable) {
        /* Do NOT call Board::GetInstance() here: Start() runs inside board ctor
         * and re-entering GetInstance() deadlocks the singleton. Power-off skip
         * is handled in AudioService / music StopStreaming. */
        if (!OpenInputDeviceLocked()) {
            return;
        }
    } else {
        CloseInputDeviceLocked();
        AudioCodec::EnableInput(false);
    }
}

void BoxAudioCodec::EnableOutput(bool enable) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (enable == output_enabled_) {
        return;
    }
    if (enable) {
        if (!OpenOutputDeviceLocked()) {
            return;
        }
    } else {
        CloseOutputDeviceLocked();
        AudioCodec::EnableOutput(false);
    }
}

int BoxAudioCodec::Read(int16_t* dest, int samples) {
    std::lock_guard<std::mutex> lock(data_if_mutex_);
    if (input_enabled_ && input_dev_ != nullptr) {
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
        if (input_reference_) {
            const esp_err_t ret = esp_codec_dev_read(input_dev_, (void*)dest, samples * sizeof(int16_t));
            if (ret != ESP_OK) {
                HandleReadFailureLocked(ret, samples);
                return 0;
            }
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
            input_read_fail_count_ = 0;
#endif
            return samples;
        }
#endif
        // Vocat: always read 4ch TDM then pick requested channels.
        const int want_ch = input_channels_;
        if (want_ch == 1 || want_ch == 2) {
            if (samples % want_ch != 0) {
                ESP_LOGW(TAG, "Read: samples not divisible (samples=%d ch=%d)", samples, want_ch);
                return 0;
            }
            const int per_ch = samples / want_ch;
            std::vector<int16_t> tdm(static_cast<size_t>(per_ch) * 4);
            const esp_err_t ret = esp_codec_dev_read(input_dev_, (void*)tdm.data(),
                                                     tdm.size() * sizeof(int16_t));
            if (ret != ESP_OK) {
                HandleReadFailureLocked(ret, samples);
                return 0;
            }
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
            input_read_fail_count_ = 0;
#endif

#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
            // Auto-detect which TDM slots carry mic data (some boards wire MICs to slot2/3).
            // This is only for dual-mic DOA. In mic+reference AEC mode, keep the
            // same channel order as the EchoEar reference project: slot0=mic, slot1=reference.
            if (!input_reference_ && !tdm_slot_map_ready_ && tdm_probe_reads_left_ > 0) {
                std::array<uint64_t, 4> e = {0, 0, 0, 0};
                for (int i = 0; i < per_ch; ++i) {
                    const int16_t s0 = tdm[static_cast<size_t>(i) * 4 + 0];
                    const int16_t s1 = tdm[static_cast<size_t>(i) * 4 + 1];
                    const int16_t s2 = tdm[static_cast<size_t>(i) * 4 + 2];
                    const int16_t s3 = tdm[static_cast<size_t>(i) * 4 + 3];
                    e[0] += (uint64_t)(s0 >= 0 ? s0 : -s0);
                    e[1] += (uint64_t)(s1 >= 0 ? s1 : -s1);
                    e[2] += (uint64_t)(s2 >= 0 ? s2 : -s2);
                    e[3] += (uint64_t)(s3 >= 0 ? s3 : -s3);
                }
                // Pick top-2 energy slots.
                uint8_t best0 = 0, best1 = 1;
                for (uint8_t s = 0; s < 4; ++s) {
                    if (e[s] > e[best0]) best0 = s;
                }
                best1 = (best0 == 0) ? 1 : 0;
                for (uint8_t s = 0; s < 4; ++s) {
                    if (s == best0) continue;
                    if (e[s] > e[best1]) best1 = s;
                }
                tdm_slot0_ = best0;
                tdm_slot1_ = best1;
                tdm_probe_reads_left_--;
                // Low-rate probe visibility (helps diagnose "no lock log" cases).
                // Print every 4th probe and at final lock.
                tdm_probe_log_decimate_++;
                if ((tdm_probe_log_decimate_ % 4) == 0 || tdm_probe_reads_left_ <= 0) {
                    ESP_LOGI(TAG,
                             "TDM probe: left=%d pick=%u/%u e=%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64,
                             tdm_probe_reads_left_, (unsigned)tdm_slot0_, (unsigned)tdm_slot1_,
                             e[0], e[1], e[2], e[3]);
                }
                // Always lock once probe window is done; print energies so we can confirm mapping.
                if (tdm_probe_reads_left_ <= 0) {
                    tdm_slot_map_ready_ = true;
                    ESP_LOGI(TAG,
                             "TDM slot map locked: slot0=%u slot1=%u (e=%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ")",
                             (unsigned)tdm_slot0_, (unsigned)tdm_slot1_,
                             e[0], e[1], e[2], e[3]);
                }
            }
            const uint8_t s0i = (!input_reference_ && tdm_slot_map_ready_) ? tdm_slot0_ : 0;
            const uint8_t s1i = (!input_reference_ && tdm_slot_map_ready_) ? tdm_slot1_ : 1;
#else
            const uint8_t s0i = 0;
            const uint8_t s1i = 1;
#endif

            for (int i = 0; i < per_ch; ++i) {
                const int16_t s0 = tdm[static_cast<size_t>(i) * 4 + s0i];
                const int16_t s1 = tdm[static_cast<size_t>(i) * 4 + s1i];
                if (want_ch == 1) {
                    dest[i] = s0;
                } else {
                    dest[static_cast<size_t>(i) * 2 + 0] = s0;
                    dest[static_cast<size_t>(i) * 2 + 1] = s1;
                }
            }
            return samples;
        }
        const esp_err_t ret = esp_codec_dev_read(input_dev_, (void*)dest, samples * sizeof(int16_t));
        if (ret != ESP_OK) {
            HandleReadFailureLocked(ret, samples);
            return 0;
        }
#if CONFIG_BOARD_TYPE_ESP_VOCAT || CONFIG_BOARD_TYPE_CYBER_VOCAT || CONFIG_BOARD_TYPE_ESP_VOCAT_V1_2
        input_read_fail_count_ = 0;
#endif
    }
    return samples;
}

int BoxAudioCodec::Write(const int16_t* data, int samples) {
    if (!output_enabled_) {
        return samples;
    }
    
    // 添加详细的参数检查
    if (output_dev_ == nullptr) {
        ESP_LOGE(TAG, "Output device is null");
        return samples;
    }
    
    if (data == nullptr) {
        ESP_LOGE(TAG, "Data pointer is null");
        return samples;
    }
    
    if (samples <= 0) {
        ESP_LOGW(TAG, "Invalid samples count: %d", samples);
        return samples;
    }
    
    size_t data_size = samples * sizeof(int16_t);
    if (data_size == 0 || data_size > 1024 * 1024) { // 合理的最大限制
        ESP_LOGE(TAG, "Invalid data size: %zu", data_size);
        return samples;
    }
    
    // 使用更安全的错误处理
    esp_err_t ret = esp_codec_dev_write(output_dev_, (void*)data, data_size);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "esp_codec_dev_write failed: %s (0x%x)", esp_err_to_name(ret), ret);
        // 不中止程序，只记录错误
    }
    
    return samples;
}

//新增
bool BoxAudioCodec::SetOutputSampleRate(int rate) {
    return AudioCodec::SetOutputSampleRate(rate);
}

void BoxAudioCodec::SetOutputChannels(int ch) {
    AudioCodec::SetOutputChannels(ch);
}

void BoxAudioCodec::SetOutputEnable(bool enable) {
    AudioCodec::SetOutputEnable(enable);
}

void BoxAudioCodec::SetInputEnable(bool enable) {
    AudioCodec::SetInputEnable(enable);
}
