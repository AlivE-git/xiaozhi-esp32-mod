#include "application.h"
#include "assets/lang_config.h"
#include "button.h"
#include "codecs/es8311_audio_codec.h"
#include "config.h"
#include "display/oled_display.h"
#include "lamp_controller.h"
#include "led/gpio_led.h"
#include "mcp_server.h"
#include "power_save_timer.h"
#include "system_reset.h"
#include "wifi_board.h"

#include <driver/i2c_master.h>
#include <driver/touch_sens.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#ifdef SH1106
#include <esp_lcd_panel_sh1106.h>
#endif

#define TAG "XiaoEsp32s3PlusBoard"

// static_assert(TOUCH_BUTTON_CHANNEL == static_cast<int>(TOUCH_BUTTON_GPIO),
//               "On ESP32-S3 touch channel N is wired to GPIO N, keep TOUCH_BUTTON_CHANNEL in
//               sync");

// GpioLed leaves the LED dimly lit while idle and runs the LEDC breathing fade in the
// listening states. This board keeps the user LED dark when idle; define LED_IDLE_GLOW in
// config.h to fall back to the shared dim-idle behavior.
class XiaoEsp32s3PlusLed : public GpioLed {
public:
    XiaoEsp32s3PlusLed(gpio_num_t gpio, int output_invert) : GpioLed(gpio, output_invert) {}

    void OnStateChanged() override {
#ifndef LED_IDLE_GLOW
        if (Application::GetInstance().GetDeviceState() == kDeviceStateIdle) {
            TurnOff();
            return;
        }
#endif
        GpioLed::OnStateChanged();
    }
};

class XiaoEsp32s3PlusBoard : public WifiBoard {
private:
    i2c_master_bus_handle_t display_i2c_bus_;
    i2c_master_bus_handle_t codec_i2c_bus_ = nullptr;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    Display* display_ = nullptr;
    Button boot_button_;
    Button volume_up_button_;
    Button volume_down_button_;
    PowerSaveTimer* power_save_timer_ = nullptr;

    // Local interactions (volume, chat toggle) do not change the device state, so the
    // Application::SetPowerSaveLevel(PERFORMANCE) hook never fires for them.
    void WakeScreen() {
        if (power_save_timer_ != nullptr) {
            power_save_timer_->WakeUp();
        }
    }


