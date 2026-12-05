#define HAKIOS_SOC_FIXED
/*
 * Touch input for the Galaxy S9 (starlte, Exynos 9810): a Samsung S6SY761 at 0x48 on the I2C bus of USI03
 * (HSI2C at 0x104B0000). Its records reach /dev/hakios-touch (sys/hakios.input.h). Enabled by boot-arg s6sy761=1;
 * every address in this file belongs to this phone.
 *
 * The chip's supplies are boot-on in the device tree and the boot loader leaves them on; nothing here turns them
 * on at first. The PMIC is reached through ACPM over SPEEDY, and only if the chip does not answer (power_cycle()).
 *
 * The bus is an Exynos HSI2C in auto mode, polled (drivers/soc/exynos/hakios.exynos_hsi2c.c). The clock gates,
 * the USI block's I2C mode and the two pins' I2C function are set up before the first transfer, as Linux's drivers
 * and the WoA port do. Silicium has no I2C for this SoC, so the UEFI does none of it.
 *
 * Sources for these facts: the phone's device tree (hsi2c@104B0000, touchscreen@48, gpa1, the PERIC0 system
 * register); Linux's i2c-exynos5.c and usi_v2.c; the Exynos 9810 CMU tables; sec_ts (read for these facts, not
 * copied); mainline Linux's s6sy761.c; and the WoA port's HSI2C and touch drivers (github.com/ntdevlabs/exynos9810-woa),
 * which run on the S9+ with the same bus, address and supplies.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.exynos_acpm.h>
#include <sys/hakios.exynos_hsi2c.h>
#include <sys/hakios.exynos_soc.h>
#include <sys/hakios.input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <sys/hakios.log.h>
#include <sys/hakios.xnu.h>


/* (every line also goes to the loader's log, as in the other drivers: see drivers/input/hakios.buttons.c) */

/* ---- where things are ---- */
#define ALIVE_PA                0x14050000UL
#define GPA1                    0x040
#define IRQ_PIN                 0
#define CHIP                    0x48

/*
 * Addresses:
 *   HSI2C (USI03)      0x104B0000
 *   SYSREG_PERIC0      0x1041101C   USI03's mode: 4 = I2C
 *   CMU_PERIC0         0x10400000   gates +0x2018, +0x206C, +0x20DC, +0x20E0 (bit 20 manual, bit 21 on), Q-channel
 *                                   +0x3038 (bits 0-1); the IP clock's divider +0x1810 [3:0] (of 400 MHz) and mux +0x120
 *   PERIC0 GPIO        0x10430020   gpp1: pins 4 (SCL) and 5 (SDA), function 2
 *   the touch's IRQ    0x14050044   gpa1 pin 0 of the ALIVE block, low while the chip has events
 */
static struct hakios_hsi2c bus = {
	.name = "s6sy761",
	.regs_pa = EXYNOS_PERIC0_USI03_HSI2C_PA,                  /* hsi2c@104B0000: USI03 of PERIC0 */
	.usi_mode_pa = EXYNOS_PERIC0_USI03_MODE_PA,              /* SYSREG_PERIC0: USI03's mode */
	.cmu_pa = EXYNOS_CMU_PERIC0_PA, .cmu_size = 0x4000,       /* CMU_PERIC0 */
	.gates = { 0x2018, 0x206C, 0x20DC, 0x20E0 }, .ngates = 4,
	.qch = 0x3038, .div = 0x1810, .mux = 0x0120,
	.pins_pa = EXYNOS_GPIO_PERIC0_PA + 0x20,                  /* PERIC0 GPIO, bank gpp1: SCL pin 4, SDA pin 5 */
	.pins_mask = 0xffu << 16, .pins_want = 0x22u << 16,
	.ipclk_mhz = 400, .bus_hz = 400000,       /* CMU divider 0 on the 400 MHz branch, as seen on the phone */
};

/* ---- the chip ---- */

/*
 * The chip's protocol: a command byte, with data if any, is written; or it is written and the answer is read.
 *   0x55 boot status (BOOT_APPLICATION: its application runs)
 *   0x52 id
 *   0x23 panel size: X and Y resolution, big-endian
 *   0x21 firmware check
 *   0x10 sense on
 *   0x62 empty the event queue
 *   0x60 one event (8 bytes); 0x61 the rest of the queue
 * An event's byte 0: [1:0] kind (0 coordinate, 1 status), [5:2] the finger (from 1), [7:6] 1 down, 2 moved, 3 up.
 * X = b1 << 4 | b3 >> 4, Y = b2 << 4 | b3 & 15. Byte 7 [5:0]: how many more events are waiting.
 */
#define CMD_SENSE_ON            0x10
#define CMD_SENSE_OFF           0x11            /* (Linux s6sy761.c S6SY761_SENSE_OFF) */
#define CMD_FW_CHECK            0x21
#define CMD_PANEL_INFO          0x23
#define CMD_READ_ID             0x52
#define CMD_BOOT_STATUS         0x55
#define CMD_ONE_EVENT           0x60
#define CMD_ALL_EVENTS          0x61
#define CMD_CLEAR_EVENTS        0x62
#define BOOT_APPLICATION        0x20
#define EVENT_SIZE              8
#define EVENTS_MOST             31      /* most events read in one batch; more than this empties the queue */
#define FINGERS                 10

