/**
 * @file display.c
 * @brief M5Stack StickS3 screen: Wi-Fi, clients, SWD, target UART, battery.
 *
 * Hardware (docs.m5stack.com/en/core/StickS3, M5GFX m5sticks3.json):
 * - LCD ST7789, 135x240, offset (52, 40), inverted colours. MOSI G39,
 *   SCK G40, DC G45, CS G41, RST G21, backlight PWM G38.
 * - LCD power is the M5PM1 GPIO2 output (I2C 0x6E on SDA G47 / SCL G48).
 * - Buttons KEY1 G11 and KEY2 G12, active low with external pull-ups.
 *
 * KEY1 switches between the status page and the UART page. Any key wakes
 * the screen; it turns off after DISPLAY_IDLE_MS without a key or a client.
 */
#include "main/display.h"

#include <stdio.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_st7789.h"
#include "esp_log.h"
#include "esp_lvgl_port.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl.h"

#include "main/status.h"

static const char *TAG = "display";

#define LCD_HOST      SPI3_HOST
#define LCD_W         135
#define LCD_H         240
#define LCD_X_GAP     52
#define LCD_Y_GAP     40
#define LCD_PCLK_HZ   (40 * 1000 * 1000)
#define PIN_LCD_MOSI  39
#define PIN_LCD_SCK   40
#define PIN_LCD_DC    45
#define PIN_LCD_CS    41
#define PIN_LCD_RST   21
#define PIN_LCD_BL    38

#define PIN_KEY1      11
#define PIN_KEY2      12

#define PIN_I2C_SDA   47
#define PIN_I2C_SCL   48
#define PM1_ADDR      0x6E

#define PM1_PWR_SRC   0x04 /* [2] battery valid, [0] 5VIN valid */
#define PM1_I2C_CFG   0x09
#define PM1_GPIO_MODE 0x10
#define PM1_GPIO_OUT  0x11
#define PM1_GPIO_DRV  0x13
#define PM1_GPIO_FUNC0 0x16
#define PM1_VBAT_L    0x22 /* mV, little endian */
#define PM1_VIN_L     0x24 /* mV, little endian */

#define DISPLAY_IDLE_MS     60000
#define SWD_BUSY_MS         300
#define BL_DUTY_ON          200 /* of 255 */
#define UART_PAGE_LINES     22
#define UART_STATUS_LINES   6

static i2c_master_dev_handle_t pm1;
static lv_obj_t *page_status;
static lv_obj_t *page_uart;
static lv_obj_t *lbl_swd;
static lv_obj_t *lbl_wifi;
static lv_obj_t *lbl_clients;
static lv_obj_t *lbl_power;
static lv_obj_t *lbl_tail;
static lv_obj_t *lbl_uart_full;

/* ---- M5PM1 -------------------------------------------------------------- */

static esp_err_t pm1_read(uint8_t reg, uint8_t *data, size_t len)
{
    return i2c_master_transmit_receive(pm1, &reg, 1, data, len, 50);
}

static esp_err_t pm1_write(uint8_t reg, uint8_t value)
{
    const uint8_t buf[2] = {reg, value};

    return i2c_master_transmit(pm1, buf, sizeof(buf), 50);
}

static esp_err_t pm1_update(uint8_t reg, uint8_t clear, uint8_t set)
{
    uint8_t v;
    esp_err_t err = pm1_read(reg, &v, 1);

    if (err != ESP_OK) {
        return err;
    }
    return pm1_write(reg, (uint8_t)((v & ~clear) | set));
}

/* M5GFX sticks3_power_on: keep I2C awake, PM1 GPIO2 push-pull output high,
 * which powers the LCD. Nothing here touches PWR_CFG, so EXT_5V stays in
 * its power-on input mode and Grove 5V is never driven. */
static void pm1_init(void)
{
    i2c_master_bus_handle_t bus;
    const i2c_master_bus_config_t bus_cfg = {
        .i2c_port = I2C_NUM_1,
        .sda_io_num = PIN_I2C_SDA,
        .scl_io_num = PIN_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };
    const i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = PM1_ADDR,
        .scl_speed_hz = 100000,
    };

    ESP_ERROR_CHECK(i2c_new_master_bus(&bus_cfg, &bus));
    ESP_ERROR_CHECK(i2c_master_bus_add_device(bus, &dev_cfg, &pm1));

    esp_err_t err = pm1_write(PM1_I2C_CFG, 0x00);
    err |= pm1_update(PM1_GPIO_FUNC0, 0x30, 0x00);
    err |= pm1_update(PM1_GPIO_MODE, 0x00, 0x04);
    err |= pm1_update(PM1_GPIO_DRV, 0x04, 0x00);
    err |= pm1_update(PM1_GPIO_OUT, 0x00, 0x04);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "M5PM1 setup failed; the LCD may stay dark");
    }
}

/* Linear between 3.30 V (0 %) and 4.15 V (100 %): a rough figure for a
 * single LiPo cell at low load, good enough to see when to charge. */
