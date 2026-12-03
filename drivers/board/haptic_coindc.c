/*
 * A coin motor: a DC vibration motor switched by one GPIO, as the a52q's Android drives it
 * (msm_vibrator, motor-vdd_type 0: the pin high turns the motor on, low turns it off). The pin is the
 * board's vibrator { en } (the SoC's pins are pins { }), and the board must list "haptic-coindc".
 *
 * Boot-arg haptic=N, as the AW86927's (board/haptic.c), which a board with that part starts instead:
 *   haptic=1   a look: reads the enable pin's output and writes nothing
 *   haptic=2   one pulse of COIN_PULSE_MS, from the driver's own thread, then the pin back low
 *
 * Nothing is written unless the boot-arg asks for it and the board lists the feature.
 */

#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "mmio.h"
#include "time.h"

HAKIOS_DEFINE_SAY(true)

static vm_offset_t tlmm;
#define HAKIOS_TLMM tlmm
#include "tlmm.h"

#define COIN_PULSE_MS 60                /* one short tap: the length Android's haptic feedback uses for a click */

static uint32_t coin_level;             /* haptic=N, as given */
static unsigned coin_pin;               /* the enable pin: the board's vibrator { en } */

static void
coin_thread(__unused void *parameter, __unused wait_result_t result)
{
	tlmm = ml_io_map(hakios_board()->pins.tlmm, TLMM_SIZE);
	gpio_output(coin_pin, true, 0, 2);
	say("vibrator: pulse of %u ms on GPIO %u\n", COIN_PULSE_MS, coin_pin);
	sleep_ms(COIN_PULSE_MS);
	gpio_set(coin_pin, false);
	say("vibrator: pulse done, GPIO %u low\n", coin_pin);
	thread_terminate(current_thread());
}

void
hakios_coindc_init(void)
{
	uint32_t level;
	thread_t thread;

	if (!PE_parse_boot_argn("haptic", &level, sizeof(level)) || level == 0) {
		return;
	}
	if (!hakios_board_has(HAKIOS_HAS_HAPTIC_COINDC)) {
		/* the pin is one phone's: not on a board that does not say the motor is a coin motor */
		say("vibrator: disabled: this board's board.dts lists no \"haptic-coindc\"\n");
		return;
	}
	if (hakios_board()->pins.tlmm == 0) {
		say("vibrator: disabled: the SoC file does not say where the pins are (pins { })\n");
		return;
	}
	coin_level = level > 2 ? 2 : level;
	coin_pin = hakios_board()->vibrator.en;

	if (coin_level == 1) {
		/* a look: the output the pin is driven to, read from the pin's own register; nothing written */
		tlmm = ml_io_map(hakios_board()->pins.tlmm, TLMM_SIZE);
		say("vibrator: level 1, a look: GPIO %u is driven %s; nothing written\n", coin_pin,
		    ((rd(GPIO_IO(coin_pin)) >> 1) & 1) ? "high (the motor would run)" : "low (the motor rests)");
		return;
	}
	if (kernel_thread_start(coin_thread, NULL, &thread) == KERN_SUCCESS) {
		thread_deallocate(thread);
	} else {
		say("vibrator: could not start the pulse's thread\n");
	}
}