#define POLL_MS                 4       /* the IRQ pin is polled this often */
#define DARK_POLL_MS            32      /* ... and this often with the screen dark and no finger down */
/*
 * The IRQ pin as an interrupt (round 38, from Jesvi-iOS's redwood_sec_ts.c touch_irq; touch_irq=1, the Note9's default):
 * gpa1-0 is a wake-up EINT of the ALIVE block, its own GIC SPI 44 (INTID 76; Linux's exynos9810-pinctrl.dtsi gpa1, the
 * wake-up EINT registers at 0x700/0x900/0xA00 + the bank's 0x04: exynos7_wkup_irq_chip). Its falling edge wakes the
 * thread at once; the ticks stay as the fallback, at POLL_MS with a finger down and IRQ_IDLE_MS without (lit) -- 250 looks
 * a second become ~20 when nobody touches. A storm (over IRQ_STORM in a second) masks it and goes back to polling.
 */
#define EINT_CON_GPA1           0x704   /* [3:0] pin 0: 2 the falling edge */
#define EINT_MASK_GPA1          0x904   /* bit 0: 1 masked */
#define EINT_PEND_GPA1          0xa04   /* bit 0: pending, written 1 to clear */
#define TOUCH_INTID             (32 + 44)
#define IRQ_IDLE_MS             50
#define IRQ_STORM               2000
extern bool hakios_dark_saving(void);   /* hakios.s6e3ha8.c: dark, the savings on (stubs.c: never) */

static vm_offset_t alive;
static uint32_t res_x = 4096, res_y = 4096;
static uint32_t ldo_cycles = 1;       /* s6sy761_ldo=0: never switch the chip's supplies */
static struct {
	uint64_t events, downs;
} stats;
static bool finger_down[FINGERS];

/*
 * The polling thread watched (watch()): where it is and when it last finished a tick. Round 23 (g6ff4396b): at a touch
 * on the dark screen, just before the side button woke it, the thread stopped finishing ticks for good -- no minute line,
 * no finger event after it, a finger counted down for the 14 minutes left, one M3 busy 100% at 1794 MHz with the screen
 * off (+120 mA). Where it stopped was not in the log; this says it.
 */
enum { AT_WAIT, AT_READ, AT_HANDLE, AT_POST, AT_RECOVER };
static const char *const at_name[] = { "between ticks", "reading the chip", "handling an event", "passing a touch on",
	                               "setting the bus up again" };
static volatile uint32_t touch_at;
static volatile uint64_t tick_done;     /* when the thread last finished a tick; 0: not watching */
static thread_t poller;
static thread_call_t watch_call;
#define WATCH_MS                5000    /* the watch's period */
#define STALL_MS                3000    /* no tick finished in this long: said, with the thread's stack */
#define BAD_TICKS_UP            3       /* ticks in a row with a failed transfer: every finger lifted */
#define BAD_TICKS_RECOVER       8       /* ... and the bus and the chip set up again */
#define RECOVERIES_MOST         6       /* then the thread stops (nothing spins for good) */
extern void hakios_thread_say_stack(thread_t thread, int (*say_as)(const char *, ...));  /* osfmk/arm64/machine_routines.c */

static inline uint32_t
rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
wr(vm_offset_t base, uint32_t off, uint32_t value)
{
	*(volatile uint32_t *)(base + off) = value;
}

/* write a command byte and its data to the chip */
static uint32_t
chip_write(uint8_t cmd, const uint8_t *data, uint32_t len)
{
	uint8_t buf[8] = { cmd };

	if (len > sizeof(buf) - 1) {
		return 1;
	}
	memcpy(buf + 1, data, len);
	return hakios_hsi2c_message(&bus, CHIP, false, buf, 1 + len, true);
}

/*
 * write a command byte, then read its answer. Tried twice: the first transfer after a reset may be lost.
 * The two transfers are separate messages, with a STOP between them (stop-after-trans in the device tree).
 */
static uint32_t
chip_read(uint8_t cmd, uint8_t *answer, uint32_t len)
{
	uint32_t error = 0;

	for (int attempt = 0; attempt < 2; attempt++) {
		error = hakios_hsi2c_message(&bus, CHIP, false, &cmd, 1, true);
		if (error == 0) {
			error = hakios_hsi2c_message(&bus, CHIP, true, answer, len, true);
		}
		if (error == 0) {
			break;
		}
	}
	return error;
}

/* ---- events ---- */

extern kern_return_t kernel_thread_start_priority(thread_continue_t continuation, void *parameter, integer_t priority,
    thread_t *new_thread);

/* s6sy761_trace=N: say the first N finger events, with their time (ms, from the 24 MHz counter), to measure the rate */
static uint32_t trace_left;

/* hakios_touch_post() unless the panel is dark and touch_blank=1 says a touch is not to wake it (hakios.s6e3ha8.c) */
extern bool hakios_panel_touch_blocked(uint32_t type, uint32_t finger);
extern void hakios_w9018_init(void);
extern bool hakios_spen_near(uint32_t *x, uint32_t *y);
static uint32_t palm_said;

