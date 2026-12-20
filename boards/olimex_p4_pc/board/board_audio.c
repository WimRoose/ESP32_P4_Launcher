/*
 * ES8311 codec + I2S0, straight to the 3.5 mm headphone jack: no amplifier and no speaker on this board.
 * Configured once at BOARD_AUDIO_RATE (16-bit stereo) and never reconfigured. The ES8311 is mono: both
 * ears get the same signal. The microphone is a CTIA headset's, on MIC1P (silence without one plugged in);
 * its RX channel exists only between bsp_audio_in_start and _stop (internal RAM is short), as on the
 * Guition boards, IDF pairing it with the running TX channel as its full-duplex slave.
 */
#include "board_internal.h"
#include "board_pins.h"

#include "esp_log.h"
#include "esp_check.h"
#include "driver/i2s_std.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "freertos/FreeRTOS.h"

static const char *TAG = "audio";

#define MCLK_MULTIPLE 256

static i2s_chan_handle_t s_tx, s_rx;
static bool s_rx_on;
static esp_codec_dev_handle_t s_codec;
static const audio_codec_if_t *s_codec_if;

esp_err_t bsp_audio_init(void)
{
    if (s_codec) return ESP_OK;
    i2c_master_bus_handle_t bus = board_i2c_bus();
    if (!bus) return ESP_ERR_INVALID_STATE;
    if (i2c_master_probe(bus, ES8311_CODEC_DEFAULT_ADDR >> 1, 50) != ESP_OK) {
        ESP_LOGW(TAG, "ES8311 not found on I2C");
        return ESP_ERR_NOT_FOUND;
    }

    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;         /* underrun plays silence, not the last buffer */
    chan_cfg.dma_desc_num = 6;
    chan_cfg.dma_frame_num = 480;       /* 10 ms per descriptor at 48 kHz */
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan_cfg, &s_tx, NULL), TAG, "i2s channel");

    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(BOARD_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = BOARD_I2S_MCLK,
            .bclk = BOARD_I2S_BCLK,
            .ws   = BOARD_I2S_WS,
            .dout = BOARD_I2S_DOUT,
            .din  = I2S_GPIO_UNUSED,
        },
    };
    std_cfg.clk_cfg.mclk_multiple = MCLK_MULTIPLE;
    esp_err_t err = i2s_channel_init_std_mode(s_tx, &std_cfg);
    if (err == ESP_OK) err = i2s_channel_enable(s_tx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S init failed: %s", esp_err_to_name(err));
        i2s_del_channel(s_tx);
        s_tx = NULL;
        return err;
    }

    audio_codec_i2c_cfg_t i2c_cfg = { .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = bus };
    audio_codec_i2s_cfg_t i2s_cfg = { .port = I2S_NUM_0, .tx_handle = s_tx };
    const audio_codec_ctrl_if_t *ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    const audio_codec_data_if_t *data_if = audio_codec_new_i2s_data(&i2s_cfg);
    const audio_codec_gpio_if_t *gpio_if = audio_codec_new_gpio();
    es8311_codec_cfg_t es_cfg = {
        .ctrl_if = ctrl_if,
        .gpio_if = gpio_if,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = -1,                   /* no amplifier: the codec drives the headphones */
        .use_mclk = true,
        /* no amplifier gain after the DAC: the volume curve maps onto the DAC alone */
        .hw_gain = { .pa_voltage = 3.3, .codec_dac_voltage = 3.3 },
        .mclk_div = MCLK_MULTIPLE,
    };
    const audio_codec_if_t *codec_if = ctrl_if && data_if && gpio_if ? es8311_codec_new(&es_cfg) : NULL;
    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = codec_if,
        .data_if = data_if,
    };
    s_codec = codec_if ? esp_codec_dev_new(&dev_cfg) : NULL;
    s_codec_if = codec_if;
    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 2,
        .channel_mask = 0x03,
        .sample_rate = BOARD_AUDIO_RATE,
    };
    if (!s_codec || esp_codec_dev_open(s_codec, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "ES8311 setup failed");
        return ESP_FAIL;
    }
    esp_codec_dev_set_out_vol(s_codec, 60);
    bsp_audio_in_gain(BOARD_MIC_GAIN_DB);

    board_set_cap(BSP_CAP_AUDIO | BSP_CAP_MIC);
    ESP_LOGI(TAG, "ES8311 ready, %d Hz 16-bit, headphone jack", BOARD_AUDIO_RATE);
    return ESP_OK;
}

