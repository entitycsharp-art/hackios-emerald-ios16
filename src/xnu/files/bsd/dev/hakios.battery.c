/*
 * Battery monitor for Xiaomi redwood (POCO X5 Pro).
 *
 * The phone selects PM7325B and qcom,battery-charger over PMIC GLINK/ADSP, not
 * the local PM7250B/QG layout.  The resident UEFI contains the matching
 * Qualcomm charger drivers.  xnuloader owns that firmware context on core 0,
 * polls it, and publishes a read-only cache; XNU only consumes that cache.
 * Charger limits and JEITA protection therefore remain firmware-owned.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <pexpert/pexpert.h>
#include <sys/hakios.input.h>
#include <sys/sysctl.h>
#include <sys/systm.h>

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);

#define LOADER_BATTERY_MAGIC            0x2154544142574452ULL
#define LOADER_BATTERY_VERSION          1
#define LOADER_BATTERY_VALID            (1u << 0)
#define LOADER_BATTERY_PRESENT          (1u << 1)
#define LOADER_BATTERY_CHARGER_PRESENT  (1u << 2)
#define LOADER_BATTERY_VOLTAGE_VALID    (1u << 3)
#define LOADER_BATTERY_CHARGING         (1u << 4)
#define LOADER_BATTERY_SOC_ESTIMATED    (1u << 5)
#define LOADER_PAGE_SIZE                0x4000UL

struct loader_battery {
	uint64_t magic;
	uint32_t version, size;
	volatile uint32_t sequence;
	uint32_t flags;
	int32_t soc_percent, voltage_mv, current_ma, temperature_c;
	uint32_t charger_action, polls, failures, reserved;
};

static volatile struct loader_battery *shared_battery;
static int battery_soc_percent = -1, battery_voltage_mv = -1, battery_current_ma;
static int battery_temperature_c = -273, battery_present, battery_charger_present;
static int battery_charging, battery_soc_estimated, battery_charger_action = -1;
static uint64_t battery_updates, battery_failures;

/* for others in the kernel (the flashlight's thermal guard): -273 while it is not known */
int
hakios_battery_temperature(void)
{
	return battery_temperature_c;
}

SYSCTL_NODE(_kern, OID_AUTO, hakios, CTLFLAG_RW | CTLFLAG_LOCKED, 0, "redwood phone bits");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_percent, 0, "battery state of charge, 0..100 percent, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_voltage_mv, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_voltage_mv, 0, "battery voltage in millivolts, or -1 if unknown");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_current_ma, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_current_ma, 0, "battery current reported by Qualcomm firmware, in milliamps");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_temperature_c, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_temperature_c, 0, "battery temperature reported by Qualcomm firmware, in Celsius");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_present, 0, "1 if Qualcomm firmware reports a battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_present, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_present, 0, "1 if Qualcomm firmware reports an attached charger");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charging, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charging, 0, "1 while an attached charger is charging a non-full battery");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_soc_estimated, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_soc_estimated, 0, "1 only when SOC had to be estimated from voltage");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_charger_action, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_charger_action, 0, "last Qualcomm charger action, for diagnostics");

static bool
battery_snapshot(struct loader_battery *out)
{
	uint32_t before, after;

	for (unsigned retry = 0; retry < 4; retry++) {
		before = shared_battery->sequence;
		if (before & 1) continue;
		__asm__ volatile ("dmb ishld" ::: "memory");
		memcpy(out, (const void *)(uintptr_t)shared_battery, sizeof(*out));
		__asm__ volatile ("dmb ishld" ::: "memory");
		after = shared_battery->sequence;
		if (before == after && !(after & 1)) return true;
	}
	return false;
}

static void
battery_poll(void)
{
	struct loader_battery sample;

	if (!battery_snapshot(&sample) || sample.magic != LOADER_BATTERY_MAGIC ||
	    sample.version != LOADER_BATTERY_VERSION || sample.size < sizeof(sample) ||
	    !(sample.flags & LOADER_BATTERY_VALID) || sample.soc_percent < 0 || sample.soc_percent > 100) {
		battery_failures++;
		return;
	}
	battery_soc_percent = sample.soc_percent;
	battery_voltage_mv = (sample.flags & LOADER_BATTERY_VOLTAGE_VALID) ? sample.voltage_mv : -1;
	battery_current_ma = sample.current_ma;
	battery_temperature_c = sample.temperature_c;
	battery_present = (sample.flags & LOADER_BATTERY_PRESENT) != 0;
	battery_charger_present = (sample.flags & LOADER_BATTERY_CHARGER_PRESENT) != 0;
	battery_charging = (sample.flags & LOADER_BATTERY_CHARGING) != 0;
	battery_soc_estimated = (sample.flags & LOADER_BATTERY_SOC_ESTIMATED) != 0;
	battery_charger_action = (int)sample.charger_action;
	battery_updates++;
}

