// The nRF52840's side of the installer: internal flash, the hardware watchdog,
// and the external flash chip, whose pins come from the board's board_config.h.
// Nothing else is running and no interrupt is used.

#include "hardware.h"

#include <string.h>

#include <nrf.h>

#include "board_config.h"
#include "external_flash.h"
#include "image.h"

// ─── Internal flash ─────────────────────────────────────────
const uint8_t* flash_at(uint32_t address) { return (const uint8_t*)address; }

static void nvmc_mode(uint32_t mode) {
	while (!NRF_NVMC->READY) {}
	NRF_NVMC->CONFIG = mode;
	while (!NRF_NVMC->READY) {}
}

void flash_erase(uint32_t page) {
	nvmc_mode(NVMC_CONFIG_WEN_Een);
	NRF_NVMC->ERASEPAGE = page;
	nvmc_mode(NVMC_CONFIG_WEN_Ren);
}

void flash_write(uint32_t address, uint32_t word) {
	nvmc_mode(NVMC_CONFIG_WEN_Wen);
	*(volatile uint32_t*)address = word;
	__DSB();
	nvmc_mode(NVMC_CONFIG_WEN_Ren);
}

// ─── Watchdog ───────────────────────────────────────────────
// It keeps going through the jump to Rrptr and through a software reset, so
// Rrptr has to feed it from then on. Only its own reset stops it.
static void watchdog_begin(uint32_t ticks) {
	NRF_WDT->CONFIG = WDT_CONFIG_SLEEP_Run << WDT_CONFIG_SLEEP_Pos;
	NRF_WDT->CRV = ticks;
	NRF_WDT->RREN = WDT_RREN_RR0_Msk;
	NRF_WDT->TASKS_START = 1;
}

#if defined(BOOT_TEST_CUTS) || defined(BOOT_TEST_LOG)
// Bench only. Each start leaves a word in the spare part of the state page, for
// `test boot` to list: how many pages the installer had touched by then.
static void log_start(void) {
	const UpdateState* s = (const UpdateState*)STATE_PAGE;
	uint32_t touched = 0;
	for (unsigned i = 0; i < PAGES_MAX; i++) touched += s->touched[update_marked(s, MARK_UNDO)][i] != 0xFFFFFFFFu;
	for (uint32_t at = STATE_PAGE + 0x800; at < STATE_PAGE + PAGE_SIZE; at += 4) {
		if (*(const uint32_t*)at == 0xFFFFFFFFu) { flash_write(at, touched); return; }
	}
}
#endif

#if defined(BOOT_TEST_CUTS)
// Bench only. Until the writing is done, the watchdog is set to a random 3 to 35
// seconds (one time in four to 65, so that it gets done) and not fed, so it resets the chip at any moment, in the middle of an
// erase or a write too.
static int cutting = 0;

void watchdog_start(void) {
	const UpdateState* s = (const UpdateState*)STATE_PAGE;
	cutting = update_marked(s, MARK_UNDO) || !update_marked(s, MARK_WRITTEN);
	if (NRF_WDT->RUNSTATUS) {
		if (cutting) while (1) {}   // left from the last update, and only going off stops it
		return;
	}
	if (!cutting) { watchdog_begin(25 * 32768u); return; }     // short, as the next cuts wait for it
	NRF_RNG->CONFIG = RNG_CONFIG_DERCEN_Msk;
	NRF_RNG->TASKS_START = 1;
	uint32_t r = 0;
	for (int i = 0; i < 4; i++) {
		NRF_RNG->EVENTS_VALRDY = 0;
		while (!NRF_RNG->EVENTS_VALRDY) {}
		r = r << 8 | NRF_RNG->VALUE;
	}
	NRF_RNG->TASKS_STOP = 1;
	watchdog_begin(3 * 32768u + r % (32 * 32768u) + (r >> 30 ? 0 : 30 * 32768u));
	log_start();
}

void watchdog_feed(void) { if (!cutting) NRF_WDT->RR[0] = WDT_RR_RR_Reload; }
#else
void watchdog_start(void) {
	if (!NRF_WDT->RUNSTATUS) watchdog_begin(HARDWARE_WATCHDOG_S * 32768u);
#if defined(BOOT_TEST_LOG)
	log_start();
#endif
}
void watchdog_feed(void) { NRF_WDT->RR[0] = WDT_RR_RR_Reload; }
#endif

// ─── External flash ─────────────────────────────────────────
#define CMD_READ     0x03
#define CMD_WAKE     0xAB
#define CMD_ID       0x9F

static int ready = 0;

