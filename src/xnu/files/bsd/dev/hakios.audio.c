/*
 * /dev/hakios-audio: the sound that iOS plays (see sys/hakios.audio.h).
 *
 * What is written goes two ways:
 *
 *   to a sink   a driver that plays it: the virtio sound device under QEMU
 *               (hakios.virtio_sound.c). On the phone there is none yet (hakios.speaker.c
 *               is where it begins).
 *
 *   into a recording, with boot-arg rec_sound=N: the first N seconds of sound are also kept
 *               in one piece of memory that is left in place when the kernel returns to the
 *               loader, which hands it to the host ("xl sound"; under QEMU, the monitor's
 *               pmemsave), where tools/sound.py makes a WAV file of it. Only what is played
 *               takes room, the silence in between does not: every write is stored with the
 *               time it was made.
 *
 *                 struct rec_header, then per write: struct rec_block, frames * 4 bytes
 *
 *               With rec_sound_fed=1 as well, the recording has instead what the speakers' guard
 *               let through (hakios.guard.c, on the phone): what reaches the amplifiers. With
 *               rec_sound_mic=1, what the main microphone hears (hakios.mic.c, mic=3), in both
 *               channels.
 *
 * When the writer has stopped, a line in the log says how long it wrote, at what rate, how much
 * of it was not silence and how loud: the only way to "hear" a machine one cannot listen to.
 * (The audio server writes for as long as its device runs, a second or two beyond the sound.)
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/proc.h>
#include <sys/hakios.audio.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <vm/vm_kern.h>

extern uint64_t kvtophys(vm_offset_t va);       /* pmap_paddr_t */

#define CHUNK_FRAMES    1024            /* what one pass of write() moves */
#define QUIET_MS        500             /* no write for this long: the writer has stopped */
#define SILENCE         8               /* samples no larger than this are silence */
#define REC_MAX_SECONDS 1200            /* 220 MB */

struct rec_header {
	char     magic[8];              /* "RWSND001" */
	uint32_t rate, channels;        /* HAKIOS_AUDIO_RATE, HAKIOS_AUDIO_CHANNELS; the samples are 16-bit */
	uint32_t blocks;
	uint32_t reserved;
};
struct rec_block {
	uint64_t nanoseconds;           /* when it was written, since the kernel started */
	uint32_t frames;
	uint32_t reserved;
};

/* { physical address, bytes, kernel address } of the recording, for the loader: osfmk/arm64/loader_return.c */
extern uint64_t loader_sound[3];

static LCK_GRP_DECLARE(audio_lck_grp, "hakios-audio");
static LCK_MTX_DECLARE(audio_lock, &audio_lck_grp);

static hakios_audio_sink_t audio_sink;

static uint8_t *rec_base;
static bool rec_fed;                    /* boot-arg rec_sound_fed=1: what the guard let through is recorded, not what was written */
static bool rec_mic;                    /* boot-arg rec_sound_mic=1: what the microphone hears (hakios.mic.c) */
static uint64_t rec_size, rec_used;
static uint64_t rec_frames, rec_frames_max;

/* the stretch of writing in progress */
static uint64_t stretch_first, stretch_last;    /* mach_absolute_time() of its first and its latest write */
static uint64_t stretch_frames, stretch_latest; /* frames written, and how many of them by the latest write */
static uint64_t stretch_sound, stretch_lost;    /* frames in writes that were not silence; frames the sink did not take */
static uint32_t stretch_peak;                   /* the largest sample, as an absolute value */
static thread_call_t report_call;
static bool report_armed;