    void InitializeDisplayI2c() {
        i2c_master_bus_config_t bus_config = {
            .i2c_port = (i2c_port_t)0,
            .sda_io_num = DISPLAY_SDA_PIN,
            .scl_io_num = DISPLAY_SCL_PIN,
            .clk_source = I2C_CLK_SRC_DEFAULT,
            .glitch_ignore_cnt = 7,
            .intr_priority = 0,
            .trans_queue_depth = 0,
            .flags =
                {
                    .enable_internal_pullup = 1,
                },
        };
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &display_i2c_bus_));
    }

    // The ES8311 control bus has its own pins (AUDIO_CODEC_I2C_*) and needs a second master bus on
    // its own port, because the OLED already owns port 0. Nothing is probed here: the codec owns
    // the bus, and an extra address-only transaction on it only adds a way to disturb the chip.
    void InitializeCodecI2c() {
        i2c_master_bus_config_t bus_config = {};
        bus_config.i2c_port = (i2c_port_t)AUDIO_CODEC_I2C_NUM;
        bus_config.sda_io_num = AUDIO_CODEC_I2C_SDA_PIN;
        bus_config.scl_io_num = AUDIO_CODEC_I2C_SCL_PIN;
        bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
        bus_config.glitch_ignore_cnt = 7;
        bus_config.intr_priority = 0;
        bus_config.flags.enable_internal_pullup = true;
        ESP_ERROR_CHECK(i2c_new_master_bus(&bus_config, &codec_i2c_bus_));
    }

    void InitializeSsd1306Display() {
        // SSD1306 config
        esp_lcd_panel_io_i2c_config_t io_config = {
            .dev_addr = 0x3C,
            .scl_speed_hz = 400 * 1000,
            .control_phase_bytes = 1,
            .dc_bit_offset = 6,
            .lcd_cmd_bits = 8,
            .lcd_param_bits = 8,
            .on_color_trans_done = nullptr,
            .user_ctx = nullptr,
            .flags =
                {
                    .dc_low_on_data = 0,
                    .disable_control_phase = 0,
                },
        };

        ESP_ERROR_CHECK(esp_lcd_new_panel_io_i2c(display_i2c_bus_, &io_config, &panel_io_));

        ESP_LOGI(TAG, "Install SSD1306 driver");
        esp_lcd_panel_dev_config_t panel_config = {};
        panel_config.reset_gpio_num = GPIO_NUM_NC;
        panel_config.bits_per_pixel = 1;

        esp_lcd_panel_ssd1306_config_t ssd1306_config = {
            .height = static_cast<uint8_t>(DISPLAY_HEIGHT),
        };
        panel_config.vendor_config = &ssd1306_config;

#ifdef SH1106
        ESP_ERROR_CHECK(esp_lcd_new_panel_sh1106(panel_io_, &panel_config, &panel_));
#else
        ESP_ERROR_CHECK(esp_lcd_new_panel_ssd1306(panel_io_, &panel_config, &panel_));
#endif
        ESP_LOGI(TAG, "SSD1306 driver installed");

        // Reset the display
        ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
        if (esp_lcd_panel_init(panel_) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to initialize display");
            display_ = new NoDisplay();
            return;
        }
        ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, false));

        // Set the display to on
        ESP_LOGI(TAG, "Turning display on");
        ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

        display_ = new OledDisplay(panel_io_, panel_, DISPLAY_WIDTH, DISPLAY_HEIGHT,
                                   DISPLAY_MIRROR_X, DISPLAY_MIRROR_Y);
    }

    void InitializeButtons() {
        boot_button_.OnClick([this]() {
            WakeScreen();
            auto& app = Application::GetInstance();
            if (app.GetDeviceState() == kDeviceStateStarting) {
                EnterWifiConfigMode();
                return;
            }
            app.ToggleChatState();
        });
        volume_up_button_.OnClick([this]() {
            WakeScreen();
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() + 10;
            if (volume > 100) {
                volume = 100;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_up_button_.OnLongPress([this]() {
            WakeScreen();
            GetAudioCodec()->SetOutputVolume(100);
            GetDisplay()->ShowNotification(Lang::Strings::MAX_VOLUME);
        });

        volume_down_button_.OnClick([this]() {
            WakeScreen();
            auto codec = GetAudioCodec();
            auto volume = codec->output_volume() - 10;
            if (volume < 0) {
                volume = 0;
            }
            codec->SetOutputVolume(volume);
            GetDisplay()->ShowNotification(Lang::Strings::VOLUME + std::to_string(volume));
        });

        volume_down_button_.OnLongPress([this]() {
            WakeScreen();
            GetAudioCodec()->SetOutputVolume(0);
            GetDisplay()->ShowNotification(Lang::Strings::MUTED);
        });
    }

    void InitializePowerSaveTimer() {
        // cpu_max_freq = -1 leaves the CPU frequency, the microphone and wake word detection
        // untouched, so the device keeps listening for the wake word with the screen dark.
        power_save_timer_ = new PowerSaveTimer(-1, 30, -1);
        power_save_timer_->OnEnterSleepMode([this]() {
            if (display_ != nullptr) {
                display_->SetPowerSaveMode(true);
            }
            if (panel_ != nullptr) {
                // SSD1306 display-off command: pixels go dark while GDDRAM is retained.
                esp_lcd_panel_disp_on_off(panel_, false);
            }
        });
        power_save_timer_->OnExitSleepMode([this]() {
            // Draw the neutral face before switching the panel back on, so the sleepy frame
            // is never visible.
            if (display_ != nullptr) {
                display_->SetPowerSaveMode(false);
            }
            if (panel_ != nullptr) {
                esp_lcd_panel_disp_on_off(panel_, true);
            }
        });
        power_save_timer_->SetEnabled(true);
    }

    // 物联网初始化，逐步迁移到 MCP 协议
    //    void InitializeTools() {
    //        static LampController lamp(LAMP_GPIO);
    //    }

public:
    XiaoEsp32s3PlusBoard()
        :  // boot_button_(BOOT_BUTTON_GPIO),
          boot_button_(VOLUME_SELECT_BUTTON_GPIO),
          volume_up_button_(VOLUME_UP_BUTTON_GPIO),
          volume_down_button_(VOLUME_DOWN_BUTTON_GPIO) {
        InitializeDisplayI2c();
        InitializeCodecI2c();
        InitializeSsd1306Display();
        InitializeButtons();
        InitializePowerSaveTimer();
        // InitializeTouchButton();
        // InitializeTools();
    }

    virtual Led* GetLed() override {
        // The onboard user LED is a plain LED on GPIO21 driven low-active, so it is dimmed by
        // the LEDC-backed driver (which also breathes while listening) instead of an addressable
        // strip. static XiaoEsp32s3PlusLed led(BUILTIN_LED_GPIO, 1);
        static XiaoEsp32s3PlusLed led(BUILTIN_LED_GPIO, 0);
        return &led;
    }

    /*virtual AudioCodec* GetAudioCodec() override {
#ifdef AUDIO_I2S_METHOD_SIMPLEX
        static NoAudioCodecSimplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_SPK_GPIO_BCLK, AUDIO_I2S_SPK_GPIO_LRCK, AUDIO_I2S_SPK_GPIO_DOUT,
AUDIO_I2S_MIC_GPIO_SCK, AUDIO_I2S_MIC_GPIO_WS, AUDIO_I2S_MIC_GPIO_DIN); #else static
NoAudioCodecDuplex audio_codec(AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
            AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS, AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN);
#endif
        return &audio_codec;
    }*/
    virtual AudioCodec* GetAudioCodec() override {
        // The codec is created on first use, when the audio pipeline asks for it; nothing on the
        // codec bus is touched before that. The ES8311 is always clocked from the MCLK pin.
        static Es8311AudioCodec audio_codec(
            codec_i2c_bus_, (i2c_port_t)AUDIO_CODEC_I2C_NUM, AUDIO_INPUT_SAMPLE_RATE,
            AUDIO_OUTPUT_SAMPLE_RATE, AUDIO_I2S_GPIO_MCLK, AUDIO_I2S_GPIO_BCLK, AUDIO_I2S_GPIO_WS,
            AUDIO_I2S_GPIO_DOUT, AUDIO_I2S_GPIO_DIN, AUDIO_CODEC_PA_PIN, AUDIO_CODEC_ES8311_ADDR);
        static bool clocking_logged = false;
        if (!clocking_logged) {
            clocking_logged = true;
            gpio_set_drive_capability(AUDIO_I2S_GPIO_MCLK, (gpio_drive_cap_t)AUDIO_MCLK_DRIVE_CAP);
            ESP_LOGI(TAG, "Codec clocking: MCLK on GPIO%d at %d Hz, drive cap %d",
                     AUDIO_I2S_GPIO_MCLK, AUDIO_OUTPUT_SAMPLE_RATE * 256, AUDIO_MCLK_DRIVE_CAP);
        }
        return &audio_codec;
    }

    virtual Display* GetDisplay() override { return display_; }

    // There is no backlight here: the OLED is blanked by the PowerSaveTimer sleep callback,
    // so waking the screen means resetting that timer (not the base-class backlight path).
    virtual void WakeUp() override { WakeScreen(); }

    // Application raises PERFORMANCE when a conversation, notification or upgrade starts,
    // which is exactly when the screen has to be back on before anything is shown.
    virtual void SetPowerSaveLevel(PowerSaveLevel level) override {
        if (level == PowerSaveLevel::PERFORMANCE) {
            WakeScreen();
        }
        WifiBoard::SetPowerSaveLevel(level);
    }
};

DECLARE_BOARD(XiaoEsp32s3PlusBoard);