static void
touch_post_gated(uint32_t type, uint32_t finger, uint32_t x, uint32_t y)
{
	if (!hakios_panel_touch_blocked(type, finger)) {
		touch_at = AT_POST;
		hakios_touch_post(type, finger, x, y);
		touch_at = AT_HANDLE;
	}
}

/* kern.hakios.touch_events: finger events read from the chip since boot; the first-boot report (userland/src/selftest.c) prints it */
static uint32_t touch_events;
SYSCTL_DECL(_kern_hakios);
SYSCTL_UINT(_kern_hakios, OID_AUTO, touch_events, CTLFLAG_RD | CTLFLAG_LOCKED, &touch_events, 0,
    "finger events read from the S6SY761");

static uint32_t
fingers_now(void)
{
	uint32_t down = 0;

	for (uint32_t f = 0; f < FINGERS; f++) {
		down += finger_down[f] ? 1 : 0;
	}
	return down;
}

/* tell the CPU governor how many fingers are down: its touch boost is held while any is (gov_policy=2) */
static void
fingers_changed(void)
{
	hakios_exynos_cpufreq_fingers(fingers_now());
}

/* lift every finger that is down: for when the chip's event stream was lost or reset */
static void
all_up(void)
{
	for (uint32_t f = 0; f < FINGERS; f++) {
		if (finger_down[f]) {
			finger_down[f] = false;
			touch_post_gated(HAKIOS_TOUCH_UP, f, 0, 0);
		}
	}
	fingers_changed();
}

static void
handle_event(const uint8_t *e)
{
	uint32_t kind = e[0] & 3;

	touch_at = AT_HANDLE;
	if (kind == 0) {
		uint32_t id = (e[0] >> 2) & 0xf, state = e[0] >> 6;
		uint32_t x = (uint32_t)e[1] << 4 | e[3] >> 4, y = (uint32_t)e[2] << 4 | (e[3] & 0xf);
		uint32_t nx, ny;

		if (id == 0 || id > FINGERS || state == 0) {
			return;
		}
		id--;
		/* the CPU governor's touch boost (cpufreq_gov=1): a stamp, and at the first event its thread is woken; no wait */
		hakios_exynos_cpufreq_touch();
		touch_events++;
		if (trace_left > 0) {
			trace_left--;
			say("s6sy761: t %llu ms: finger %u %s at %u,%u\n", (unsigned long long)(mach_absolute_time() / 24000), id,
			    state == 3 ? "up" : (finger_down[id] ? "moved" : "down"), x, y);
		}
		nx = x >= res_x - 1 ? 65535 : x * 65535 / (res_x - 1);
		ny = y >= res_y - 1 ? 65535 : y * 65535 / (res_y - 1);
		stats.events++;
		{
			/* palm rejection: the S Pen near, a finger is the hand holding it (hakios.w9018.c) */
			uint32_t px, py;

			if (hakios_spen_near(&px, &py)) {
				if (palm_said < 12) {
					palm_said++;
					say("s6sy761: finger %u dropped at %u,%u, the S Pen near at %u,%u (of 65535)\n", id, nx, ny, px, py);
				}
				if (finger_down[id]) {
					finger_down[id] = false;
					touch_post_gated(HAKIOS_TOUCH_UP, id, nx, ny);
				}
				return;
			}
		}
		if (state == 3) {
			if (finger_down[id]) {
				finger_down[id] = false;
				fingers_changed();
				touch_post_gated(HAKIOS_TOUCH_UP, id, nx, ny);
			}
		} else if (!finger_down[id]) {
			finger_down[id] = true;
			fingers_changed();
			stats.downs++;
			touch_post_gated(HAKIOS_TOUCH_DOWN, id, nx, ny);
		} else {
			touch_post_gated(HAKIOS_TOUCH_MOVE, id, nx, ny);
		}
	} else if (kind == 1) {
		uint32_t type = (e[0] >> 2) & 0xf, sid = e[1];

		if ((type == 2 || type == 7) && sid == 0 && e[2] == BOOT_APPLICATION) {
			/* the chip restarted itself (its watchdog); sensing is off again */
			say("s6sy761: the chip restarted itself: sense on again\n");
			all_up();
			(void)chip_write(CMD_SENSE_ON, NULL, 0);
		} else if (type == 1 && sid == 1) {
			say("s6sy761: the chip's event queue was full: emptied, every finger up\n");
			all_up();
			(void)chip_write(CMD_CLEAR_EVENTS, NULL, 0);
		}
	}
}

/*
 * Read the queue: one event, then the rest that its byte 7 says are waiting.
 * A lost read can be a finger's "up" (seen on the phone: about 3 failed transfers a minute), so each read is
 * tried once more; chip_read() has already retried inside.
 */
