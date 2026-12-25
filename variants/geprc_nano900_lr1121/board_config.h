// GEPRC Nano 900MHz V3, an ExpressLRS receiver: ESP32-C3 (4 MB flash), LR1121,
// sub-GHz only. Pins, RF switch and PA from the board's own ExpressLRS definition,
// also used by MeshCore's unified_esp32c3_lr1121_rx variant. Other ESP32-C3 LR1121
// receivers share the pins, but many differ in the RF switch, chip select or LED.
//
// Pins, radio type and other hardware specifics for this variant. Pin numbers
// are ESP32-C3 GPIO numbers. -1 = not fitted.

#pragma once

#define BOARD_NAME            "GEPRC Nano 900 V3"

// User I/O
#define BOARD_LED             -1
#define BOARD_LED_RGB         8         // WS2812
#define BOARD_BUTTON          9         // BOOT button, active low

// The receiver's RX and TX pads: the only console, as USB is not brought out. It
// stops during light sleep: press Enter to wake the node, the first characters are
// lost.
#define BOARD_UART_RX         20
#define BOARD_UART_TX         21

// Longest main loop idle, as on the ESP32-S3 boards
#define BOARD_LOOP_IDLE_MS    200

// No switched rail, and no battery sense
#define BOARD_RAIL_EN         -1
#define BOARD_VBAT            -1
#define BOARD_VBAT_DIVIDER    1.0f

// Storage: LittleFS on the ESP32-C3's own flash
#define BOARD_HAS_EXT_FLASH   0

// Radios
#define RADIO_COUNT           1

#define RADIO0_CHIP           RADIO_CHIP_LR1121
#define RADIO0_SCK            6
#define RADIO0_MISO           5
#define RADIO0_MOSI           4
#define RADIO0_CS             7
#define RADIO0_RESET          2
#define RADIO0_BUSY           3
#define RADIO0_DIO1           1         // the LR1121's DIO9 IRQ
#define RADIO0_TCXO_VOLTS     0         // none supplied by the LR1121: its oscillator starts without
#define RADIO0_DIO2_RF_SWITCH 0
#define RADIO0_RXEN           -1        // RF switch on the LR1121's own DIOs, below
#define RADIO0_TXEN           -1
#define RADIO0_MAX_POWER_DBM  22        // sub-GHz drive ceiling
#define RADIO0_LR11X0_HP_PA_ONLY 1      // only the high power PA's output is used
#define RADIO0_RX_BOOSTED_GAIN  1       // default for `rxgain`

// RF switch on LR1121 DIO7 (receive) and DIO8 (transmit), levels in that order per
// mode. Expanded only in the LR1121 driver, which has RadioLib.
#define RADIO0_RF_SWITCH_PINS  { RADIOLIB_LR11X0_DIO7, RADIOLIB_LR11X0_DIO8 }
#define RADIO0_RF_SWITCH_MODES { \
	{ LR11x0::MODE_STBY,  { LOW,  LOW  } }, \
	{ LR11x0::MODE_RX,    { HIGH, LOW  } }, \
	{ LR11x0::MODE_TX,    { LOW,  HIGH } }, \
	{ LR11x0::MODE_TX_HP, { LOW,  HIGH } }, \
	{ LR11x0::MODE_TX_HF, { LOW,  LOW  } }, \
	{ LR11x0::MODE_GNSS,  { LOW,  LOW  } }, \
	{ LR11x0::MODE_WIFI,  { LOW,  LOW  } }, \
	END_OF_MODE_TABLE }