static void
audio_report(__unused thread_call_param_t p0, __unused thread_call_param_t p1)
{
	uint64_t frames, latest, sound, lost, deadline, since = 0, lasted = 0;
	uint32_t loudest;

	lck_mtx_lock(&audio_lock);
	absolutetime_to_nanoseconds(mach_absolute_time() - stretch_last, &since);
	if (since < QUIET_MS * NSEC_PER_MSEC) {
		/* still writing: look again later */
		clock_interval_to_deadline(2 * QUIET_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(report_call, deadline);
		lck_mtx_unlock(&audio_lock);
		return;
	}
	absolutetime_to_nanoseconds(stretch_last - stretch_first, &lasted);
	frames = stretch_frames;
	latest = stretch_latest;
	sound = stretch_sound;
	lost = stretch_lost;
	loudest = stretch_peak;
	stretch_frames = stretch_sound = stretch_lost = 0;
	stretch_peak = 0;
	report_armed = false;
	lck_mtx_unlock(&audio_lock);

	printf("hakios-audio: %llu.%02llu s written", frames / HAKIOS_AUDIO_RATE,
	    frames % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE);
	if (lasted >= NSEC_PER_SEC) {
		/* what was written before the latest write took the time between the first and the latest */
		printf(" at %llu frames a second", (frames - latest) * NSEC_PER_SEC / lasted);
	}
	printf(", %llu.%02llu s of it sound, peak %u%% of full scale", sound / HAKIOS_AUDIO_RATE,
	    sound % HAKIOS_AUDIO_RATE * 100 / HAKIOS_AUDIO_RATE, loudest * 100 / 32768);
	if (lost) {
		printf(", %llu ms lost (the sink was full)", lost * 1000 / HAKIOS_AUDIO_RATE);
	}
	printf("\n");
}

/* With audio_lock held. */
static void
audio_record(const int16_t *frames, uint32_t count)
{
	struct rec_header *header = (struct rec_header *)rec_base;
	struct rec_block *block;
	uint64_t bytes = (uint64_t)count * HAKIOS_AUDIO_FRAME;

	if (rec_base == NULL || rec_frames >= rec_frames_max || rec_used + sizeof(*block) + bytes > rec_size) {
		return;
	}
	block = (struct rec_block *)(rec_base + rec_used);
	absolutetime_to_nanoseconds(mach_absolute_time(), &block->nanoseconds);
	block->frames = count;
	block->reserved = 0;
	memcpy(block + 1, frames, bytes);
	rec_used += sizeof(*block) + bytes;
	rec_frames += count;
	header->blocks++;
	loader_sound[1] = rec_used;
	if (rec_frames >= rec_frames_max) {
		printf("hakios-audio: recording finished: %llu s in %u writes\n", rec_frames / HAKIOS_AUDIO_RATE, header->blocks);
	}
}

bool
hakios_audio_recording_fed(void)
{
	return rec_fed && rec_base != NULL && rec_frames < rec_frames_max;
}

bool
hakios_audio_recording_mic(void)
{
	return rec_mic && rec_base != NULL && rec_frames < rec_frames_max;
}

/* From the speakers' feeder: what the guard let through, into the recording (rec_sound_fed=1). */
void
hakios_audio_record_fed(const int16_t *frames, uint32_t count)
{
	lck_mtx_lock(&audio_lock);
	audio_record(frames, count);
	lck_mtx_unlock(&audio_lock);
}

static void
audio_play(const int16_t *frames, uint32_t count)
{
	uint32_t loudest = 0, taken = 0;
	uint64_t deadline;

	for (uint32_t i = 0; i < count * HAKIOS_AUDIO_CHANNELS; i++) {
		uint32_t level = frames[i] < 0 ? -(int32_t)frames[i] : frames[i];

		if (level > loudest) {
			loudest = level;
		}
	}
	lck_mtx_lock(&audio_lock);
	if (!rec_fed && !rec_mic) {
		audio_record(frames, count);
	}
	if (audio_sink != NULL) {
		taken = audio_sink(frames, count);
		stretch_lost += count - taken;
	}
	stretch_last = mach_absolute_time();
	if (stretch_frames == 0) {
		stretch_first = stretch_last;
	}
	stretch_frames += count;
	stretch_latest = count;
	if (loudest > SILENCE) {
		stretch_sound += count;
	}
	if (loudest > stretch_peak) {
		stretch_peak = loudest;
	}
	if (!report_armed && report_call != NULL) {
		report_armed = true;
		clock_interval_to_deadline(2 * QUIET_MS, NSEC_PER_MSEC, &deadline);
		thread_call_enter_delayed(report_call, deadline);
	}
	lck_mtx_unlock(&audio_lock);
}

void
hakios_audio_set_sink(const char *name, hakios_audio_sink_t sink)
{
	lck_mtx_lock(&audio_lock);
	audio_sink = sink;
	lck_mtx_unlock(&audio_lock);
	printf("hakios-audio: sound goes to %s\n", name);
}

static int
audio_open(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
audio_close(__unused dev_t dev, __unused int flags, __unused int devtype, __unused struct proc *p)
{
	return 0;
}

static int
audio_write(__unused dev_t dev, struct uio *uio, __unused int ioflag)
{
	int16_t frames[CHUNK_FRAMES * HAKIOS_AUDIO_CHANNELS];
	int error = 0;

	while (uio_resid(uio) >= HAKIOS_AUDIO_FRAME) {
		user_ssize_t bytes = uio_resid(uio);

		if (bytes > (user_ssize_t)sizeof(frames)) {
			bytes = sizeof(frames);
		}
		bytes -= bytes % HAKIOS_AUDIO_FRAME;
		error = uiomove((caddr_t)frames, (int)bytes, uio);
		if (error) {
			break;
		}
		audio_play(frames, (uint32_t)(bytes / HAKIOS_AUDIO_FRAME));
	}
	return error;
}

/* the speakers' volume, as iOS sets it (sys/hakios.audio.h): kept for the sink's driver to look at */
static uint32_t volume_below, volume_generation;
static bool volume_muted;

static int
audio_ioctl(__unused dev_t dev, u_long command, caddr_t data, __unused int flags, __unused struct proc *p)
{
	const struct hakios_audio_volume *volume = (const struct hakios_audio_volume *)data;

	if (command != HAKIOS_AUDIO_SET_VOLUME) {
		return ENOTTY;
	}
	lck_mtx_lock(&audio_lock);
	volume_below = volume->below;
	volume_muted = volume->muted != 0;
	volume_generation++;
	lck_mtx_unlock(&audio_lock);
	printf("hakios-audio: the volume: %s%u.%03u dB under the loudest\n", volume->muted ? "muted; " : "", volume->below / 8,
	    volume->below % 8 * 125);
	return 0;
}

bool
hakios_audio_volume(uint32_t *below, bool *muted, uint32_t *generation)
{
	lck_mtx_lock(&audio_lock);
	*below = volume_below;
	*muted = volume_muted;
	*generation = volume_generation;
	lck_mtx_unlock(&audio_lock);
	return *generation != 0;
}

static const struct cdevsw audio_cdevsw = {
	.d_open = audio_open, .d_close = audio_close, .d_read = eno_rdwrt, .d_write = audio_write,
	.d_ioctl = audio_ioctl, .d_stop = eno_stop, .d_reset = eno_reset, .d_select = eno_select,
	.d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static void
audio_recording_init(void)
{
	struct rec_header *header;
	uint32_t seconds = 0, fed = 0;
	vm_offset_t memory = 0;
	uint64_t size;

	if (!PE_parse_boot_argn("rec_sound", &seconds, sizeof(seconds)) || seconds == 0) {
		return;
	}
	if (seconds > REC_MAX_SECONDS) {
		seconds = REC_MAX_SECONDS;
	}
	/* the samples, and a block header for every write of ten milliseconds or more */
	size = sizeof(*header) + (uint64_t)seconds * (HAKIOS_AUDIO_RATE * HAKIOS_AUDIO_FRAME + 100 * sizeof(struct rec_block));
	size = round_page(size);
	/* one piece of physical memory: the loader will send it over USB as it lies */
	if (kmem_alloc_contig(kernel_map, &memory, size, PAGE_MASK, 0, 0, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("hakios-audio: no memory for a recording of %u s (%llu MB)\n", seconds, size >> 20);
		return;
	}
	header = (struct rec_header *)memory;
	memcpy(header->magic, "RWSND001", 8);
	header->rate = HAKIOS_AUDIO_RATE;
	header->channels = HAKIOS_AUDIO_CHANNELS;
	rec_size = size;
	rec_used = sizeof(*header);
	rec_frames_max = (uint64_t)seconds * HAKIOS_AUDIO_RATE;
	rec_base = (uint8_t *)memory;
	loader_sound[0] = kvtophys(memory);
	loader_sound[1] = rec_used;
	loader_sound[2] = (uint64_t)memory;
	PE_parse_boot_argn("rec_sound_fed", &fed, sizeof(fed));
	rec_fed = fed != 0;
	fed = 0;
	PE_parse_boot_argn("rec_sound_mic", &fed, sizeof(fed));
	rec_mic = fed != 0;
	printf("hakios-audio: recording the first %u s of sound%s, into %llu MB at %#llx\n", seconds,
	    rec_fed ? " as the speakers' guard lets it through" : rec_mic ? " the microphone hears (in both channels)" : "", size >> 20,
	    loader_sound[0]);
}

extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void delay(int usec);
extern kern_return_t thread_terminate(thread_t thread);
extern void loader_log_line(const char *line);
extern void delay_for_interval(uint32_t interval, uint32_t scale_factor);
extern vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
extern void delay(int usec);
extern bool hakios_mtk_pmic_read(uint32_t address, uint16_t *value);
extern bool hakios_mtk_pmic_write(uint32_t address, uint16_t value);

static int mtka_log(const char *format, ...) __printflike(1, 2);

static int
mtka_log(const char *format, ...)
{
	char line[384];
	va_list list;

	va_start(list, format);
	vsnprintf(line, sizeof(line), format, list);
	va_end(list);
	loader_log_line(line);
	return printf("%s", line);
}

#define MTKA_TOP_PHYS           0x10000000UL
#define MTKA_INFRA_PHYS         0x10001000UL
#define MTKA_GPIO_PHYS          0x10005000UL
#define MTKA_SPM_PHYS           0x10006000UL
#define MTKA_I2C5_PHYS          0x11017000UL
#define MTKA_IMPC_PHYS          0x1101b000UL
#define MTKA_AFE_PHYS           0x11210000UL
#define MTKA_SRAM_PHYS          0x11212000UL

#define MI2C_DATA_PORT          0x00u
#define MI2C_INTR_MASK          0x08u
#define MI2C_INTR_STAT          0x0cu
#define MI2C_CONTROL            0x10u
#define MI2C_TRANSFER_LEN       0x14u
#define MI2C_TRANSAC_LEN        0x18u
#define MI2C_DELAY_LEN          0x1cu
#define MI2C_TIMING             0x20u
#define MI2C_START              0x24u
#define MI2C_EXT_CONF           0x28u
#define MI2C_LTIMING            0x2cu
#define MI2C_IO_CONFIG          0x34u
#define MI2C_FIFO_ADDR_CLR      0x38u
#define MI2C_TRANSFER_LEN_AUX   0x44u
#define MI2C_CLOCK_DIV          0x48u
#define MI2C_SOFTRESET          0x50u
#define MI2C_SLAVE_ADDR1        0x94u

#define AFE_TOP_CON0            0x000u
#define AFE_TOP_CON1            0x004u
#define AFE_DAC_CON0            0x010u
#define AFE_CONN3               0x02cu
#define AFE_CONN4               0x030u
#define AFE_DL1_CON0            0x04cu
#define AFE_DL1_BASE_MSB        0x050u
#define AFE_DL1_BASE            0x054u
#define AFE_DL1_CUR_MSB         0x058u
#define AFE_DL1_CUR             0x05cu
#define AFE_DL1_END_MSB         0x060u
#define AFE_DL1_END             0x064u
#define AFE_ADDA_DL_SRC2_CON0   0x108u
#define AFE_ADDA_DL_SRC2_CON1   0x10cu
#define AFE_ADDA_UL_DL_CON0     0x124u
#define AFE_ADDA_PREDIS_CON0    0x260u
#define AFE_ADDA_PREDIS_CON1    0x264u
#define AFE_ADDA_DL_SDM_DCCOMP  0xc50u
#define AFE_ADDA_DL_SDM_DITHER  0xc70u
#define AFE_ADDA_DL_SDM_AUTORST 0xc74u
#define AFE_AGENT_ON            0x1b00u
#define AFE_AGENT_ON_SET        0x1b04u
#define AFE_AGENT_ON_CLR        0x1b08u

#define MTKA_DMA_BYTES          16384u
#define MTKA_DMA_FRAMES         (MTKA_DMA_BYTES / 4u)
#define MTKA_SW_FRAMES          16384u
#define MTKA_SW_MASK            (MTKA_SW_FRAMES - 1u)
#define MTKA_LEAD_FRAMES        1440u

struct fs1815_reg {
	uint8_t reg;
	uint8_t pos;
	uint8_t len;
	uint16_t val;
};

static const struct fs1815_reg mtka_fs1815_common[] = {
	{ 0x11, 0, 15, 0x0001 },
	{ 0x3e, 0, 15, 0x8500 },
	{ 0x3f, 0, 15, 0x8110 },
	{ 0x4c, 0, 15, 0x7008 },
	{ 0x2a, 0, 15, 0x0030 },
	{ 0x58, 0, 15, 0x827a },
	{ 0x59, 0, 15, 0xd821 },
	{ 0x5a, 0, 15, 0xd841 },
	{ 0x5b, 0, 15, 0xd07b },
	{ 0x5c, 0, 15, 0xd800 },
	{ 0x88, 0, 15, 0xa000 },
	{ 0x89, 0, 15, 0x0032 },
	{ 0xbc, 4,  4, 0x0002 },
	{ 0x4c, 3,  0, 0x0000 },
	{ 0x22, 0, 15, 0x0028 },
	{ 0x23, 0, 15, 0x0027 },
	{ 0xb8, 0, 15, 0x0002 },
	{ 0x5d, 0, 15, 0xa001 },
};

static const struct fs1815_reg mtka_fs1815_music[] = {
	{ 0x20,  0, 15, 0x07c2 },
	{ 0x18,  0, 15, 0x000a },
	{ 0x3f, 15,  0, 0x0000 },
	{ 0xbc, 15,  0, 0x0000 },
	{ 0x1f,  0, 15, 0xca91 },
	{ 0x58,  0, 15, 0x821a },
	{ 0x59, 12,  3, 0x0000 },
	{ 0x19,  0,  4, 0x0009 },
	{ 0x5a,  0, 15, 0xf8e0 },
	{ 0x1f,  0, 15, 0x0000 },
};

static vm_offset_t mtka_i2c5, mtka_afe;
static volatile uint32_t *mtka_dma_ring;
static uint64_t mtka_dma_pa;
static uint32_t mtka_dma_wr;
static volatile bool mtka_running;
static volatile bool mtka_stopping;
static bool mtka_amp_present[2];
static bool mtka_pmic_up;
static const uint8_t mtka_amp_addr[2] = { 0x34u, 0x35u };

static LCK_GRP_DECLARE(mtka_fifo_grp, "mtkaudio-fifo");
static LCK_SPIN_DECLARE(mtka_fifo_lock, &mtka_fifo_grp);
static uint32_t mtka_sw_fifo[MTKA_SW_FRAMES];
static uint32_t mtka_sw_rd, mtka_sw_wr;

static const uint16_t mtka_db_gain[64] = {
	32768, 29205, 26029, 23198, 20675, 18427, 16423, 14637,
	13045, 11626, 10362,  9235,  8231,  7336,  6538,  5827,
	 5193,  4629,  4125,  3677,  3277,  2920,  2603,  2320,
	 2068,  1843,  1642,  1464,  1305,  1163,  1036,   924,
	  823,   734,   654,   583,   519,   463,   413,   368,
	  328,   292,   260,   232,   207,   184,   164,   146,
	  130,   116,   104,    92,    82,    73,    65,    58,
	   52,    46,    41,    37,    33,    29,    26,    23
};

static inline uint32_t
mtka_rd(vm_offset_t base, uint32_t off)
{
	return *(volatile uint32_t *)(base + off);
}

static inline void
mtka_wr(vm_offset_t base, uint32_t off, uint32_t val)
{
	*(volatile uint32_t *)(base + off) = val;
}

static inline uint8_t
mtka_rd8(vm_offset_t base, uint32_t off)
{
	return *(volatile uint8_t *)(base + off);
}

static inline void
mtka_wr8(vm_offset_t base, uint32_t off, uint8_t val)
{
	*(volatile uint8_t *)(base + off) = val;
}

static void
mtka_pmic_upd(uint32_t reg, uint16_t mask, uint16_t val)
{
	uint16_t cur = 0;

	if (hakios_mtk_pmic_read(reg, &cur)) {
		hakios_mtk_pmic_write(reg, (uint16_t)((cur & ~mask) | (val & mask)));
	}
}

static void
mtka_gpio_out(vm_offset_t gpio, uint32_t pin, bool high)
{
	uint32_t m_off = 0x300u + (pin / 8u) * 0x10u;
	uint32_t m_sft = (pin % 8u) * 4u;
	uint32_t d_off = (pin / 32u) * 0x10u;
	uint32_t bit = 1u << (pin % 32u);

	mtka_wr(gpio, m_off, mtka_rd(gpio, m_off) & ~(0xfu << m_sft));
	mtka_wr(gpio, d_off + 0x04u, bit);
	mtka_wr(gpio, 0x100u + d_off + (high ? 0x04u : 0x08u), bit);
	__builtin_arm_dsb(0xf);
}

static void
mtka_i2c_prep(vm_offset_t bus)
{
	mtka_wr(bus, MI2C_SOFTRESET, 1u);
	__builtin_arm_dsb(0xf);
	delay(50);
	mtka_wr(bus, MI2C_INTR_MASK, 0u);
	mtka_wr(bus, MI2C_INTR_STAT, 0xffffu);
	mtka_wr(bus, MI2C_IO_CONFIG, 0x03u);
	mtka_wr(bus, MI2C_CLOCK_DIV, 0x0404u);
	mtka_wr(bus, MI2C_TIMING, 0x0310u);
	mtka_wr(bus, MI2C_LTIMING, 0x0310u);
	mtka_wr(bus, MI2C_EXT_CONF, 0x1800u);
	mtka_wr(bus, MI2C_DELAY_LEN, 2u);
	__builtin_arm_dsb(0xf);
}

static int
mtka_i2c_wait(vm_offset_t bus)
{
	for (int i = 0; i < 4000; i++) {
		uint32_t st = mtka_rd(bus, MI2C_INTR_STAT);
		if (st & 0x17u) {
			mtka_wr(bus, MI2C_INTR_STAT, st);
			if ((st & 0x17u) != 1u) {
				mtka_i2c_prep(bus);
				return -(int)(st & 0xffffu);
			}
			return 0;
		}
		delay(5);
	}
	mtka_i2c_prep(bus);
	return -999;
}

static int
mtka_i2c_read16(vm_offset_t bus, uint8_t addr7, uint8_t reg, uint16_t *out)
{
	int rc;

	mtka_wr(bus, MI2C_FIFO_ADDR_CLR, 1u);
	mtka_wr(bus, MI2C_INTR_STAT, 0xffffu);
	mtka_wr(bus, MI2C_CONTROL, 0x28u);
	mtka_wr(bus, MI2C_SLAVE_ADDR1, (uint32_t)addr7 << 1);
	mtka_wr(bus, MI2C_TRANSFER_LEN, 1u);
	mtka_wr(bus, MI2C_TRANSFER_LEN_AUX, 0u);
	mtka_wr(bus, MI2C_TRANSAC_LEN, 1u);
	mtka_wr8(bus, MI2C_DATA_PORT, reg);
	__builtin_arm_dsb(0xf);
	mtka_wr(bus, MI2C_START, 1u);
	rc = mtka_i2c_wait(bus);
	if (rc != 0) {
		return rc;
	}

	mtka_wr(bus, MI2C_FIFO_ADDR_CLR, 1u);
	mtka_wr(bus, MI2C_INTR_STAT, 0xffffu);
	mtka_wr(bus, MI2C_CONTROL, 0x28u);
	mtka_wr(bus, MI2C_SLAVE_ADDR1, ((uint32_t)addr7 << 1) | 1u);
	mtka_wr(bus, MI2C_TRANSFER_LEN, 2u);
	mtka_wr(bus, MI2C_TRANSFER_LEN_AUX, 0u);
	mtka_wr(bus, MI2C_TRANSAC_LEN, 1u);
	__builtin_arm_dsb(0xf);
	mtka_wr(bus, MI2C_START, 1u);
	rc = mtka_i2c_wait(bus);
	if (rc != 0) {
		return rc;
	}
	uint8_t hi = mtka_rd8(bus, MI2C_DATA_PORT);
	uint8_t lo = mtka_rd8(bus, MI2C_DATA_PORT);
	*out = ((uint16_t)hi << 8) | lo;
	return 0;
}

static int
mtka_i2c_write16(vm_offset_t bus, uint8_t addr7, uint8_t reg, uint16_t val)
{
	mtka_wr(bus, MI2C_FIFO_ADDR_CLR, 1u);
	mtka_wr(bus, MI2C_INTR_STAT, 0xffffu);
	mtka_wr(bus, MI2C_CONTROL, 0x28u);
	mtka_wr(bus, MI2C_SLAVE_ADDR1, (uint32_t)addr7 << 1);
	mtka_wr(bus, MI2C_TRANSFER_LEN, 3u);
	mtka_wr(bus, MI2C_TRANSFER_LEN_AUX, 0u);
	mtka_wr(bus, MI2C_TRANSAC_LEN, 1u);
	mtka_wr8(bus, MI2C_DATA_PORT, reg);
	mtka_wr8(bus, MI2C_DATA_PORT, (uint8_t)(val >> 8));
	mtka_wr8(bus, MI2C_DATA_PORT, (uint8_t)(val & 0xffu));
	__builtin_arm_dsb(0xf);
	mtka_wr(bus, MI2C_START, 1u);
	return mtka_i2c_wait(bus);
}

static int
mtka_fs1815_upd(vm_offset_t bus, uint8_t addr7, const struct fs1815_reg *r, uint16_t val)
{
	if (r->pos == 0 && r->len == 15) {
		return mtka_i2c_write16(bus, addr7, r->reg, val);
	}
	uint16_t cur = 0;
	int rc = mtka_i2c_read16(bus, addr7, r->reg, &cur);
	if (rc != 0) {
		return rc;
	}
	uint16_t mask = (uint16_t)(((1u << (r->len + 1u)) - 1u) << r->pos);
	uint16_t next = (uint16_t)((cur & ~mask) | ((val << r->pos) & mask));
	return mtka_i2c_write16(bus, addr7, r->reg, next);
}

static bool
mtka_init_fs1815(vm_offset_t bus, uint8_t addr7, bool is_second)
{
	uint16_t devid = 0, revid = 0, chipini = 0, st = 0, ana = 0, dig = 0;
	int rc;

	for (int retry = 0; retry < 5; retry++) {
		uint16_t dummy = 0;
		mtka_i2c_write16(bus, addr7, 0x10u, 0x0002u);
		mtka_i2c_read16(bus, addr7, 0x10u, &dummy);
		delay(15000);
		mtka_i2c_write16(bus, addr7, 0x10u, 0x0001u);
		if (mtka_i2c_read16(bus, addr7, 0x0eu, &chipini) == 0 &&
		    (chipini == 0x0003u || chipini == 0x0300u)) {
			break;
		}
	}

	rc = mtka_i2c_read16(bus, addr7, 0x01u, &devid);
	mtka_i2c_read16(bus, addr7, 0x02u, &revid);
	mtka_log("mtkaudio: fs1815 %#x rc=%d devid=%#04x revid=%#04x ini=%#04x\n",
	    addr7, rc, devid, revid, chipini);
	if (rc != 0) {
		return false;
	}

	mtka_i2c_write16(bus, addr7, 0x14u, (uint16_t)(229u << 1));
	for (uint32_t i = 0; i < sizeof(mtka_fs1815_common) / sizeof(mtka_fs1815_common[0]); i++) {
		mtka_fs1815_upd(bus, addr7, &mtka_fs1815_common[i], mtka_fs1815_common[i].val);
	}
	for (uint32_t i = 0; i < sizeof(mtka_fs1815_music) / sizeof(mtka_fs1815_music[0]); i++) {
		uint16_t val = mtka_fs1815_music[i].val;
		if (mtka_fs1815_music[i].reg == 0x19u) {
			val = is_second ? 0x000au : 0x0009u;
		}
		mtka_fs1815_upd(bus, addr7, &mtka_fs1815_music[i], val);
	}
	if (revid == 0x0011u) {
		mtka_i2c_write16(bus, addr7, 0xbcu, 0x9433u);
	}

	mtka_i2c_write16(bus, addr7, 0x11u, 0x008fu);
	mtka_i2c_write16(bus, addr7, 0x10u, 0x0000u);
	delay(15000);

	mtka_i2c_read16(bus, addr7, 0x00u, &st);
	mtka_i2c_read16(bus, addr7, 0x03u, &ana);
	mtka_i2c_read16(bus, addr7, 0x04u, &dig);
	mtka_log("mtkaudio: fs1815 %#x up st=%#04x ana=%#04x dig=%#04x\n", addr7, st, ana, dig);
	return true;
}

static void
mtka_pmic_dac_up(void)
{
	uint16_t vaud = 0, ckpdn = 0, atop = 0, ana0 = 0;

	mtka_pmic_upd(0x1ac4u, 0x0001u, 0x0001u);
	mtka_pmic_upd(0x07acu, (uint16_t)(1u << 13), (uint16_t)(1u << 13));
	mtka_pmic_upd(0x2422u, (uint16_t)(1u << 4), 0x0000u);
	mtka_pmic_upd(0x2394u, 0x000du, 0x0001u);
	delay(500);
	mtka_pmic_upd(0x220cu, 0x0066u, 0x0000u);
	delay(300);
	mtka_pmic_upd(0x2292u, 0x00ccu, 0x0000u);
	delay(300);

	mtka_pmic_upd(0x00dcu, 0x01f8u, 0x01f8u);
	mtka_pmic_upd(0x00dau, 0xffffu, 0x0249u);
	hakios_mtk_pmic_write(0x00d8u, 0x0249u);

	hakios_mtk_pmic_write(0x229au, 0x0006u);
	hakios_mtk_pmic_write(0x2296u, 0xcba1u);
	hakios_mtk_pmic_write(0x229au, 0x0003u);
	hakios_mtk_pmic_write(0x229au, 0x000bu);

	mtka_pmic_upd(0x2288u, 0x0001u, 0x0001u);
	mtka_pmic_upd(0x228au, 0x0001u, 0x0001u);

	hakios_mtk_pmic_write(0x240cu, 0x4000u);
	hakios_mtk_pmic_write(0x223cu, 0x0001u);
	hakios_mtk_pmic_write(0x223eu, 0x002cu);
	hakios_mtk_pmic_write(0x223au, 0x0001u);
	hakios_mtk_pmic_write(0x2242u, 0x0003u);
	hakios_mtk_pmic_write(0x2240u, 0x0000u);
	delay(300);

	mtka_pmic_upd(0x2424u, 0x1055u, 0x1055u);
	hakios_mtk_pmic_write(0x2426u, 0x0001u);
	delay(150);

	mtka_pmic_upd(0x241eu, 0x0007u, 0x0000u);
	hakios_mtk_pmic_write(0x2488u, 0x010bu);

	hakios_mtk_pmic_write(0x2420u, 0x0055u);
	mtka_pmic_upd(0x241eu, 0xff80u, 0x4900u);
	hakios_mtk_pmic_write(0x2420u, 0x0055u);

	hakios_mtk_pmic_write(0x241au, 0x0000u);
	hakios_mtk_pmic_write(0x241cu, 0x0000u);

	hakios_mtk_pmic_write(0x2416u, 0x0110u);
	hakios_mtk_pmic_write(0x2416u, 0x0112u);
	hakios_mtk_pmic_write(0x2416u, 0x0113u);

	hakios_mtk_pmic_write(0x2414u, 0x0010u);
	hakios_mtk_pmic_write(0x2414u, 0x0090u);
	hakios_mtk_pmic_write(0x2414u, 0x0092u);
	hakios_mtk_pmic_write(0x2414u, 0x0093u);

	hakios_mtk_pmic_write(0x248au, 0x0408u);
	hakios_mtk_pmic_write(0x248eu, 0x0008u);

	mtka_pmic_upd(0x2422u, 0x0001u, 0x0001u);
	mtka_pmic_upd(0x2408u, 0x000fu, 0x000fu);
	hakios_mtk_pmic_write(0x241au, 0x0001u);

	hakios_mtk_pmic_write(0x2416u, 0x0117u);
	hakios_mtk_pmic_write(0x2414u, 0x009bu);

	mtka_pmic_up = true;
	hakios_mtk_pmic_read(0x1ac4u, &vaud);
	hakios_mtk_pmic_read(0x220cu, &ckpdn);
	hakios_mtk_pmic_read(0x2292u, &atop);
	hakios_mtk_pmic_read(0x2408u, &ana0);
	mtka_log("mtkaudio: pmic mt6366 up vaud=%#x ckpdn=%#x atop=%#x ana0=%#x\n", vaud, ckpdn, atop, ana0);
}

static void
mtka_fifo_push_raw(const int16_t *frames, uint32_t count, uint32_t gain)
{
	lck_spin_lock(&mtka_fifo_lock);
	for (uint32_t i = 0; i < count; i++) {
		uint32_t used = mtka_sw_wr - mtka_sw_rd;
		if (used >= MTKA_SW_FRAMES) {
			mtka_sw_rd++;
		}
		int32_t l = ((int32_t)frames[i * 2u] * (int32_t)gain) >> 15;
		int32_t r = ((int32_t)frames[i * 2u + 1u] * (int32_t)gain) >> 15;
		uint32_t packed = ((uint32_t)(uint16_t)(int16_t)l) | ((uint32_t)(uint16_t)(int16_t)r << 16);
		mtka_sw_fifo[mtka_sw_wr & MTKA_SW_MASK] = packed;
		mtka_sw_wr++;
	}
	lck_spin_unlock(&mtka_fifo_lock);
}

static uint32_t
mtka_audio_sink(const int16_t *frames, uint32_t count)
{
	uint32_t gain = 32768u;

	if (!mtka_running || count == 0) {
		return count;
	}
	if (volume_muted) {
		gain = 0u;
	} else {
		uint32_t db = volume_below / 8u;
		if (db >= 64u) {
			gain = 0u;
		} else {
			gain = mtka_db_gain[db];
		}
	}
	mtka_fifo_push_raw(frames, count, gain);
	return count;
}

static void
mtka_enqueue_chime(void)
{
	static int16_t chime[256 * 2];
	uint32_t total = 14400u;
	uint32_t done = 0u;
	const uint32_t half_period = 41u;

	while (done < total) {
		uint32_t chunk = total - done;
		if (chunk > 256u) {
			chunk = 256u;
		}
		for (uint32_t i = 0; i < chunk; i++) {
			uint32_t idx = done + i;
			uint32_t ph = idx % (half_period * 2u);
			int32_t tri = ph < half_period ? (int32_t)ph : (int32_t)(half_period * 2u - ph);
			int32_t wave = ((tri * 2 - (int32_t)half_period) * 6000) / (int32_t)half_period;
			if (idx < 960u) {
				wave = (wave * (int32_t)idx) / 960;
			} else if (idx > total - 2400u) {
				wave = (wave * (int32_t)(total - idx)) / 2400;
			}
			chime[i * 2u] = (int16_t)wave;
			chime[i * 2u + 1u] = (int16_t)wave;
		}
		mtka_fifo_push_raw(chime, chunk, 32768u);
		done += chunk;
	}
}

static void
mtka_feeder_thread(__unused void *parameter, __unused wait_result_t result)
{
	while (!mtka_stopping) {
		uint32_t cur = mtka_rd(mtka_afe, AFE_DL1_CUR);
		if (cur >= (uint32_t)mtka_dma_pa && cur < (uint32_t)(mtka_dma_pa + MTKA_DMA_BYTES)) {
			uint32_t hw = (cur - (uint32_t)mtka_dma_pa) >> 2;
			uint32_t ahead = (mtka_dma_wr - hw) & (MTKA_DMA_FRAMES - 1u);
			if (ahead > MTKA_DMA_FRAMES / 2u) {
				mtka_dma_wr = (hw + 64u) & (MTKA_DMA_FRAMES - 1u);
				ahead = 64u;
			}
			if (ahead < MTKA_LEAD_FRAMES) {
				uint32_t need = MTKA_LEAD_FRAMES - ahead;
				uint32_t tmp[256];
				while (need > 0u) {
					uint32_t chunk = need > 256u ? 256u : need;
					lck_spin_lock(&mtka_fifo_lock);
					for (uint32_t i = 0; i < chunk; i++) {
						if (mtka_sw_wr != mtka_sw_rd) {
							tmp[i] = mtka_sw_fifo[mtka_sw_rd & MTKA_SW_MASK];
							mtka_sw_rd++;
						} else {
							tmp[i] = 0u;
						}
					}
					lck_spin_unlock(&mtka_fifo_lock);
					for (uint32_t i = 0; i < chunk; i++) {
						mtka_dma_ring[mtka_dma_wr & (MTKA_DMA_FRAMES - 1u)] = tmp[i];
						mtka_dma_wr++;
					}
					need -= chunk;
				}
				__builtin_arm_dsb(0xf);
			}
		}
		delay_for_interval(8, 1000 * 1000);
	}
	thread_terminate(current_thread());
}

static void
mtkaudio_thread(__unused void *parameter, __unused wait_result_t result)
{
	vm_offset_t top = ml_io_map(MTKA_TOP_PHYS, 0x1000);
	vm_offset_t infra = ml_io_map(MTKA_INFRA_PHYS, 0x1000);
	vm_offset_t gpio = ml_io_map(MTKA_GPIO_PHYS, 0x1000);
	vm_offset_t spm = ml_io_map(MTKA_SPM_PHYS, 0x1000);
	vm_offset_t impc = ml_io_map(MTKA_IMPC_PHYS, 0x1000);
	vm_offset_t i2c5 = ml_io_map(MTKA_I2C5_PHYS, 0x1000);
	vm_offset_t afe = ml_io_map(MTKA_AFE_PHYS, 0x2000);
	vm_offset_t sram = ml_io_map(MTKA_SRAM_PHYS, MTKA_DMA_BYTES);

	if (!top || !infra || !gpio || !spm || !impc || !i2c5 || !afe || !sram) {
		mtka_log("mtkaudio: map failed\n");
		thread_terminate(current_thread());
		return;
	}

	delay_for_interval(800, 1000 * 1000);

	mtka_wr(infra, 0x84u, (1u << 11) | (1u << 12));
	mtka_wr(infra, 0x8cu, 1u << 25);
	mtka_wr(infra, 0xa8u, 1u << 4);
	mtka_wr(infra, 0xd4u, 1u << 31);
	mtka_wr(top, 0x88u, 1u << 31);
	mtka_wr(top, 0x98u, 1u << 7);
	mtka_wr(top, 0xb8u, 1u << 15);
	mtka_wr(top, 0xd8u, 1u << 7);
	mtka_wr(top, 0xe8u, 1u << 7);
	mtka_wr(top, 0x108u, 1u << 7);
	mtka_wr(top, 0x08u, (1u << 0) | (1u << 1) | (1u << 10) | (1u << 17) | (1u << 21) | (1u << 29));
	mtka_wr(impc, 0xe04u, (1u << 1) | (1u << 2));
	__builtin_arm_dsb(0xf);
	delay(100);

	mtka_wr(spm, 0x000u, (mtka_rd(spm, 0x000u) & ~0xffff0001u) | 0x0b160001u);
	__builtin_arm_dsb(0xf);
	uint32_t v = mtka_rd(spm, 0x358u);
	if (!((mtka_rd(spm, 0x16cu) & (1u << 22)) && (mtka_rd(spm, 0x170u) & (1u << 22)))) {
		mtka_wr(spm, 0x358u, v | (1u << 2));
		delay(2000);
		uint32_t w = v | (1u << 2) | (1u << 3);
		mtka_wr(spm, 0x358u, w);
		mtka_wr(spm, 0x358u, w & ~(1u << 4));
		mtka_wr(spm, 0x358u, w & ~((1u << 1) | (1u << 4)));
		delay(5000);
		w = (w & ~((1u << 1) | (1u << 4))) | 1u;
		mtka_wr(spm, 0x358u, w);
		mtka_wr(spm, 0x358u, w & ~(1u << 8));
		for (int i = 0; i < 50; i++) {
			if (!(mtka_rd(spm, 0x358u) & (1u << 12))) {
				break;
			}
			delay(1000);
		}
		for (int i = 0; i < 100; i++) {
			if ((mtka_rd(spm, 0x16cu) & (1u << 22)) && (mtka_rd(spm, 0x170u) & (1u << 22))) {
				break;
			}
			delay(1000);
		}
	}
	mtka_wr(infra, 0x718u, 1u << 4);
	__builtin_arm_dsb(0xf);
	delay(100);

	mtka_wr(gpio, 0x450u, (mtka_rd(gpio, 0x450u) & ~0x000ffff0u) | 0x00011110u);
	__builtin_arm_dsb(0xf);

	uint32_t top0_pre = mtka_rd(afe, AFE_TOP_CON0);
	mtka_wr(afe, AFE_TOP_CON0, (top0_pre & ~0x1f0c0304u) | (1u << 29));
	__builtin_arm_dsb(0xf);

	mtka_dma_ring = (volatile uint32_t *)sram;
	mtka_dma_pa = MTKA_SRAM_PHYS;
	for (uint32_t i = 0; i < MTKA_DMA_FRAMES; i++) {
		mtka_dma_ring[i] = 0u;
	}
	__builtin_arm_dsb(0xf);

	mtka_wr(afe, AFE_AGENT_ON_CLR, 1u << 4);
	mtka_wr(afe, AFE_DAC_CON0, mtka_rd(afe, AFE_DAC_CON0) & ~1u);
	mtka_wr(afe, AFE_ADDA_DL_SRC2_CON0, 0u);
	mtka_wr(afe, AFE_ADDA_UL_DL_CON0, 0u);
	mtka_wr(afe, AFE_DL1_BASE_MSB, 0u);
	mtka_wr(afe, AFE_DL1_BASE, (uint32_t)mtka_dma_pa);
	mtka_wr(afe, AFE_DL1_END_MSB, 0u);
	mtka_wr(afe, AFE_DL1_END, (uint32_t)(mtka_dma_pa + MTKA_DMA_BYTES - 1u));
	mtka_wr(afe, AFE_DL1_CON0, 0x0a001020u);

	mtka_wr(afe, AFE_CONN3, mtka_rd(afe, AFE_CONN3) | (1u << 5));
	mtka_wr(afe, AFE_CONN4, mtka_rd(afe, AFE_CONN4) | (1u << 6));

	mtka_wr(afe, AFE_ADDA_PREDIS_CON0, 0u);
	mtka_wr(afe, AFE_ADDA_PREDIS_CON1, 0u);
	mtka_wr(afe, AFE_ADDA_DL_SRC2_CON1, 0xf74f0000u);
	mtka_wr(afe, AFE_ADDA_DL_SDM_DCCOMP, (mtka_rd(afe, AFE_ADDA_DL_SDM_DCCOMP) & ~((1u << 28) | 0x3fu)) | 0x1du);
	mtka_wr(afe, AFE_ADDA_DL_SDM_DITHER, mtka_rd(afe, AFE_ADDA_DL_SDM_DITHER) | (1u << 20));
	mtka_wr(afe, AFE_ADDA_DL_SDM_AUTORST, 0x190000u | (1u << 28) | (1u << 31));
	mtka_wr(afe, AFE_ADDA_DL_SRC2_CON0, (8u << 28) | (3u << 24) | (1u << 12) | (1u << 11) | (1u << 1) | 1u);
	mtka_wr(afe, AFE_ADDA_UL_DL_CON0, 1u);
	mtka_wr(afe, AFE_DAC_CON0, mtka_rd(afe, AFE_DAC_CON0) | 1u);
	mtka_wr(afe, AFE_AGENT_ON_SET, 1u << 4);
	__builtin_arm_dsb(0xf);

	uint32_t cur0 = mtka_rd(afe, AFE_DL1_CUR);
	delay(15000);
	uint32_t cur1 = mtka_rd(afe, AFE_DL1_CUR);

	mtka_log("mtkaudio: afe adda top0=%#x->%#x dlsrc=%#x uldl=%#x cur=%#x->%#x gpio21=%#x\n",
	    top0_pre, mtka_rd(afe, AFE_TOP_CON0), mtka_rd(afe, AFE_ADDA_DL_SRC2_CON0),
	    mtka_rd(afe, AFE_ADDA_UL_DL_CON0), cur0, cur1, mtka_rd(gpio, 0x450u));

	mtka_afe = afe;
	mtka_i2c5 = i2c5;
	mtka_pmic_dac_up();

	mtka_gpio_out(gpio, 153u, false);
	mtka_gpio_out(gpio, 67u, false);
	delay(5000);
	mtka_gpio_out(gpio, 153u, true);
	mtka_gpio_out(gpio, 67u, true);
	delay(15000);
	mtka_i2c_prep(i2c5);
	mtka_amp_present[0] = mtka_init_fs1815(i2c5, mtka_amp_addr[0], false);
	mtka_amp_present[1] = mtka_init_fs1815(i2c5, mtka_amp_addr[1], true);

	if (cur1 != cur0 && (mtka_amp_present[0] || mtka_amp_present[1])) {
		mtka_dma_wr = ((cur1 - (uint32_t)mtka_dma_pa) >> 2) + 256u;
		mtka_running = true;
		thread_t feeder = NULL;
		if (kernel_thread_start(mtka_feeder_thread, NULL, &feeder) == KERN_SUCCESS) {
			thread_deallocate(feeder);
		}
		hakios_audio_set_sink("mt6789-mt6366-fs1815", mtka_audio_sink);
		mtka_enqueue_chime();
		mtka_log("mtkaudio: stereo sink active (fs1815=%d+%d) chime queued\n",
		    mtka_amp_present[0], mtka_amp_present[1]);
	} else {
		mtka_log("mtkaudio: not armed (cur=%#x->%#x fs1815=%d+%d)\n",
		    cur0, cur1, mtka_amp_present[0], mtka_amp_present[1]);
	}

	thread_terminate(current_thread());
}

void
hakios_mtkaudio_quiesce(void)
{
	mtka_stopping = true;
	mtka_running = false;
	if (mtka_dma_ring != NULL) {
		for (uint32_t i = 0; i < MTKA_DMA_FRAMES; i++) {
			mtka_dma_ring[i] = 0u;
		}
	}
	if (mtka_afe != 0) {
		mtka_wr(mtka_afe, AFE_AGENT_ON_CLR, 1u << 4);
		mtka_wr(mtka_afe, AFE_ADDA_DL_SRC2_CON0, 0u);
		mtka_wr(mtka_afe, AFE_ADDA_UL_DL_CON0, 0u);
		mtka_wr(mtka_afe, AFE_DAC_CON0, mtka_rd(mtka_afe, AFE_DAC_CON0) & ~1u);
		__builtin_arm_dsb(0xf);
	}
}

static void
hakios_mtkaudio_init(void)
{
	uint32_t on = 0;
	thread_t th = NULL;

	if (!PE_parse_boot_argn("mtkaudio", &on, sizeof(on)) || on == 0) {
		return;
	}
	if (kernel_thread_start(mtkaudio_thread, NULL, &th) == KERN_SUCCESS) {
		thread_deallocate(th);
	}
}

void
hakios_audio_init(void)
{
	int major = cdevsw_add(-1, &audio_cdevsw);

	if (major < 0 || devfs_make_node(makedev(major, 0), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "hakios-audio") == NULL) {
		printf("hakios-audio: cannot create the device\n");
		return;
	}
	report_call = thread_call_allocate(audio_report, NULL);
	audio_recording_init();
	hakios_virtio_sound_init();
	hakios_speaker_init();
	hakios_haptic_init();
	hakios_torch_init();
	hakios_camera_init();
	hakios_mtkaudio_init();
}