static bool
read_events(void)
{
	uint8_t one[EVENT_SIZE], rest[EVENT_SIZE * EVENTS_MOST];
	uint32_t left;

	touch_at = AT_READ;
	if (chip_read(CMD_ONE_EVENT, one, sizeof(one)) != 0 && chip_read(CMD_ONE_EVENT, one, sizeof(one)) != 0) {
		return false;
	}
	if (one[0] == 0) {
		return true;
	}
	handle_event(one);
	left = one[7] & 0x3f;
	if (left == 0) {
		return true;
	}
	if (left > EVENTS_MOST) {
		say("s6sy761: %u events waiting, more than %u: the queue emptied, every finger up\n", left, EVENTS_MOST);
		all_up();
		(void)chip_write(CMD_CLEAR_EVENTS, NULL, 0);
		return true;
	}
	touch_at = AT_READ;
	if (chip_read(CMD_ALL_EVENTS, rest, left * EVENT_SIZE) != 0 && chip_read(CMD_ALL_EVENTS, rest, left * EVENT_SIZE) != 0) {
		return false;
	}
	for (uint32_t i = 0; i < left; i++) {
		handle_event(rest + i * EVENT_SIZE);
	}
	return true;
}

static bool
irq_low(void)
{
	return ((rd(alive, GPA1 + 4) >> IRQ_PIN) & 1) == 0;
}

/* ---- the IRQ pin as an interrupt (touch_irq, above) ---- */

static uint32_t touch_irq = 2;          /* boot-arg; 2: not given (the Note9: on) */
static volatile bool irq_on;
static volatile uint64_t irq_count, irq_second_start, irq_second_count;
static uint32_t irq_con_before, irq_missed;
static int irq_event;
extern kern_return_t gic_v3_spi_attach(uint32_t intid, bool edge, void (*handler)(void *context, uint32_t intid), void *context);
extern void gic_v3_spi_mask(uint32_t intid);
/* the waits (kern/sched_prim.h's, declared here as hakios.mali.c declares them) */
extern wait_result_t assert_wait_timeout(event_t event, wait_interrupt_t interruptible, uint32_t interval, uint32_t scale_factor);
extern kern_return_t clear_wait(thread_t thread, wait_result_t result);
extern wait_result_t thread_block(thread_continue_t continuation);
extern kern_return_t thread_wakeup_prim(event_t event, boolean_t one_thread, wait_result_t result);
#define thread_wakeup(x) thread_wakeup_prim((x), FALSE, THREAD_AWAKENED)

/* (the interrupt's context) the pending bit cleared, the thread woken; a storm masks it and the ticks take over */
static void
touch_interrupt(__unused void *context, __unused uint32_t intid)
{
	uint64_t now = mach_absolute_time(), second;

	wr(alive, EINT_PEND_GPA1, 1u << IRQ_PIN);
	irq_count++;
	nanoseconds_to_absolutetime(NSEC_PER_SEC, &second);
	if (now - irq_second_start >= second) {
		irq_second_start = now;
		irq_second_count = 0;
	}
	if (++irq_second_count > IRQ_STORM && irq_on) {
		irq_on = false;
		wr(alive, EINT_MASK_GPA1, rd(alive, EINT_MASK_GPA1) | (1u << IRQ_PIN));
		gic_v3_spi_mask(TOUCH_INTID);
	}
	thread_wakeup((event_t)&irq_event);
}

static void
irq_start(void)
{
	char platform[24] = "";
	kern_return_t attached;

	(void)PE_parse_boot_arg_str("loader_platform", platform, sizeof(platform));
	if (!PE_parse_boot_argn("touch_irq", &touch_irq, sizeof(touch_irq))) {
		touch_irq = strcmp(platform, "crownlte") == 0;
	}
	if (touch_irq == 0) {
		say("s6sy761: the IRQ pin polled (touch_irq=0)\n");
		return;
	}
	irq_con_before = rd(alive, GPA1);
	wr(alive, EINT_MASK_GPA1, rd(alive, EINT_MASK_GPA1) | (1u << IRQ_PIN));
	wr(alive, GPA1, (irq_con_before & ~(0xfu << (4 * IRQ_PIN))) | (0xfu << (4 * IRQ_PIN)));       /* the pin's function: EINT */
	wr(alive, EINT_CON_GPA1, (rd(alive, EINT_CON_GPA1) & ~(0xfu << (4 * IRQ_PIN))) | (2u << (4 * IRQ_PIN)));
	wr(alive, EINT_PEND_GPA1, 1u << IRQ_PIN);
	irq_on = true;
	attached = gic_v3_spi_attach(TOUCH_INTID, false, touch_interrupt, NULL);
	if (attached != KERN_SUCCESS) {
		irq_on = false;
		wr(alive, GPA1, irq_con_before);
		say("s6sy761: the IRQ pin's interrupt (INTID %u) NOT attached (%d): polled as before\n", TOUCH_INTID, attached);
		return;
	}
	wr(alive, EINT_MASK_GPA1, rd(alive, EINT_MASK_GPA1) & ~(1u << IRQ_PIN));
	say("s6sy761: the IRQ pin's falling edge wakes the thread (INTID %u; CON %x -> %x, EINT_CON %x, the pin %s); ticks of "
	    "%u ms with a finger down, %u ms without\n", TOUCH_INTID, irq_con_before & 0xf, rd(alive, GPA1) & 0xf,
	    rd(alive, EINT_CON_GPA1) & 0xf, irq_low() ? "low" : "high", POLL_MS, IRQ_IDLE_MS);
}

