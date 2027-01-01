// The boot part: a small program in front of Rrptr, in builds that can take a
// firmware update over LoRa (promicro_sx1262_remote). The bootloader starts it
// at every reset, and it starts Rrptr.
//
// A remote update never erases it, so it is always there to finish or undo an
// update. Only a USB or Bluetooth update replaces it. So far it only starts
// Rrptr; the installer comes here.
//
// It is built on its own by scripts/boot_part.py, with no libraries. BOOT_START
// and RRPTR_START come from there.

#include <stdint.h>

#define RRPTR_END      0xEA000u     // the bootloader takes firmware up to here
#define RAM_START      0x20000000u
#define RAM_END        0x20040000u

#define GPREGRET       (*(volatile uint32_t*)0x4000051Cu)  // POWER: read by the bootloader
#define GPREGRET_OTA   0xA8u                               // start in Bluetooth update mode
#define AIRCR          (*(volatile uint32_t*)0xE000ED0Cu)
#define AIRCR_RESET    0x05FA0004u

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

void __attribute__((noreturn)) boot_main(void) {
	if (looks_valid(RRPTR_START) && set_vector_table(RRPTR_START) == 0) start(RRPTR_START);

	// Nothing to start: wait for a Bluetooth update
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