static int battery_percent(int mv)
{
    int p = (mv - 3300) * 100 / (4150 - 3300);

    return p < 0 ? 0 : (p > 100 ? 100 : p);
}

/* ---- LCD ---------------------------------------------------------------- */

static void backlight_init(void)
{
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_8_BIT,
        .timer_num = LEDC_TIMER_3,
        .freq_hz = 5000,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    const ledc_channel_config_t ch = {
        .gpio_num = PIN_LCD_BL,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_7,
        .timer_sel = LEDC_TIMER_3,
        .duty = 0,
    };

    ESP_ERROR_CHECK(ledc_timer_config(&timer));
    ESP_ERROR_CHECK(ledc_channel_config(&ch));
}

static void backlight_set(bool on)
{
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_7, on ? BL_DUTY_ON : 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_7);
}

static lv_display_t *lcd_init(void)
{
    const spi_bus_config_t bus = {
        .mosi_io_num = PIN_LCD_MOSI,
        .miso_io_num = -1,
        .sclk_io_num = PIN_LCD_SCK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_W * 40 * 2,
    };
    const esp_lcd_panel_io_spi_config_t io_cfg = {
        .cs_gpio_num = PIN_LCD_CS,
        .dc_gpio_num = PIN_LCD_DC,
        .spi_mode = 0,
        .pclk_hz = LCD_PCLK_HZ,
        .trans_queue_depth = 10,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
    };
    const esp_lcd_panel_dev_config_t panel_cfg = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    esp_lcd_panel_io_handle_t io;
    esp_lcd_panel_handle_t panel;

    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO));
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST, &io_cfg, &io));
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(io, &panel_cfg, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_init(panel));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel, LCD_X_GAP, LCD_Y_GAP));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel, true));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));

    const lvgl_port_cfg_t lvgl_cfg = ESP_LVGL_PORT_INIT_CONFIG();
    ESP_ERROR_CHECK(lvgl_port_init(&lvgl_cfg));

    const lvgl_port_display_cfg_t disp_cfg = {
        .io_handle = io,
        .panel_handle = panel,
        .buffer_size = LCD_W * 40,
        .double_buffer = true,
        .hres = LCD_W,
        .vres = LCD_H,
        .color_format = LV_COLOR_FORMAT_RGB565,
        .flags = {
            .buff_dma = true,
            .swap_bytes = true,
        },
    };

    return lvgl_port_add_disp(&disp_cfg);
}

/* ---- UI ----------------------------------------------------------------- */

static lv_obj_t *add_label(lv_obj_t *parent, const lv_font_t *font, lv_color_t color)
{
    lv_obj_t *l = lv_label_create(parent);

    lv_obj_set_width(l, LCD_W - 4);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_CLIP);
    lv_obj_set_style_text_font(l, font, 0);
    lv_obj_set_style_text_color(l, color, 0);
    return l;
}

static lv_obj_t *add_page(lv_obj_t *scr)
{
    lv_obj_t *p = lv_obj_create(scr);

    lv_obj_remove_style_all(p);
    lv_obj_set_size(p, LCD_W, LCD_H);
    lv_obj_set_style_pad_all(p, 2, 0);
    lv_obj_set_style_pad_row(p, 3, 0);
    lv_obj_set_flex_flow(p, LV_FLEX_FLOW_COLUMN);
    return p;
}

static void ui_build(void)
{
    lv_obj_t *scr = lv_screen_active();
    const lv_font_t *small = &lv_font_unscii_8;
    const lv_font_t *body = &lv_font_montserrat_14;

    lv_obj_set_style_bg_color(scr, lv_color_black(), 0);

    page_status = add_page(scr);
    lbl_swd = add_label(page_status, body, lv_color_white());
    lv_obj_set_style_bg_opa(lbl_swd, LV_OPA_COVER, 0);
    lv_obj_set_style_pad_all(lbl_swd, 3, 0);
    lv_obj_set_style_text_align(lbl_swd, LV_TEXT_ALIGN_CENTER, 0);
    lbl_wifi = add_label(page_status, small, lv_color_white());
    lv_label_set_long_mode(lbl_wifi, LV_LABEL_LONG_MODE_WRAP);
    lbl_clients = add_label(page_status, small, lv_color_white());
    lv_label_set_long_mode(lbl_clients, LV_LABEL_LONG_MODE_WRAP);
    lbl_power = add_label(page_status, small, lv_color_white());
    lbl_tail = add_label(page_status, small, lv_palette_lighten(LV_PALETTE_GREY, 2));
    lv_label_set_long_mode(lbl_tail, LV_LABEL_LONG_MODE_CLIP);

    page_uart = add_page(scr);
    lbl_uart_full = add_label(page_uart, small, lv_palette_lighten(LV_PALETTE_GREY, 2));
    lv_obj_set_hidden(page_uart, true);
}

