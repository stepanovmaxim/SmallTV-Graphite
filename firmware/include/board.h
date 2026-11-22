// GeekMagic SmallTV-PRO: ESP32-WROOM-32, ST7789 240x240 (CS tied low -> SPI mode 3),
// backlight active-low on GPIO25, capacitive touch pad on GPIO32 (T9).
#pragma once
#define LGFX_USE_V1
#include <LovyanGFX.hpp>

#define PIN_SCLK 18
#define PIN_MOSI 23
#define PIN_DC 2
#define PIN_RST 4
#define PIN_BL 25
#define PIN_TOUCH 32

class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ST7789 panel_;
  lgfx::Bus_SPI bus_;
  lgfx::Light_PWM light_;

 public:
  LGFX() {
    {
      auto c = bus_.config();
      c.spi_host = VSPI_HOST;
      c.spi_mode = 3;
      c.freq_write = 40000000;
      c.freq_read = 16000000;
      c.spi_3wire = false;
      c.use_lock = true;
      c.dma_channel = SPI_DMA_CH_AUTO;
      c.pin_sclk = PIN_SCLK;
      c.pin_mosi = PIN_MOSI;
      c.pin_miso = -1;
      c.pin_dc = PIN_DC;
      bus_.config(c);
      panel_.setBus(&bus_);
    }
    {
      auto c = panel_.config();
      c.pin_cs = -1;
      c.pin_rst = PIN_RST;
      c.pin_busy = -1;
      c.panel_width = 240;
      c.panel_height = 240;
      c.memory_width = 240;
      c.memory_height = 320;
      c.offset_x = 0;
      c.offset_y = 0;
      c.offset_rotation = 0;
      c.readable = false;
      c.invert = true;
      c.rgb_order = false;
      c.dlen_16bit = false;
      c.bus_shared = false;
      panel_.config(c);
    }
    {
      auto c = light_.config();
      c.pin_bl = PIN_BL;
      c.invert = true;
      c.freq = 20000;
      c.pwm_channel = 7;
      light_.config(c);
      panel_.setLight(&light_);
    }
    setPanel(&panel_);
  }
};