/* the tick's wait: the interrupt, or `ms` at most (at once if the pin is low already) */
static void
irq_wait(uint32_t ms)
{
	static bool storm_said;

	if (!irq_on) {
		if (touch_irq != 0 && irq_count != 0 && irq_missed < 3 && !storm_said) {
			storm_said = true;
			say("s6sy761: the IRQ pin's interrupt came over %u times in a second (%llu in all): masked, polled from now\n",
			    IRQ_STORM, irq_count);
		}
		delay_for_interval(ms, NSEC_PER_MSEC);
		return;
	}
	assert_wait_timeout((event_t)&irq_event, THREAD_UNINT, ms, NSEC_PER_MSEC);
	if (irq_low()) {
		clear_wait(current_thread(), THREAD_AWAKENED);
		return;
	}
	if (thread_block(THREAD_CONTINUE_NULL) == THREAD_TIMED_OUT && irq_low()) {
		/*
		 * The pin went low and no interrupt said so (round 38: the GIC's SPIs disabled at the first screen-off, fixed
		 * in the fork): three in a row and the interrupt is given up for the boot, the pin polled at POLL_MS again.
		 */
		if (++irq_missed >= 3) {
			irq_on = false;
			wr(alive, EINT_MASK_GPA1, rd(alive, EINT_MASK_GPA1) | (1u << IRQ_PIN));
			gic_v3_spi_mask(TOUCH_INTID);
			say("s6sy761: the IRQ pin went low %u times with no interrupt (%llu so far): given up, polled every %u ms\n",
			    irq_missed, irq_count, POLL_MS);
		}
	} else {
		irq_missed = 0;
	}
}

/* ---- the chip's supplies, switched off and on ---- */

/*
 * LDO35 (tsp_io, 1.8 V) and LDO43 (tsp_avdd, 3.0 V) of the S2MPS18, as on the S9 and S9+ (the phone's device tree).
 * Their control registers are 0x6C and 0x74; bits 7:6 are the on mode (0xC0).
 *
 * Why this exists: the mainline Linux port to the S9+ (github.com/SheroAbi/galaxy-s9plus-mainline-linux, s9p-acpm.c;
 * GPL, read for these facts) finds the controller dead after the hand-over from the previous boot stage, until it
 * sees a power-on reset.
 */
#define LDO35_CTRL              0x6c    /* tsp_io */
#define LDO43_CTRL              0x74    /* tsp_avdd */
#define LDO_ON_MODE             0xc0
#define LDO_OFF_MS              2000
#define LDO_AVDD_TO_DVDD_MS     4       /* sec_ts_power(): off, AVDD, then 4 ms, then DVDD */
#define LDO_DVDD_TO_AVDD_MS     1       /* ... on, DVDD, then 1 ms, then AVDD */

/*
 * Set one of the two supplies, through ACPM (drivers/soc/exynos/hakios.exynos_acpm.c). Only those bits of only those
 * two registers are written, and each is read back.
 */
static bool
ldo_set(uint8_t reg, bool on)
{
	uint8_t v = 0;

	if (reg != LDO35_CTRL && reg != LDO43_CTRL) {
		return false;           /* nothing else of the PMIC, ever */
	}
	if (hakios_acpm_pmic_update(HAKIOS_ACPM_PMIC_PMIC, reg, on ? LDO_ON_MODE : 0, LDO_ON_MODE) != 0 ||
	    hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, reg, &v) != 0) {
		say("s6sy761: the PMIC's register %02x could not be %s\n", reg, on ? "switched on" : "switched off");
		return false;
	}
	if (((v & LDO_ON_MODE) == LDO_ON_MODE) != on) {
		say("s6sy761: the PMIC's register %02x reads %02x after it was switched %s\n", reg, v, on ? "on" : "off");
		return false;
	}
	return true;
}

/*
 * Off for LDO_OFF_MS, then on, in Android's order (sec_ts.c sec_ts_power()): LDO43 off, 4 ms, LDO35 off; then
 * LDO35 on, 1 ms, LDO43 on. The I/O supply goes off only once the analog one has: never the chip's analog side
 * powered with its I/O side not. Both come back on whatever happened above: never leave the touch unpowered.
 */
static bool
power_cycle(void)
{
	uint8_t l35 = 0, l43 = 0;
	bool ok;

	if (!hakios_acpm_init(say)) {
		say("s6sy761: no ACPM: its supplies cannot be switched\n");
		return false;
	}
	(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, LDO35_CTRL, &l35);
	(void)hakios_acpm_pmic_read(HAKIOS_ACPM_PMIC_PMIC, LDO43_CTRL, &l43);
	say("s6sy761: its supplies: LDO35 %02x, LDO43 %02x; off for %u ms, then on\n", l35, l43, LDO_OFF_MS);
	ok = ldo_set(LDO43_CTRL, false);
	if (ok) {
		delay_for_interval(LDO_AVDD_TO_DVDD_MS, NSEC_PER_MSEC);
		ok = ldo_set(LDO35_CTRL, false);
	}
	delay_for_interval(LDO_OFF_MS, NSEC_PER_MSEC);
	ok = ldo_set(LDO35_CTRL, true) && ok;
	delay_for_interval(LDO_DVDD_TO_AVDD_MS, NSEC_PER_MSEC);
	ok = ldo_set(LDO43_CTRL, true) && ok;
	return ok;
}

