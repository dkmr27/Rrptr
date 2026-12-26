// Generic ESP32-C3 SuperMini (4 MB flash) with an Ebyte E22P-915M30S module: SX1262
// with a 1 W PA and an LNA.
//
// Pins, radio type and other hardware specifics for this variant. Pin numbers
// are ESP32-C3 GPIO numbers. -1 = not fitted.

#pragma once

#define BOARD_NAME            "C3 SuperMini E22P"

// User I/O
#define BOARD_LED             0         // optional, none on the board: wire one from GPIO0 to ground
#define BOARD_LED_ACTIVE_HIGH 1
#define BOARD_BUTTON          -1        // the BOOT button's pin (9) is the radio's MOSI

// USB is the only console: the UART's RX pin (20) is the radio's BUSY. USB stops
// during light sleep: with no host attached at boot, press RST to get it back.
#define BOARD_UART_RX         -1
#define BOARD_UART_TX         -1

// Longest main loop idle, as on the ESP32-S3 boards
#define BOARD_LOOP_IDLE_MS    200

// No switched rail, and no battery sense
#define BOARD_RAIL_EN         -1
#define BOARD_VBAT            -1

// The E22P's EN, held on from boot: it powers the PA and LNA
#define BOARD_PINS_HIGH       { 2 }

// Storage: LittleFS on the ESP32-C3's own flash
#define BOARD_HAS_EXT_FLASH   0

// Radios
#define RADIO_COUNT           1

#define RADIO0_CHIP           RADIO_CHIP_SX1262
#define RADIO0_SCK            4
#define RADIO0_MISO           10
#define RADIO0_MOSI           9         // also the BOOT button: do not press it while running
#define RADIO0_CS             8         // also the SuperMini's own LED, which flickers with it
#define RADIO0_RESET          5
#define RADIO0_BUSY           20
#define RADIO0_DIO1           6
#define RADIO0_TCXO_VOLTS     1.8f      // TCXO on DIO3
#define RADIO0_DIO2_RF_SWITCH 1         // DIO2 drives the module's T/R CTRL, high to transmit
#define RADIO0_RXEN           -1
#define RADIO0_TXEN           -1
#define RADIO0_MAX_POWER_DBM  22        // chip drive ceiling; the module is rated 30 dBm out
#define RADIO0_CURRENT_LIMIT_MA 140     // PA over-current limit needed for 22 dBm
#define RADIO0_RX_BOOSTED_GAIN  1       // default for `rxgain`
