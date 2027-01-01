// The boot part: a small program in front of Rrptr, in builds that can take a
// firmware update over LoRa (promicro_sx1262_remote). The bootloader starts it
// at every reset, and it starts Rrptr.
//
// A remote update never erases it, so it is always there to finish or undo an
// update. Only a USB or Bluetooth update replaces it.
//
// It is built on its own by scripts/boot_part.py, where BOOT_START and
// RRPTR_START come from.

#include <stdint.h>

#include "hardware.h"
#include "image.h"
#include "install.h"

#define RRPTR_END      0xEA000u     // the bootloader takes firmware up to here
#define RAM_START      0x20000000u
#define RAM_END        0x20040000u

#define GPREGRET       (*(volatile uint32_t*)0x4000051Cu)  // POWER: read by the bootloader
#define GPREGRET_OTA   0xA8u                               // start in Bluetooth update mode
#define GPREGRET_UF2   0x57u                               // start as a USB drive
#define AIRCR          (*(volatile uint32_t*)0xE000ED0Cu)
#define AIRCR_RESET    0x05FA0004u

#define NRF_WDT_RUNNING (*(volatile uint32_t*)0x40010400u)

extern uint32_t __bss_start[], __bss_end[];   // boot.ld

static void __attribute__((noreturn)) reset(void) {
	__asm volatile("dsb");
	AIRCR = AIRCR_RESET;
	__asm volatile("dsb");
	while (1) {}
}

// Interrupts reach the firmware through the SoftDevice, even when Bluetooth is
// off, so it has to be told where Rrptr's interrupt table is. This is its
// sd_softdevice_vector_table_base_set(), which the bootloader calls for us.
static uint32_t set_vector_table(uint32_t address) {
	register uint32_t r0 __asm("r0") = address;
	__asm volatile("svc 0x13" : "+r"(r0) : : "r1", "r2", "r3", "r12", "lr", "memory", "cc");
	return r0;
}

static void __attribute__((noreturn)) start(uint32_t address) {
	const uint32_t* vectors = (const uint32_t*)address;
	__asm volatile(
		"msr msp, %0 \n"
		"bx  %1      \n"
		: : "r"(vectors[0]), "r"(vectors[1]));
	__builtin_unreachable();
}

static int looks_valid(uint32_t address) {
	const uint32_t* vectors = (const uint32_t*)address;
	return vectors[0] > RAM_START && vectors[0] <= RAM_END
		&& (vectors[1] & 1) && vectors[1] > address && vectors[1] < RRPTR_END;
}

// ─── Requests for the bootloader, see image.h ───────────────
#define REQUESTS ((const UpdateState*)STATE_PAGE)->bootloader
#define REQUESTS_MAX (sizeof(REQUESTS) / 4)

static uint32_t take_request(void) {
	if (!update_armed((const UpdateState*)STATE_PAGE)) return 0;
	for (unsigned i = 0; i < REQUESTS_MAX && REQUESTS[i] != 0xFFFFFFFFu; i++) {
		if (!REQUESTS[i]) continue;
		uint32_t mode = REQUESTS[i] & 0xFF;
		flash_write((uint32_t)&REQUESTS[i], 0);
		if (mode == GPREGRET_OTA || mode == GPREGRET_UF2) return mode;
	}
	return 0;
}

static int leave_request(uint32_t mode) {
	for (unsigned i = 0; i < REQUESTS_MAX; i++) {
		if (REQUESTS[i] != 0xFFFFFFFFu) continue;
		flash_write((uint32_t)&REQUESTS[i], 0xFFFFFF00u | mode);
		return 1;
	}
	return 0;
}

void __attribute__((noreturn)) boot_main(void) {
	for (uint32_t* p = __bss_start; p < __bss_end; p++) *p = 0;

	uint32_t mode = take_request();
	if (mode) { GPREGRET = mode; reset(); }

	enum Next next = install_run();
	hardware_end();
	const uint32_t vectors = RRPTR_START + sizeof(ImageHeader);
	if (next == START_RRPTR && looks_valid(vectors) && set_vector_table(vectors) == 0) start(vectors);

	// New firmware that cannot even be started: each try counts as one of its
	// starts, and after those the old one comes back
	if (next == START_RRPTR && update_open((const UpdateState*)STATE_PAGE)) reset();

	// Nothing to start: wait for a Bluetooth update. The bootloader does not feed
	// the watchdog, so if that is running it goes off first, and the next start
	// finds the request.
	if (NRF_WDT_RUNNING && leave_request(GPREGRET_OTA)) while (1) {}
	GPREGRET = GPREGRET_OTA;
	reset();
}

// A fault in here resets. No interrupts are used, so the rest is never called.
static void fault(void) { reset(); }

__attribute__((section(".vectors"), used)) static void (* const vectors[64])(void) = {
	(void (*)(void))RAM_END,
	(void (*)(void))boot_main,
	[2 ... 63] = fault,
};