/*
 * What the audio DSP's battery manager says (bsd/dev/hakios.adsp.c, with adsp=1 unless battmgr=0):
 * the values that Android shows, from where Android takes them. They are kept here for the sysctls
 * and passed on to the power source that iOS reads (iokit/Kernel/hakios.battery.cpp).
 */
static int battery_full_uah, battery_design_uah, battery_cycles, battery_source_dsp;

SYSCTL_INT(_kern_hakios, OID_AUTO, battery_full_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_full_uah, 0, "the battery's full charge as the fuel gauge has learnt it, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_design_uah, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_design_uah, 0, "the battery's charge as designed, in uAh (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_cycles, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_cycles, 0, "the battery's charge cycles (0 if unknown)");
SYSCTL_INT(_kern_hakios, OID_AUTO, battery_from_dsp, CTLFLAG_RD | CTLFLAG_LOCKED,
    &battery_source_dsp, 0, "1 when the values come from the audio DSP's battery manager");

extern void HakiosBatteryReport(const void *state, unsigned size);     /* iokit/Kernel/hakios.battery.cpp */

void
hakios_battery_report(const struct hakios_battery_state *b)
{
	int percent = (b->percent_hundredths + 50) / 100;

	battery_soc_percent = percent < 0 ? 0 : percent > 100 ? 100 : percent;
	battery_voltage_mv = b->voltage_uv / 1000;
	battery_current_ma = b->current_ua / 1000;
	battery_temperature_c = (b->temperature_hundredths + 50) / 100;
	battery_present = b->present != 0;
	battery_charger_present = b->external != 0;
	battery_charging = b->status == 1;      /* POWER_SUPPLY_STATUS_CHARGING */
	battery_soc_estimated = 0;
	battery_charger_action = b->status;
	if (b->full_uah > 0) {
		battery_full_uah = b->full_uah;
	}
	if (b->design_uah > 0) {
		battery_design_uah = b->design_uah;
	}
	if (b->cycles > 0) {
		battery_cycles = b->cycles;
	}
	battery_source_dsp = 1;
	battery_updates++;
	HakiosBatteryReport(b, sizeof(*b));
}

static void
battery_thread(__unused void *parameter, __unused wait_result_t result)
{
	for (unsigned tick = 0;; tick++) {
		battery_poll();
		if (tick % 12 == 0) {
			printf("battery: SOC=%d%%%s, V=%d mV, I=%d mA, T=%d C, battery=%d charger=%d charging=%d "
			    "action=%d (%llu reads, %llu failed)\n", battery_soc_percent,
			    battery_soc_estimated ? " (voltage estimate)" : "", battery_voltage_mv,
			    battery_current_ma, battery_temperature_c, battery_present, battery_charger_present,
			    battery_charging, battery_charger_action, battery_updates, battery_failures);
		}
		delay_for_interval(5000, NSEC_PER_MSEC);
	}
}

extern bool hakios_mtk_pmic_read(uint32_t address, uint16_t *value);
extern bool hakios_mtk_pmic_write(uint32_t address, uint16_t value);

#define MT6366_RTC_AL_MTH       0x05aa
#define MT6366_CHR_CON0         0x0a88
#define MT6366_CHR_CHRDET       (1u << 5)
#define MT6366_FGADC_CON0       0x0d08
#define MT6366_FGADC_CON1       0x0d0a
#define MT6366_FG_READ          (1u << 0)
#define MT6366_FG_CLEAR         (1u << 3)
#define MT6366_FG_LATCHED       (1u << 15)
#define MT6366_FGADC_CAR_CON0   0x0d14
#define MT6366_FGADC_CAR_CON1   0x0d16
#define MT6366_FGADC_CUR_CON0   0x0d8a
#define MT6366_AUXADC_ADC0      0x1088
#define MT6366_AUXADC_RQST0     0x1108

#define MT6366_COUNT_NV         164795
#define MT6366_FG_COUNT_NA      695500
#define MT6366_CAR_COUNT_PAH    99427
#define MT6366_CELL_UAH         5000000
#define MT6366_CELL_MOHM        130
#define MT6366_FULL_MV          4410
#define MT6366_APART_HUNDREDTHS 3000

static bool
mtkbatt_pmic_until(uint32_t reg, uint16_t mask, uint16_t want, unsigned ms, uint16_t *last)
{
	for (unsigned t = 0; t <= ms; t++) {
		if (hakios_mtk_pmic_read(reg, last) && (*last & mask) == want) {
			return true;
		}
		delay_for_interval(1, NSEC_PER_MSEC);
	}
	return false;
}

static int32_t
mtkbatt_batadc(void)
{
	uint16_t raw = 0;

	if (hakios_mtk_pmic_write(MT6366_AUXADC_RQST0, 1)) {
		delay_for_interval(3, NSEC_PER_MSEC);
		if (mtkbatt_pmic_until(MT6366_AUXADC_ADC0, 0x8000, 0x8000, 50, &raw)) {
			return raw & 0x7fff;
		}
	}
	return -1;
}

static bool
mtkbatt_gauge_latch(int16_t *current, uint32_t *charge)
{
	uint16_t con1 = 0, got = 0, low = 0, high = 0, cur = 0;
	bool ok;

	if (!hakios_mtk_pmic_read(MT6366_FGADC_CON1, &con1)) {
		return false;
	}
	con1 &= (uint16_t)~(MT6366_FG_READ | MT6366_FG_CLEAR | MT6366_FG_LATCHED);
	ok = hakios_mtk_pmic_write(MT6366_FGADC_CON1, con1 | MT6366_FG_READ) &&
	    mtkbatt_pmic_until(MT6366_FGADC_CON1, MT6366_FG_LATCHED, MT6366_FG_LATCHED, 100, &got) &&
	    hakios_mtk_pmic_read(MT6366_FGADC_CUR_CON0, &cur) &&
	    hakios_mtk_pmic_read(MT6366_FGADC_CAR_CON0, &low) &&
	    hakios_mtk_pmic_read(MT6366_FGADC_CAR_CON1, &high);
	(void)hakios_mtk_pmic_write(MT6366_FGADC_CON1, con1 | MT6366_FG_CLEAR);
	(void)mtkbatt_pmic_until(MT6366_FGADC_CON1, MT6366_FG_LATCHED, 0, 100, &got);
	(void)hakios_mtk_pmic_write(MT6366_FGADC_CON1, con1);
	if (!ok) {
		return false;
	}
	*current = (int16_t)cur;
	*charge = ((uint32_t)high << 16) | low;
	return true;
}

static int32_t
mtkbatt_percent_of(int32_t mv)
{
	static const struct { int32_t mv, hundredths; } curve[] = {
		{ 3400, 0 }, { 3620, 500 }, { 3690, 1000 }, { 3745, 2000 }, { 3785, 3000 }, { 3825, 4000 }, { 3885, 5000 },
		{ 3985, 6000 }, { 4100, 7000 }, { 4225, 8000 }, { 4345, 9000 }, { 4395, 9700 }, { MT6366_FULL_MV, 10000 },
	};

	if (mv <= curve[0].mv) {
		return 0;
	}
	for (unsigned i = 1; i < sizeof(curve) / sizeof(curve[0]); i++) {
		if (mv <= curve[i].mv) {
			return curve[i - 1].hundredths +
			    (mv - curve[i - 1].mv) * (curve[i].hundredths - curve[i - 1].hundredths) / (curve[i].mv - curve[i - 1].mv);
		}
	}
	return 10000;
}

static void
mtkbatt_thread(void *arg, __unused wait_result_t wr)
{
	uint32_t level = (uint32_t)(uintptr_t)arg;
	uint32_t looks = 0, start_charge = 0, unplugged_apart = 0;
	int32_t kept_mv = 0, kept_ma = 0, start_hundredths = -1;
	uint16_t rtc = 0;
	bool counted = false, last_charger = false;

	if (hakios_mtk_pmic_read(MT6366_RTC_AL_MTH, &rtc) && ((rtc >> 8) & 0x7f) >= 1 && ((rtc >> 8) & 0x7f) <= 100) {
		start_hundredths = (int32_t)((rtc >> 8) & 0x7f) * 100;
	}
	delay_for_interval(12000, NSEC_PER_MSEC);
	for (;; delay_for_interval(level >= 2 ? 2000 : 10000, NSEC_PER_MSEC)) {
		struct hakios_battery_state st = { .size = sizeof(st) };
		int32_t sum = 0, good = 0, mv, rest_mv, ma = 0, by_voltage, by_charge = -1;
		uint16_t chr = 0;
		int16_t gauge = 0;
		uint32_t charge = 0;
		bool charger, have_cur;

		for (unsigned i = 0; i < 4; i++) {
			int32_t counts = mtkbatt_batadc();
			if (counts >= 0) {
				sum += counts;
				good++;
			}
		}
		if (good == 0) {
			continue;
		}
		mv = (int32_t)((int64_t)(sum / good) * MT6366_COUNT_NV / 1000000);
		if (mv < 2500 || mv > 4700) {
			continue;
		}
		charger = hakios_mtk_pmic_read(MT6366_CHR_CON0, &chr) && (chr & MT6366_CHR_CHRDET);
		have_cur = mtkbatt_gauge_latch(&gauge, &charge);
		if (have_cur) {
			ma = (int32_t)((int64_t)gauge * MT6366_FG_COUNT_NA / 1000000);
		}
		if (looks > 0 && charger != last_charger) {
			kept_mv = 0;
			kept_ma = ma;
			unplugged_apart = 0;
		}
		last_charger = charger;
		rest_mv = mv - ma * MT6366_CELL_MOHM / 1000;
		kept_mv = kept_mv == 0 ? rest_mv : (kept_mv * 3 + rest_mv) / 4;
		kept_ma = (kept_ma * 3 + ma) / 4;
		by_voltage = mtkbatt_percent_of(kept_mv);
		if (have_cur && start_hundredths >= 0 && level != 3) {
			if (!counted) {
				counted = true;
				start_charge = charge;
				printf("mtkbatt: Android left %d%% (RTC_AL_MTH %#x); charge base %#x\n",
				    start_hundredths / 100, rtc, charge);
			}
			by_charge = start_hundredths +
			    (int32_t)((int64_t)(int32_t)(charge - start_charge) * MT6366_CAR_COUNT_PAH / ((int64_t)MT6366_CELL_UAH * 100));
			by_charge = by_charge < 0 ? 0 : by_charge > 10000 ? 10000 : by_charge;
			if (!charger && by_charge - by_voltage > MT6366_APART_HUNDREDTHS) {
				if (++unplugged_apart >= 6) {
					start_hundredths = -1;
					by_charge = -1;
				}
			} else {
				unplugged_apart = 0;
			}
		}
		st.percent_hundredths = by_charge >= 0 ? by_charge : by_voltage;
		st.voltage_uv = mv * 1000;
		st.current_ua = have_cur ? ma * 1000 : 0;
		st.temperature_hundredths = 2500;
		st.design_uah = MT6366_CELL_UAH;
		st.full_uah = MT6366_CELL_UAH;
		st.charge_uah = (int32_t)((int64_t)MT6366_CELL_UAH * st.percent_hundredths / 10000);
		st.present = 1;
		st.external = charger ? 1 : 0;
		if (!charger) {
			st.status = 2;
		} else if (st.percent_hundredths >= 9950) {
			st.status = 4;
		} else if (have_cur && kept_ma <= 0) {
			st.status = 3;
		} else {
			st.status = 1;
		}
		hakios_battery_report(&st);
		if (level >= 2 || (looks % 30) == 0) {
			printf("mtkbatt: %d.%02d%% (%s), V=%d mV, I=%d mA, chr=%d, status=%d\n",
			    st.percent_hundredths / 100, st.percent_hundredths % 100,
			    by_charge >= 0 ? "charge" : "voltage", mv, ma, st.external, st.status);
		}
		looks++;
	}
}

void
hakios_battery_init(void)
{
	uint32_t enabled = 0, mtk_level = 0;
	uint64_t shared_pa = 0;
	vm_offset_t page;
	thread_t thread;

	if (PE_parse_boot_argn("mtkbatt", &mtk_level, sizeof(mtk_level)) && mtk_level >= 1) {
		if (kernel_thread_start(mtkbatt_thread, (void *)(uintptr_t)mtk_level, &thread) == KERN_SUCCESS) {
			thread_deallocate(thread);
		}
		return;
	}
	if (!PE_parse_boot_argn("battery", &enabled, sizeof(enabled)) || !enabled) return;
	if (!PE_parse_boot_argn("battery_shared_pa", &shared_pa, sizeof(shared_pa)) || shared_pa == 0) {
		printf("battery: xnuloader did not provide battery_shared_pa\n");
		return;
	}
	page = ml_io_map((vm_offset_t)(shared_pa & ~(LOADER_PAGE_SIZE - 1)), LOADER_PAGE_SIZE);
	shared_battery = (volatile struct loader_battery *)(page + (shared_pa & (LOADER_PAGE_SIZE - 1)));
	if (shared_battery->magic != LOADER_BATTERY_MAGIC || shared_battery->version != LOADER_BATTERY_VERSION ||
	    shared_battery->size < sizeof(struct loader_battery)) {
		printf("battery: bad xnuloader cache at %#llx (magic %#llx version %u size %u)\n", shared_pa,
		    shared_battery->magic, shared_battery->version, shared_battery->size);
		return;
	}
	printf("battery: Qualcomm UEFI cache at pa %#llx; polling every 5 seconds\n", shared_pa);
	if (kernel_thread_start(battery_thread, NULL, &thread) == KERN_SUCCESS) thread_deallocate(thread);
}