static NRF_GPIO_Type* port(uint32_t pin) { return pin < 32 ? NRF_P0 : NRF_P1; }
static void pin_set(uint32_t pin, int high) {
	if (high) port(pin)->OUTSET = 1u << (pin & 31);
	else port(pin)->OUTCLR = 1u << (pin & 31);
}
static void pin_config(uint32_t pin, uint32_t config) { port(pin)->PIN_CNF[pin & 31] = config; }

#define PIN_OUTPUT  ((GPIO_PIN_CNF_DIR_Output << GPIO_PIN_CNF_DIR_Pos) | (GPIO_PIN_CNF_INPUT_Disconnect << GPIO_PIN_CNF_INPUT_Pos))
#define PIN_INPUT   (GPIO_PIN_CNF_INPUT_Connect << GPIO_PIN_CNF_INPUT_Pos)
#define PIN_UNUSED  (GPIO_PIN_CNF_INPUT_Disconnect << GPIO_PIN_CNF_INPUT_Pos)

static void wait_ms(uint32_t ms) {
	for (volatile uint32_t i = ms * 8000; i; i--) {}   // at least that long at 64 MHz
}

// The chip's DMA reaches RAM only, so both buffers have to be there
static void transfer(const uint8_t* out, uint32_t out_len, uint8_t* in, uint32_t in_len) {
	NRF_SPIM0->TXD.PTR = (uint32_t)out;
	NRF_SPIM0->TXD.MAXCNT = out_len;
	NRF_SPIM0->RXD.PTR = (uint32_t)in;
	NRF_SPIM0->RXD.MAXCNT = in_len;
	NRF_SPIM0->EVENTS_END = 0;
	__DSB();
	NRF_SPIM0->TASKS_START = 1;
	while (!NRF_SPIM0->EVENTS_END) {}
	__DSB();
}

static void command(const uint8_t* out, uint32_t out_len, uint8_t* in, uint32_t in_len) {
	pin_set(BOARD_FLASH_CS, 0);
	transfer(out, out_len, 0, 0);
	if (in_len) transfer(0, 0, in, in_len);
	pin_set(BOARD_FLASH_CS, 1);
}

int external_begin(void) {
	if (!ready) {
#if BOARD_RAIL_EN >= 0
		pin_set(BOARD_RAIL_EN, 1);
		pin_config(BOARD_RAIL_EN, PIN_OUTPUT);
#endif
		pin_set(BOARD_FLASH_CS, 1);
		pin_set(BOARD_FLASH_SCK, 0);
		pin_config(BOARD_FLASH_CS, PIN_OUTPUT);
		pin_config(BOARD_FLASH_SCK, PIN_OUTPUT);
		pin_config(BOARD_FLASH_MOSI, PIN_OUTPUT);
		pin_config(BOARD_FLASH_MISO, PIN_INPUT);
		NRF_SPIM0->PSEL.SCK = BOARD_FLASH_SCK;
		NRF_SPIM0->PSEL.MOSI = BOARD_FLASH_MOSI;
		NRF_SPIM0->PSEL.MISO = BOARD_FLASH_MISO;
		NRF_SPIM0->FREQUENCY = SPIM_FREQUENCY_FREQUENCY_M8;
		NRF_SPIM0->CONFIG = 0;      // mode 0, highest bit first
		NRF_SPIM0->ORC = 0xFF;
		NRF_SPIM0->ENABLE = SPIM_ENABLE_ENABLE_Enabled;
		wait_ms(20);                // for the chip's supply
		ready = 1;
	}
	uint8_t out = CMD_WAKE, id[3];
	command(&out, 1, 0, 0);
	wait_ms(1);
	out = CMD_ID;
	command(&out, 1, id, sizeof(id));
	return id[0] != 0x00 && id[0] != 0xFF;
}

int external_read(uint32_t address, uint8_t* to, uint32_t len) {
	uint8_t out[4] = { CMD_READ, (uint8_t)(address >> 16), (uint8_t)(address >> 8), (uint8_t)address };
	command(out, sizeof(out), to, len);
	return 1;
}

void hardware_end(void) {
#if defined(BOOT_TEST_CUTS)
	if (cutting) while (1) {}       // the watchdog set for the cuts must not be left to Rrptr
#endif
	if (!ready) return;
	NRF_SPIM0->ENABLE = 0;
	NRF_SPIM0->PSEL.SCK = NRF_SPIM0->PSEL.MOSI = NRF_SPIM0->PSEL.MISO = 0xFFFFFFFFu;
	pin_config(BOARD_FLASH_CS, PIN_UNUSED);
	pin_config(BOARD_FLASH_SCK, PIN_UNUSED);
	pin_config(BOARD_FLASH_MOSI, PIN_UNUSED);
	pin_config(BOARD_FLASH_MISO, PIN_UNUSED);
#if BOARD_RAIL_EN >= 0
	pin_config(BOARD_RAIL_EN, PIN_UNUSED);
#endif
}