/* ---- when the bus keeps failing ---- */

static uint32_t fingers_now(void);

/*
 * Transfers failing tick after tick: the bus's clocks, mode and pins set again and the controller reset; if the chip
 * still does not answer, its supplies off and on (as at boot); then sensing on again. True: the chip answers.
 */
static bool
recover(uint32_t n)
{
	uint8_t answer[1] = { 0 };
	uint32_t error;

	touch_at = AT_RECOVER;
	say("s6sy761: transfers failing for %u ticks in a row (%llu of %llu failed, last %x; the IRQ pin %s; %u fingers "
	    "down): the bus set up again (recovery %u of %u)\n", (unsigned)BAD_TICKS_RECOVER, bus.errors, bus.transfers, bus.last_error,
	    irq_low() ? "low" : "high", fingers_now(), n, (unsigned)RECOVERIES_MOST);
	all_up();
	hakios_hsi2c_power(&bus);
	hakios_hsi2c_reset(&bus);
	error = chip_read(CMD_BOOT_STATUS, answer, 1);
	if ((error != 0 || answer[0] != BOOT_APPLICATION) && ldo_cycles != 0) {
		say("s6sy761: no answer after the bus reset (%x, status %x): its supplies off and on\n", error, answer[0]);
		if (power_cycle()) {
			for (uint32_t probe = 0; probe < 24; probe++) {
				delay_for_interval(500, NSEC_PER_MSEC);
				if ((error = chip_read(CMD_BOOT_STATUS, answer, 1)) == 0 && answer[0] == BOOT_APPLICATION) {
					break;
				}
			}
		}
	}
	if (error != 0 || answer[0] != BOOT_APPLICATION) {
		say("s6sy761: still no answer (%x, status %x)\n", error, answer[0]);
		return false;
	}
	(void)chip_write(CMD_SENSE_ON, NULL, 0);
	delay_for_interval(10, NSEC_PER_MSEC);
	(void)chip_write(CMD_CLEAR_EVENTS, NULL, 0);
	say("s6sy761: the chip answers again: sense on, the event queue emptied\n");
	return true;
}

/*
 * Every WATCH_MS, from a thread call: a polling thread that has not finished a tick in STALL_MS is said, where it is,
 * and its stack (true only while it waits; a thread running on a core shows where it last waited). Said at the stall's
 * start and once a minute while it lasts, and when it goes on.
 */
static void
watch(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	static uint64_t stall_said;
	uint64_t now = mach_absolute_time(), done = tick_done, ns = 0, deadline;

	if (done != 0) {
		absolutetime_to_nanoseconds(now - done, &ns);
		if (ns / NSEC_PER_MSEC >= STALL_MS) {
			uint64_t since = 0;

			if (stall_said != 0) {
				absolutetime_to_nanoseconds(now - stall_said, &since);
			}
			if (stall_said == 0 || since >= 60 * NSEC_PER_SEC) {
				stall_said = now;
				say("s6sy761: the polling thread has not finished a tick in %llu ms: %s; transfers %llu, %llu failed "
				    "(last %x); the IRQ pin %s; %u fingers down\n", ns / NSEC_PER_MSEC,
				    at_name[touch_at < AT_RECOVER + 1 ? touch_at : AT_WAIT], bus.transfers, bus.errors, bus.last_error,
				    irq_low() ? "low" : "high", fingers_now());
				hakios_thread_say_stack(poller, say);
			}
		} else if (stall_said != 0) {
			say("s6sy761: the polling thread goes on (%llu failed transfers now)\n", bus.errors);
			stall_said = 0;
		}
	}
	clock_interval_to_deadline(WATCH_MS, NSEC_PER_MSEC, &deadline);
	thread_call_enter_delayed(watch_call, deadline);
}

/* ---- the steps ---- */

/*
 * The bring-up is made in steps, each said in the log before it is made. Boot-arg s6sy761_steps=N stops after the
 * first N:
 *   1  map the blocks and read what they are set to          (nothing written)
 *   2  the bus's clocks on, USI03 to I2C, the pins to I2C    (the first writes: clock gates and the mode)
 *   3  the bus reset and set to 400 kHz
 *   4  ask the chip: boot status, id, panel, firmware check  (the first transfers)
 *   5  sense on, the event queue emptied
 *   6  watch it (the default)
 */
