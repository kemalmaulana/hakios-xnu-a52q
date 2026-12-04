/*
 * The SoC's own pins (Qualcomm's "TLMM"): a configuration register and a level register for each.
 * What the part drivers that drive pins each had a copy of. Where the pins are comes from the SoC
 * file's pins { } (hakios_board()->pins.tlmm); which pin a part is on is the part driver's.
 *
 * The file that includes this one has rd() and wr() (board/mmio.h) and board.h (hakios_board()), and says where
 * it has the pins mapped before it includes this:
 *
 *   static vm_offset_t tlmm;                   (= ml_io_map(hakios_board()->pins.tlmm, TLMM_SIZE) at its start)
 *   #define HAKIOS_TLMM tlmm
 *   #include "tlmm.h"
 *
 * A file that only wants to know where a pin's registers are (tlmm_pin_phys(), to map that one page itself)
 * defines HAKIOS_TLMM_WHERE_ONLY instead: it gets no GPIO_CFG()/GPIO_IO() and needs no mapping.
 *
 * Where pin n is: tlmm + 0x1000 n, unless the SoC file says its TLMM is split into tiles (pins { tiles },
 * hakios_board()->pins.tiles: spec 027): then tlmm + the tile's offset + 0x1000 n, as Linux's
 * PINGROUP(n, TILE, ...) does (pinctrl-msm.c: ctl_reg = tile base + REG_SIZE * n). A board without tiles
 * computes exactly what it did before.
 *
 * Register layout: Linux drivers/pinctrl/qcom/pinctrl-msm.c.
 */
#ifndef HAKIOS_TLMM_H
#define HAKIOS_TLMM_H

#if !defined(HAKIOS_TLMM) && !defined(HAKIOS_TLMM_WHERE_ONLY)
#error "say where the pins are mapped: #define HAKIOS_TLMM before including board/tlmm.h"
#endif

/* where pin n's configuration register is, from tlmm (its level register is 4 further) */
static inline uint64_t __attribute__((unused))
tlmm_pin_offset(unsigned pin)
{
	const struct hakios_board *b = hakios_board();

	if (b != NULL) {
		for (uint32_t i = 0; i < b->pins.tile_ranges && i < HAKIOS_TLMM_TILE_RANGES; i++) {
			if (pin >= b->pins.tiles[i].first && pin <= b->pins.tiles[i].last) {
				return (uint64_t)b->pins.tiles[i].offset + 0x1000ULL * pin;
			}
		}
	}
	return 0x1000ULL * pin;
}

/* the physical address of pin n's configuration register */
static inline uint64_t __attribute__((unused))
tlmm_pin_phys(unsigned pin)
{
	const struct hakios_board *b = hakios_board();

	return b == NULL ? 0 : (uint64_t)b->pins.tlmm + tlmm_pin_offset(pin);
}

/* how much from tlmm to map so that every pin is in it: 256 pins of 0x1000 each, or to the end of the last tile's last pin */
static inline unsigned long __attribute__((unused))
tlmm_span(void)
{
	const struct hakios_board *b = hakios_board();
	unsigned long span = 0x100000UL;

	if (b != NULL) {
		for (uint32_t i = 0; i < b->pins.tile_ranges && i < HAKIOS_TLMM_TILE_RANGES; i++) {
			unsigned long end = (unsigned long)b->pins.tiles[i].offset + 0x1000UL * (b->pins.tiles[i].last + 1u);

			span = end > span ? end : span;
		}
	}
	return span;
}

#ifdef HAKIOS_TLMM
#define TLMM_SIZE               tlmm_span()     /* 256 pins of 0x1000 each, or the tiles' reach */
#define GPIO_CFG(n)             ((HAKIOS_TLMM) + tlmm_pin_offset(n))            /* [1:0] pull, [5:2] function, [8:6] drive, [9] output */
#define GPIO_IO(n)              ((HAKIOS_TLMM) + tlmm_pin_offset(n) + 4)        /* bit 0 in, bit 1 out */
#endif
#define PULL_NONE               0
#define PULL_DOWN               1
#define PULL_KEEPER             2
#define PULL_UP                 3
/* the fields of a pin's configuration, for a driver that puts one together itself */
#define CFG_PULL_UP             PULL_UP
#define CFG_FUNCTION(f)         ((uint32_t)(f) << 2)
#define CFG_DRIVE_MA(ma)        ((uint32_t)((ma) / 2 - 1) << 6)
#define CFG_OUTPUT              (1u << 9)

#ifdef HAKIOS_TLMM
/* `function' 0 is a plain GPIO, the others are the SoC's own uses of the pin; `ma' the drive strength, 2 to 16 in twos */
static inline void __attribute__((unused))
gpio_configure(unsigned pin, unsigned function, unsigned pull, unsigned ma, bool output)
{
	wr(GPIO_CFG(pin), pull | CFG_FUNCTION(function) | CFG_DRIVE_MA(ma) | (output ? CFG_OUTPUT : 0));
}

static inline void __attribute__((unused))
gpio_set(unsigned pin, bool high)
{
	wr(GPIO_IO(pin), high ? 2 : 0);
}

static inline bool __attribute__((unused))
gpio_get(unsigned pin)
{
	return rd(GPIO_IO(pin)) & 1;
}

/* a plain output at that level */
static inline void __attribute__((unused))
gpio_output(unsigned pin, bool high, unsigned pull, unsigned ma)
{
	gpio_set(pin, high);            /* the level first, so that the pin never drives the wrong one */
	gpio_configure(pin, 0, pull, ma, true);
}

#endif /* HAKIOS_TLMM */

#endif /* HAKIOS_TLMM_H */
