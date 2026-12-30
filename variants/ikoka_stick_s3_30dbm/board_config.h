// Ikoka Stick with a Seeed XIAO ESP32-S3 (LoRa carrier board by ndoo),
// with an Ebyte E22-900M30S or E22-400M30S module: SX1262 with a 1 W PA.
//
// Not for the 33 dBm modules (E22-xxxM33S), which more than 9 dBm of drive can
// damage. Pins from the board's own documentation, as in MeshCore's variant.
//
// Pins, radio type and other hardware specifics for this variant. Pin numbers
// are ESP32-S3 GPIO numbers. -1 = not fitted.

#pragma once

#define BOARD_NAME            "Ikoka Stick S3 30dBm"

// User I/O
#define BOARD_LED             21        // XIAO's own user LED
#define BOARD_LED_ACTIVE_HIGH 0
#define BOARD_BUTTON          1         // D0, user button, active low

// OLED (optional, SSD1306, I2C), on the pins that are the UART on other XIAO boards,
// so USB is the only console. USB stops during light sleep: press the button to wake it.
#define BOARD_UART_RX         -1
#define BOARD_UART_TX         -1
#define BOARD_HAS_DISPLAY     1
#define BOARD_OLED_WIDTH      128
#define BOARD_OLED_HEIGHT     64
#define BOARD_OLED_ADDRESS    0x3C
#define BOARD_OLED_SDA        43        // D6
#define BOARD_OLED_SCL        44        // D7
#define BOARD_OLED_RESET      -1
#define BOARD_OLED_ROTATION   2         // 0 upright, 2 upside down (as the stick mounts it), 1 or 3 sideways

// Longest main loop idle: each timed wake from light sleep costs more here,
// as measured on the T3S3
#define BOARD_LOOP_IDLE_MS    200

// No switched rail
#define BOARD_RAIL_EN         -1

// No battery sense on the base XIAO ESP32-S3
#define BOARD_VBAT            -1

// Storage: LittleFS on the ESP32-S3's own flash
#define BOARD_HAS_EXT_FLASH   0

// Radios
#define RADIO_COUNT           1

#define RADIO0_CHIP           RADIO_CHIP_SX1262
#define RADIO0_SCK            7         // D8
#define RADIO0_MISO           8         // D9
#define RADIO0_MOSI           9         // D10
#define RADIO0_CS             5         // D4
#define RADIO0_RESET          3         // D2
#define RADIO0_BUSY           4         // D3
#define RADIO0_DIO1           2         // D1
#define RADIO0_TCXO_VOLTS     1.8f      // TCXO on DIO3
#define RADIO0_DIO2_RF_SWITCH 1         // DIO2 drives the module's TXEN
#define RADIO0_RXEN           6         // D5
#define RADIO0_TXEN           -1        // driven by DIO2
#define RADIO0_MAX_POWER_DBM  20        // drive for the full 30 dBm out; more only distorts, as in MeshCore
#define RADIO0_CURRENT_LIMIT_MA 140     // PA over-current limit needed for 22 dBm
#define RADIO0_RX_BOOSTED_GAIN  1       // default for `rxgain`