static void ui_update_status(void)
{
    char buf[160];
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    esp_netif_ip_info_t ip = {0};
    wifi_ap_record_t ap = {0};

    /* SWD: green while commands flow, blue when a client waits, grey idle. */
    const uint32_t since = status_ms_since_swd();
    const bool dap = status_dap_client();
    if (dap && since < SWD_BUSY_MS) {
        lv_label_set_text(lbl_swd, "SWD BUSY");
        lv_obj_set_style_bg_color(lbl_swd, lv_palette_main(LV_PALETTE_GREEN), 0);
    } else if (dap) {
        lv_label_set_text(lbl_swd, "SWD READY");
        lv_obj_set_style_bg_color(lbl_swd, lv_palette_main(LV_PALETTE_BLUE), 0);
    } else {
        lv_label_set_text(lbl_swd, "NO CLIENT");
        lv_obj_set_style_bg_color(lbl_swd, lv_palette_darken(LV_PALETTE_GREY, 2), 0);
    }

    if (sta != NULL && esp_netif_is_netif_up(sta) && esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        esp_netif_get_ip_info(sta, &ip);
        snprintf(buf, sizeof(buf), "WiFi %.32s %ddBm\nIP " IPSTR "\ndap.local", (const char *)ap.ssid,
                 ap.rssi, IP2STR(&ip.ip));
    } else {
        snprintf(buf, sizeof(buf), "WiFi: connecting...");
    }
    lv_label_set_text(lbl_wifi, buf);

    snprintf(buf, sizeof(buf), "DAP  :3240 %s\nUART :1234 %s", dap ? "connected" : "waiting",
             status_uart_client() ? "connected" : "waiting");
    lv_label_set_text(lbl_clients, buf);

    uint8_t src = 0;
    uint8_t v[2];
    if (pm1_read(PM1_PWR_SRC, &src, 1) == ESP_OK && pm1_read(PM1_VBAT_L, v, 2) == ESP_OK) {
        const int mv = v[0] | (v[1] << 8);
        /* 5VIN is USB or Hat2 5V_IN; the charger runs whenever it is up. */
        snprintf(buf, sizeof(buf), "BAT %d.%02dV %d%% %s", mv / 1000, (mv % 1000) / 10,
                 battery_percent(mv), (src & 0x01) ? "5V IN" : "");
    } else {
        snprintf(buf, sizeof(buf), "BAT ?");
    }
    lv_label_set_text(lbl_power, buf);
}

static void display_task(void *arg)
{
    static char tail[1100];
    uint32_t last_seq = UINT32_MAX;
    TickType_t last_activity = xTaskGetTickCount();
    bool key1_prev = false;
    bool key2_prev = false;
    bool uart_page = false;
    bool lit = true;

    (void)arg;

    for (;;) {
        const bool key1 = gpio_get_level(PIN_KEY1) == 0;
        const bool key2 = gpio_get_level(PIN_KEY2) == 0;
        const bool pressed = (key1 && !key1_prev) || (key2 && !key2_prev);

        key1_prev = key1;
        key2_prev = key2;

        if (pressed || status_ms_since_swd() < SWD_BUSY_MS) {
            last_activity = xTaskGetTickCount();
        }
        if (key1 && pressed && lit) {
            uart_page = !uart_page;
            last_seq = UINT32_MAX;
        }

        const bool want_lit =
            (xTaskGetTickCount() - last_activity) < pdMS_TO_TICKS(DISPLAY_IDLE_MS);
        if (want_lit != lit) {
            backlight_set(want_lit);
            lit = want_lit;
        }

        if (lit && lvgl_port_lock(100)) {
            const int lines = uart_page ? UART_PAGE_LINES : UART_STATUS_LINES;
            const uint32_t seq = status_uart_tail(tail, sizeof(tail), lines);

            if (uart_page) {
                lv_obj_set_hidden(page_status, true);
                lv_obj_set_hidden(page_uart, false);
                if (seq != last_seq) {
                    lv_label_set_text(lbl_uart_full, tail[0] ? tail : "(no UART data)");
                }
            } else {
                lv_obj_set_hidden(page_uart, true);
                lv_obj_set_hidden(page_status, false);
                ui_update_status();
                if (seq != last_seq) {
                    lv_label_set_text(lbl_tail, tail);
                }
            }
            last_seq = seq;
            lvgl_port_unlock();
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

void display_init(void)
{
    const gpio_config_t keys = {
        .pin_bit_mask = (1ULL << PIN_KEY1) | (1ULL << PIN_KEY2),
        .mode = GPIO_MODE_INPUT,
    };

    ESP_ERROR_CHECK(gpio_config(&keys));
    pm1_init();
    backlight_init();
    if (lcd_init() == NULL) {
        ESP_LOGE(TAG, "LCD init failed");
        return;
    }
    if (lvgl_port_lock(0)) {
        ui_build();
        lvgl_port_unlock();
    }
    backlight_set(true);
    xTaskCreate(display_task, "display", 4096, NULL, 3, NULL);
}