static void
touch_thread(void *arg, __unused wait_result_t wr_)
{
	uint32_t steps = (uint32_t)(uintptr_t)arg, step = 0, error;
	uint8_t answer[16];

	say("s6sy761: step 1: map the HSI2C, the PERIC0 clocks and system register, the pins\n");
	alive = ml_io_map(ALIVE_PA, 0x1000);
	if (!alive || !hakios_hsi2c_map(&bus, say)) {
		goto out;
	}
	say("s6sy761: the IRQ pin: CON %x, %s\n", rd(alive, GPA1) & 0xf, irq_low() ? "low (events waiting)" : "high");
	if (++step >= steps) {
		goto out;
	}

	say("s6sy761: step 2: the clocks of USI03 on, USI03 to I2C, its pins to I2C\n");
	hakios_hsi2c_power(&bus);
	say("s6sy761: now: USI03 mode %x, gpp1 CON %x\n", *(volatile uint32_t *)bus.usi, *(volatile uint32_t *)bus.pins);
	if (++step >= steps) {
		goto out;
	}

	say("s6sy761: step 3: the bus reset, at %u kHz from %u MHz\n", bus.bus_hz / 1000, bus.ipclk_mhz);
	hakios_hsi2c_reset(&bus);
	if (++step >= steps) {
		goto out;
	}

	say("s6sy761: step 4: ask the chip at 0x%x\n", CHIP);
	error = chip_read(CMD_BOOT_STATUS, answer, 1);
	/* no answer: cycle the supplies, up to three times; after each, ask every 500 ms for 12 s */
	for (uint32_t cycle = 1; error != 0 && ldo_cycles != 0 && cycle <= 3; cycle++) {
		say("s6sy761: no answer (INT_STAT %x): its supplies switched off and on, cycle %u of 3\n", error, cycle);
		if (!power_cycle()) {
			break;
		}
		for (uint32_t probe = 0; probe < 24 && error != 0; probe++) {
			delay_for_interval(500, NSEC_PER_MSEC);
			error = chip_read(CMD_BOOT_STATUS, answer, 1);
		}
		if (error == 0) {
			say("s6sy761: the chip answers after %u cycle(s) of its supplies\n", cycle);
		}
	}
	if (error != 0) {
		say("s6sy761: no answer (INT_STAT %x): the bus is not working, or the chip has no power (its supplies are "
		    "the PMIC's LDO35 and LDO43%s)\n", error, ldo_cycles ? ", cycled without effect" : "; s6sy761_ldo=0 left them");
		goto out;
	}
	say("s6sy761: boot status %x (%s)\n", answer[0], answer[0] == BOOT_APPLICATION ? "its firmware runs" :
	    answer[0] == 0x10 ? "IN ITS BOOT LOADER: no firmware running" : "unknown");
	if (answer[0] != BOOT_APPLICATION) {
		say("s6sy761: not its application: no sensing asked of it (its firmware would have to be written first)\n");
		goto out;
	}
	if (chip_read(CMD_READ_ID, answer, 3) == 0) {
		say("s6sy761: id %02x %02x %02x\n", answer[0], answer[1], answer[2]);
	}
	if (chip_read(CMD_FW_CHECK, answer, 1) == 0) {
		say("s6sy761: firmware check %x (%s)\n", answer[0], (answer[0] & 0x80) ? "good" : "BAD");
	}
	if (chip_read(CMD_PANEL_INFO, answer, 11) == 0) {
		uint32_t x = (uint32_t)answer[0] << 8 | answer[1], y = (uint32_t)answer[2] << 8 | answer[3];

		say("s6sy761: panel: %u x %u, %u TX x %u RX channels\n", x, y, answer[8], answer[9]);
		if (x > 1 && y > 1) {
			res_x = x, res_y = y;
		}
	}
	if (++step >= steps) {
		goto out;
	}

	say("s6sy761: step 5: sense on, the event queue emptied\n");
	if ((error = chip_write(CMD_SENSE_ON, NULL, 0)) != 0) {
		say("s6sy761: sense on failed (%x)\n", error);
		goto out;
	}
	delay_for_interval(10, NSEC_PER_MSEC);
	(void)chip_write(CMD_CLEAR_EVENTS, NULL, 0);
	if (++step >= steps) {
		goto out;
	}

	say("s6sy761: step 6: watching the IRQ pin every %u ms; the coordinates are 0-%u x 0-%u\n", POLL_MS, res_x - 1,
	    res_y - 1);
	irq_start();
	/* up to four rounds of reads per tick while the pin is low; a failed one ends the tick's rounds */
	tick_done = mach_absolute_time();
	if ((watch_call = thread_call_allocate(watch, NULL)) != NULL) {
		watch(NULL, NULL);
	}
	for (unsigned tick = 1, bad_ticks = 0, recoveries = 0;; tick++) {
		uint64_t errors_before = bus.errors;

		for (int rounds = 0; rounds < 4 && irq_low(); rounds++) {
			if (!read_events()) {
				break;
			}
		}
		if (bus.errors == errors_before) {
			bad_ticks = 0;
		} else if (++bad_ticks == BAD_TICKS_UP && fingers_now() != 0) {
			say("s6sy761: transfers failing for %u ticks in a row: every finger lifted (an up may be what was lost)\n",
			    bad_ticks);
			all_up();
		} else if (bad_ticks >= BAD_TICKS_RECOVER) {
			bad_ticks = 0;
			if (++recoveries > RECOVERIES_MOST) {
				say("s6sy761: %u recoveries did not last: the touch screen given up\n", (unsigned)RECOVERIES_MOST);
				all_up();
				break;
			}
			(void)recover(recoveries);
		}
		{
			static uint64_t minute_start;
			uint64_t now = mach_absolute_time(), minute;

			nanoseconds_to_absolutetime(60 * NSEC_PER_SEC, &minute);
			if (minute_start == 0) {
				minute_start = now;
			} else if (now - minute_start >= minute) {          /* (by the clock: with the interrupt, ticks are not 4 ms) */
				minute_start = now;
				say("s6sy761: a minute: %llu touches, %llu events, %llu transfers, %llu failed (last %x); %u ticks, %llu "
				    "interrupts%s\n", stats.downs, stats.events, bus.transfers, bus.errors, bus.last_error, tick, irq_count,
				    irq_on ? "" : touch_irq != 0 ? " (masked: polled)" : " (polled)");
			}
		}
		/* give up when more than half of at least 1000 transfers have failed */
		if (bus.errors >= 1000 && bus.errors * 2 > bus.transfers) {
			say("s6sy761: more than half of %llu transfers have failed: giving up\n", bus.transfers);
			all_up();               /* (no finger left down for good) */
			break;
		}
		/*
		 * The screen dark with the savings on and no finger down: the chip's sensing off (it scanned the panel at its full
		 * rate all the time; touches are not passed on while dark, touch_blank). On again, its queue emptied, at the
		 * screen's on. A recovery or the chip's own restart turns it on: it is turned off again here at the next tick.
		 */
		{
			static bool sensing_off;
			static uint32_t sense_said;
			bool want_off = hakios_dark_saving() && fingers_now() == 0;

			if (want_off != sensing_off) {
				uint32_t e = chip_write(want_off ? CMD_SENSE_OFF : CMD_SENSE_ON, NULL, 0);

				if (!want_off) {
					delay_for_interval(10, NSEC_PER_MSEC);
					(void)chip_write(CMD_CLEAR_EVENTS, NULL, 0);
				}
				if (e == 0) {
					sensing_off = want_off;
				}
				if (sense_said++ < 12) {
					say("s6sy761: sensing %s (%x): the screen %s\n", want_off ? "off" : "on again", e,
					    want_off ? "dark" : "lit, or the savings off");
				}
			}
		}
		touch_at = AT_WAIT;
		tick_done = mach_absolute_time();
		/* (two ticks in a row that failed: the next one later, never a core spent on a bus that does not answer) */
		/*
		 * (the screen dark, no finger down: DARK_POLL_MS -- touches are not passed on then (touch_blank), and 250 looks a
		 * second kept a core from its sleep for nothing; a finger down when it went dark is followed at POLL_MS to its up)
		 */
		irq_wait(bad_ticks >= 2 ? 100 : hakios_dark_saving() && fingers_now() == 0 ? (irq_on ? 100 : DARK_POLL_MS) :
		    fingers_now() != 0 || !irq_on ? POLL_MS : IRQ_IDLE_MS);
	}
	tick_done = 0;                  /* (the watch: nothing to watch) */
out:
	if (step < 6 && steps < 6) {
		say("s6sy761: stopping here (s6sy761_steps=%u)\n", steps);
	}
	thread_terminate(current_thread());
}