int bsp_audio_rate(void)
{
    return BOARD_AUDIO_RATE;
}

size_t bsp_audio_write(const int16_t *stereo, size_t frames, uint32_t timeout_ms)
{
    if (!s_codec) return 0;
    size_t written = 0;
    i2s_channel_write(s_tx, stereo, frames * 4, &written, pdMS_TO_TICKS(timeout_ms));
    return written / 4;
}

void bsp_audio_volume(int percent)
{
    if (!s_codec) return;
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    esp_codec_dev_set_out_vol(s_codec, percent);
}

/* ── Microphone (a headset's) ── */
static int16_t s_in_buf[2 * 256];       /* stereo frames read from the I2S, the left slot kept */

esp_err_t bsp_audio_in_start(void)
{
    if (!s_codec) return ESP_ERR_INVALID_STATE;
    if (s_rx_on) return ESP_OK;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);   /* IDF makes it the slave */
    chan_cfg.dma_desc_num = 4;
    chan_cfg.dma_frame_num = 480;       /* 40 ms at 48 kHz, 7.5 KB */
    esp_err_t err = i2s_new_channel(&chan_cfg, NULL, &s_rx);
    if (err != ESP_OK) return err;
    i2s_std_config_t std_cfg = {
        .clk_cfg  = I2S_STD_CLK_DEFAULT_CONFIG(BOARD_AUDIO_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,    /* TX drives MCLK, BCLK and WS */
            .bclk = BOARD_I2S_BCLK,
            .ws   = BOARD_I2S_WS,
            .dout = I2S_GPIO_UNUSED,
            .din  = BOARD_I2S_DIN,
        },
    };
    std_cfg.clk_cfg.mclk_multiple = MCLK_MULTIPLE;
    err = i2s_channel_init_std_mode(s_rx, &std_cfg);
    if (err == ESP_OK) err = i2s_channel_enable(s_rx);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "microphone channel: %s", esp_err_to_name(err));
        i2s_del_channel(s_rx);
        s_rx = NULL;
        return err;
    }
    s_rx_on = true;
    return ESP_OK;
}

void bsp_audio_in_stop(void)
{
    if (s_rx_on) {
        s_rx_on = false;
        i2s_channel_disable(s_rx);
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    bsp_audio_in_gain(BOARD_MIC_GAIN_DB);       /* MICR gain is temporary */
}

int bsp_audio_in_rate(void)
{
    return s_codec ? BOARD_AUDIO_RATE : 0;
}

size_t bsp_audio_in_read(int16_t *mono, size_t frames, uint32_t timeout_ms)
{
    if (!s_rx_on) return 0;
    size_t done = 0;
    TickType_t end = xTaskGetTickCount() + pdMS_TO_TICKS(timeout_ms);
    while (done < frames) {
        size_t n = frames - done, got = 0;
        if (n > 256) n = 256;
        TickType_t now = xTaskGetTickCount();
        TickType_t wait = (int32_t)(end - now) > 0 ? end - now : 0;
        if (i2s_channel_read(s_rx, s_in_buf, n * 4, &got, wait) != ESP_OK && got == 0) break;
        got /= 4;
        for (size_t i = 0; i < got; i++) mono[done + i] = s_in_buf[2 * i];
        done += got;
        if (got < n && wait == 0) break;
    }
    return done;
}

void bsp_audio_in_gain(int db)
{
    if (s_codec_if && s_codec_if->set_mic_gain) s_codec_if->set_mic_gain(s_codec_if, (float)db);
}