/*
 * Boot args: s6sy761=1 enables the driver. s6sy761_steps=N (default 6, see touch_thread()). s6sy761_ldo=0 never
 * switches the supplies. s6sy761_ipclk=MHz sets the HSI2C's input clock (default 400; the other drivers assume
 * 200). s6sy761_trace=N, s6sy761_pri=N: see above.
 */
void
hakios_s6sy761_init(void)
{
	uint32_t enabled = 0, steps = 6;
	thread_t thread;

	hakios_w9018_init();            /* the Note9's S Pen (hakios.w9018.c), started from here: hakios.input.c is patched */

	if (!PE_parse_boot_argn("s6sy761", &enabled, sizeof(enabled)) || enabled == 0) {
		return;
	}
	PE_parse_boot_argn("s6sy761_steps", &steps, sizeof(steps));
	PE_parse_boot_argn("s6sy761_ldo", &ldo_cycles, sizeof(ldo_cycles));
	PE_parse_boot_argn("s6sy761_ipclk", &bus.ipclk_mhz, sizeof(bus.ipclk_mhz));
	if (steps == 0 || bus.ipclk_mhz < 26 || bus.ipclk_mhz > 400) {
		return;
	}
	PE_parse_boot_argn("s6sy761_trace", &trace_left, sizeof(trace_left));
	{
		/*
		 * s6sy761_pri=N: the polling thread's priority. Default 92 (BASEPRI_PREEMPT, as fb_pri, the display's
		 * presenter). At the kernel's default it lost the processors to the window server under load on two cores,
		 * and a finger's moves came in bursts (seen on the phone: scrolling sticky, long presses by mistake).
		 */
		uint32_t pri = 92;

		PE_parse_boot_argn("s6sy761_pri", &pri, sizeof(pri));
		if (kernel_thread_start_priority((thread_continue_t)touch_thread, (void *)(uintptr_t)steps, (integer_t)pri,
		    &thread) == KERN_SUCCESS) {
			poller = thread;        /* (the reference kept: watch() reads its stack) */
		}
	}
}
