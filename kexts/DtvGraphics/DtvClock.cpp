/*
 * DtvClock: the ARM cores' clock through the VideoCore firmware, the shell of the core
 * dtv_clock.c (see dtv_clock.h for the tags, the policy and the sources, and kexts/README.md
 * for how a driver is made here).
 *
 * Off by default: without the boot argument dtvclock= (or with dtvclock=0) this start() reads
 * nothing and returns false, logging at most the one line that says an ignored dtvclock_v3d=1
 * or dtvclock_core=1 (below).  dtvclock=1 logs one sample of the clocks, the
 * temperature, the core voltage and the throttle word at the start, then one every 10 s for
 * 120 s (13 lines), and stops.  dtvclock=2 logs one sample, calls the thermal guard on it,
 * raises the ARM clock to the firmware's announced maximum and logs the result (the rate asked,
 * the rate answered, V3D before and after), then logs one sample every 10 s for 600 s (60
 * more), the guard called on each: a sample at or above 80 C drops the ARM clock to its minimum
 * and latches, so no raise happens again in this boot; after the 600 s the guard goes on every
 * 10 s, silent, for the whole boot, and a temperature that cannot be read counts as hot.  The
 * guard runs on the first sample too,
 * before the raise: a die already hot must not be raised and only cooled afterwards.  Any other
 * value of the argument is off, said once.
 *
 * dtvclock=3 runs a load governor over the same core (dtv_clockgov.h, a C11 port of Pectin's
 * drivers/power/cpu_dvfs_governor.hpp, MIT, commit 3c57ff2, with Pectin's defaults): every
 * 100 ms it reads each CPU's idle ticks from the kernel (processor_info with
 * PROCESSOR_CPU_LOAD_INFO, the counters top and Activity Monitor read), takes the busiest
 * CPU's load, and follows it -- above 50 % the top level at once, held 50 samples (5 s)
 * before re-evaluating; otherwise the level that would run the work at 40 % (frequency-scaled,
 * with Pectin's hysteresis).  Only when the level changes does it ask SET_CLOCK_RATE(ARM,
 * level), clamped into [min, max] as dtv_clock_raise clamps, and it checks the answered rate.
 * The thermal guard of dtvclock=2 runs on the same 10 s cadence, with the same lines; when it
 * fires the governor stops for the boot.  One line is logged at each of the first 20 changes,
 * then one summary line every 60 s (the time spent at each level, the changes, the last
 * load), and nothing more.
 *
 * dtvclock_v3d=1 -- only with dtvclock=2 or 3; with any other mode, or none, it is said once
 * and ignored -- also raises the V3D clock to the firmware's announced maximum: in mode 2
 * after the ARM raise, in mode 3 at the governor's start (after the guard, so a die already
 * hot is cooled first and the raise refuses on the latch), each logged as one line
 * "dtvclock: v3d: asked .. MHz, answered .. MHz, reads .. MHz".  The target the raise
 * remembers is what an ARM change re-asks when it moves the V3D (dtv_clock_raise,
 * dtv_clock_set_arm), instead of the previous rate; the guard drops the V3D to its own
 * minimum too when it fires, and its line says so; and on each 10 s guard tick a V3D no
 * longer at the target is logged (the first 4 times only) and asked again.
 *
 * dtvclock_core=1 -- only with dtvclock=2 or 3; with any other mode, or none, it is said once
 * and ignored -- does the same for the CORE clock (id 4): in mode 2 after the ARM raise (and
 * after the V3D raise when both are given), in mode 3 at the governor's start, each logged as
 * one line "dtvclock: core: asked .. MHz, answered .. MHz, reads .. MHz".  The target the
 * raise remembers is re-asked when an ARM change moves the CORE (dtv_clock_raise,
 * dtv_clock_set_arm); the guard drops the CORE to its own minimum too when it fires, and its
 * line says so; and on each 10 s guard tick a CORE no longer at the target is logged (the
 * first 4 times only) and asked again.  Without dtvclock_core=1 no CORE tag is ever called
 * outside the sample.
 *
 * Stopping the driver leaves the clock where it is:
 * the firmware keeps its own over-temperature and under-voltage protection (Pectin
 * platform/bcm2712/vc_mailbox.cpp, MIT).
 *
 * Apple's IOService is the only parent: this class has no Apple parent to declare.  The log
 * strings keep at least one constant in __TEXT: ld -kext -segaddr asserts when __TEXT is empty
 * (ADR 0020).
 */
#include "DtvPlatform.h"
#include "dtv_clock.h"
#include "dtv_clockgov.h"

#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <kern/clock.h>
#include <kern/thread_call.h>
#include <mach/mach_types.h>
#include <mach/processor_info.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>

/* The kernel KPIs the governor's feed reads, declared here as DtvNVMe.cpp declares ml_io_map:
 * each is exported to kexts (N_EXT in the kernel, named in the config exports lists) but
 * declared by no header a kext includes.  processor_info and cpu_to_processor are
 * osfmk/kern/processor.c's own signatures; _processor_info is in config/Unsupported.exports,
 * _cpu_to_processor and _hz in config/Private.exports, _ml_get_cpu_count in
 * config/Private.arm64.exports (this one is also declared by the exported
 * <machine/machine_routines.h>, included above).  hz is the kernel's tick rate: the idle ticks of
 * PROCESSOR_CPU_LOAD_INFO count 1/hz seconds. */
extern "C" kern_return_t processor_info(processor_t processor, processor_flavor_t flavor,
					host_t *host, processor_info_t info,
					mach_msg_type_number_t *count);
extern "C" processor_t cpu_to_processor(int cpu);
extern "C" int hz;

/* dtvclock=3's constants: the most CPUs the feed reads (the Pi 5 has 4), the changes logged
 * one line each, and the consecutive SET failures after which the governor stops. */
enum {
	kGovMaxCpus = 8,
	kGovLogChanges = 20,
	kGovMaxFailures = 20,
};

/* The wall time since boot, in nanoseconds (the exported <kern/clock.h>'s own pair). */
static uint64_t uptimeNs(void)
{
	uint64_t abstime = 0u;
	uint64_t ns = 0u;

	clock_get_uptime(&abstime);
	absolutetime_to_nanoseconds(abstime, &ns);
	return ns;
}

class DtvClock : public IOService
{
	OSDeclareDefaultStructors(DtvClock);

	thread_call_t fTick = nullptr;
	volatile bool fStopping = false;
	struct dtv_clock_state fClock = {};
	uint32_t fMode = 0;	/* 1, 2 or 3, from dtvclock= in start() */
	bool fV3D = false;	/* dtvclock_v3d=1, with dtvclock=2 or 3 */
	uint32_t fV3DLogs = 0;	/* the V3D drift lines logged so far (the first 4) */
	bool fCore = false;	/* dtvclock_core=1, with dtvclock=2 or 3 */
	uint32_t fCoreLogs = 0; /* the CORE drift lines logged so far (the first 4) */
	uint32_t fTicks = 0;	/* the ticks run so far */
	uint32_t fLimit =
	    0; /* the ticks the mode runs: 13 (120 s) or 61 (600 s); 3 runs for the boot */

	/* dtvclock=3: the governor of dtv_clockgov.h, fed by the kernel's per-processor idle
	 * ticks.  All of it is touched on the thread call only. */
	struct dtv_clockgov_table fGovTable = {};
	struct dtv_clockgov_params fGovParams = {};
	struct dtv_clockgov_state fGovState = {};
	uint32_t fGovPrevIdle[kGovMaxCpus] = {}; /* each CPU's idle ticks at the last sample */
	uint32_t fGovNcpu = 0u;
	uint64_t fGovTickNs = 0u;	 /* 1e9 / the kernel's hz; 0 = unknown */
	uint64_t fGovPrevSampleNs = 0u;	 /* the start of the current load window */
	uint64_t fGovNextEvalNs = 0u;	 /* the governor's next evaluation */
	uint64_t fGovNextGuardNs = 0u;	 /* the thermal guard's next run (every 10 s) */
	uint64_t fGovNextSummaryNs = 0u; /* the next summary (every 60 s) */
	uint64_t fGovTisNs[DTV_CLOCKGOV_MAX_LEVELS] = {}; /* the time spent at each level */
	uint64_t fGovPrevTisNs = 0u;
	uint32_t fGovCurHz = 0u;    /* the rate the firmware answered last */
	uint32_t fGovChanges = 0u;  /* the level changes applied */
	uint32_t fGovFailures = 0u; /* consecutive SET_CLOCK_RATE failures */
	uint32_t fGovLastLoad = 0u; /* the last busiest load, permille */
	bool fGovOn = false;	    /* the governor runs; false: the guard only */

	static void tickTrampoline(thread_call_param_t param0, thread_call_param_t param1);
	static int fwProperty(void *ctx, uint32_t tag, void *value, uint32_t bytes);
	void tick();
	void logSample(struct dtv_clock_sample *out);
	void v3dRaise();  /* dtvclock_v3d=1: the V3D raise and its one line */
	void v3dWatch();  /* dtvclock_v3d=1: the watchdog on a guard tick */
	void coreRaise(); /* dtvclock_core=1: the CORE raise and its one line */
	void coreWatch(); /* dtvclock_core=1: the watchdog on a guard tick */
	void govTick();
	void govStart(uint64_t now);
	void govEval(uint64_t now);
	void govSummary();
	bool govReadIdle(uint32_t cpu, uint32_t *idle);

      public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
	void stop(IOService *provider) APPLE_KEXT_OVERRIDE;
	void free(void) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(DtvClock, IOService);

/* --- The ops the core sees ------------------------------------------------------------------ */

int DtvClock::fwProperty(void *ctx, uint32_t tag, void *value, uint32_t bytes)
{
	(void)ctx;
	return dtv_platform_fw_property(tag, value, bytes);
}

/* --- The thread call-------------------------------------------------------------------------- */

void DtvClock::tickTrampoline(thread_call_param_t param0, thread_call_param_t param1)
{
	(void)param1;
	static_cast<DtvClock *>(param0)->tick();
}

/* One sample, formatted by the core and logged whole with IOLog -- the function DtvFan's log
 * wrapper uses, so the line reaches the serial console. */
void DtvClock::logSample(struct dtv_clock_sample *out)
{
	char line[192]; /* the sample line grew with CORE's bounds */

	dtv_clock_sample(&fClock, out);
	dtv_clock_format(out, line, sizeof(line));
	IOLog("%s", line);
}

/* dtvclock_v3d=1: raise the V3D clock to the firmware's announced maximum, one log line. */
void DtvClock::v3dRaise()
{
	struct dtv_clock_raise_one rv;
	int rc = dtv_clock_raise_v3d(&fClock, &rv);

	if (rc == 0) {
		IOLog("dtvclock: v3d: asked %u MHz, answered %u MHz, reads %u MHz\n",
		      rv.asked_hz / 1000000u, rv.answered_hz / 1000000u, rv.readback_hz / 1000000u);
	} else {
		IOLog("dtvclock: v3d: raise refused (errno %d)%s\n", -rc,
		      fClock.latched ? ": the guard has fired" : "");
	}
}

/* dtvclock_v3d=1, on a guard tick: a V3D no longer at the target is asked again (the core's
 * dtv_clock_v3d_keep does the read, the compare and the re-ask); the drift is logged the
 * first 4 times only. */
void DtvClock::v3dWatch()
{
	uint32_t seen = 0u;
	uint32_t reasked = 0u;
	int rc;

	if (!fV3D) {
		return;
	}
	rc = dtv_clock_v3d_keep(&fClock, &seen, &reasked);
	if (rc > 0 && fV3DLogs < 4u) {
		IOLog("dtvclock: v3d: at %u MHz, not the target %u MHz: asked %u MHz again\n",
		      seen / 1000000u, fClock.v3d_target_hz / 1000000u, reasked / 1000000u);
		fV3DLogs++;
	}
}

/* dtvclock_core=1: raise the CORE clock to the firmware's announced maximum, one log line. */
void DtvClock::coreRaise()
{
	struct dtv_clock_raise_one r;
	int rc = dtv_clock_raise_core(&fClock, &r);

	if (rc == 0) {
		IOLog("dtvclock: core: asked %u MHz, answered %u MHz, reads %u MHz\n",
		      r.asked_hz / 1000000u, r.answered_hz / 1000000u, r.readback_hz / 1000000u);
	} else {
		IOLog("dtvclock: core: raise refused (errno %d)%s\n", -rc,
		      fClock.latched ? ": the guard has fired" : "");
	}
}

/* dtvclock_core=1, on a guard tick: a CORE no longer at the target is asked again (the core's
 * dtv_clock_core_keep does the read, the compare and the re-ask); the drift is logged the
 * first 4 times only. */
void DtvClock::coreWatch()
{
	uint32_t seen = 0u;
	uint32_t reasked = 0u;
	int rc;

	if (!fCore) {
		return;
	}
	rc = dtv_clock_core_keep(&fClock, &seen, &reasked);
	if (rc > 0 && fCoreLogs < 4u) {
		IOLog("dtvclock: core: at %u MHz, not the target %u MHz: asked %u MHz again\n",
		      seen / 1000000u, fClock.core_target_hz / 1000000u, reasked / 1000000u);
		fCoreLogs++;
	}
}

void DtvClock::tick()
{
	struct dtv_clock_sample sample;
	uint32_t asked = 0u;
	int rc;

	if (fMode == 3u) {
		govTick();
		return;
	}
	if (fStopping) {
		return;
	}
	if (fMode == 2u && fTicks >= fLimit) {
		/* After the 600 s of lines the guard goes on, silent, every 10 s, for the boot. */
		dtv_clock_sample(&fClock, &sample);
	} else {
		logSample(&sample);
	}
	if (fMode == 2u) {
		/* The guard on every sample, the first included (see the header). */
		/* A temperature that cannot be read counts as hot: the clock is not left raised
		 * blind. */
		uint32_t temp =
		    sample.temp_millic != 0u ? sample.temp_millic : DTV_CLOCK_GUARD_MILLIC;
		uint32_t v3d_asked = 0u;
		uint32_t core_asked = 0u;

		rc = dtv_clock_guard(&fClock, temp, &asked, &v3d_asked, &core_asked);
		if (rc > 0) {
			char extra[48] = "";
			char core_extra[40] = "";

			if (v3d_asked != 0u) {
				snprintf(extra, sizeof(extra), ", V3D -> %u MHz (its minimum)",
					 v3d_asked / 1000000u);
			}
			if (core_asked != 0u) {
				snprintf(core_extra, sizeof(core_extra),
					 ", CORE -> %u MHz (its minimum)", core_asked / 1000000u);
			}
			IOLog("dtvclock: guard: %u.%u C >= 80 C: ARM -> %u MHz (the minimum)%s%s, "
			      "latched: no raise again this boot\n",
			      temp / 1000u, (temp % 1000u) / 100u, asked / 1000000u, extra,
			      core_extra);
		} else if (rc < 0) {
			IOLog("dtvclock: guard: %u.%u C >= 80 C: the minimum could not be written "
			      "(errno %d), latched all the same\n",
			      temp / 1000u, (temp % 1000u) / 100u, -rc);
		}
		if (fTicks == 0u) {
			struct dtv_clock_raise r;
			char extra[48] = "";
			char core_extra[32] = "";

			rc = dtv_clock_raise(&fClock, &r);
			if (rc == 0) {
				if (r.v3d_reasked_hz != 0u) {
					snprintf(extra, sizeof(extra), ", V3D re-asked %u MHz",
						 r.v3d_reasked_hz / 1000000u);
				}
				if (r.core_reasked_hz != 0u) {
					snprintf(core_extra, sizeof(core_extra),
						 ", CORE re-asked %u MHz",
						 r.core_reasked_hz / 1000000u);
				}
				IOLog("dtvclock: raise: ARM asked %u MHz, answered %u MHz; V3D %u "
				      "-> %u "
				      "MHz%s%s\n",
				      r.asked_hz / 1000000u, r.answered_hz / 1000000u,
				      r.v3d_before_hz / 1000000u, r.v3d_after_hz / 1000000u, extra,
				      core_extra);
			} else {
				IOLog("dtvclock: raise refused (errno %d)%s\n", -rc,
				      fClock.latched ? ": the guard has fired" : "");
			}
			if (fV3D) {
				/* dtvclock_v3d=1: the V3D raise after the ARM raise. */
				v3dRaise();
			}
			if (fCore) {
				/* dtvclock_core=1: the CORE raise after the ARM raise, and after
				 * the V3D raise when both are given. */
				coreRaise();
			}
		}
		/* The V3D watchdog on every guard tick. */
		v3dWatch();
		/* The CORE watchdog on every guard tick. */
		coreWatch();
	}
	fTicks++;
	if (fStopping) {
		return;
	}
	if (fTicks == fLimit) {
		IOLog("dtvclock: %u samples logged: done%s\n", fTicks,
		      fMode == 2u ? "; the guard goes on every 10 s, silent" : "");
	}
	if (fTicks < fLimit || fMode == 2u) {
		uint64_t deadline = 0;

		clock_interval_to_deadline(10u, kSecondScale, &deadline);
		thread_call_enter_delayed(fTick, deadline);
	}
}

/* --- dtvclock=3: the governor ----------------------------------------------------------------- */

/* One CPU's idle ticks, from the kernel's own accounting (processor_info with
 * PROCESSOR_CPU_LOAD_INFO -- the counters top and Activity Monitor read). */
bool DtvClock::govReadIdle(uint32_t cpu, uint32_t *idle)
{
	processor_cpu_load_info_data_t info = {};
	mach_msg_type_number_t count = PROCESSOR_CPU_LOAD_INFO_COUNT;
	host_t host = HOST_NULL;
	processor_t proc = cpu_to_processor((int)cpu);

	if (proc == PROCESSOR_NULL) {
		return false;
	}
	if (processor_info(proc, PROCESSOR_CPU_LOAD_INFO, &host, (processor_info_t)&info, &count) !=
	    KERN_SUCCESS) {
		return false;
	}
	if (count < PROCESSOR_CPU_LOAD_INFO_COUNT) {
		return false;
	}
	*idle = info.cpu_ticks[CPU_STATE_IDLE];
	return true;
}

/* The first tick's setup, on the thread call (nothing waits in start()): the level table from
 * the firmware's own bounds, the kernel's hz for the idle ticks, the CPUs, the first idle
 * reading.  One line says what was built, or why the governor stays off (the guard goes on
 * every 10 s either way, as dtvclock=2's does after its 600 s). */
void DtvClock::govStart(uint64_t now)
{
	struct dtv_clock_sample sample;
	const char *why = nullptr;
	unsigned int n;
	uint32_t c;
	int kernelHz = hz;

	dtv_clock_sample(&fClock, &sample);
	fGovParams = dtv_clockgov_default_params();
	dtv_clockgov_build_table(sample.arm_min_hz, sample.arm_max_hz, &fGovTable);
	fGovTickNs = (kernelHz > 0 && kernelHz <= 10000) ? 1000000000ull / (uint64_t)kernelHz : 0u;
	n = ml_get_cpu_count();
	fGovNcpu =
	    (n == 0u) ? 1u : (n > (unsigned int)kGovMaxCpus ? (uint32_t)kGovMaxCpus : (uint32_t)n);
	fGovCurHz = sample.arm_hz;
	fGovState.idx = dtv_clockgov_nearest_index(&fGovTable, sample.arm_hz);
	fGovState.rate_mult = 1u;
	for (c = 0u; c < fGovNcpu; c++) {
		(void)govReadIdle(c, &fGovPrevIdle[c]);
	}
	fGovPrevSampleNs = now;
	fGovPrevTisNs = now;
	fGovNextEvalNs = now + (uint64_t)DTV_CLOCKGOV_SAMPLE_MS * 1000000ull;
	fGovNextSummaryNs = now + 60ull * 1000000000ull;

	if (fGovTable.count < 2u) {
		why = "the firmware reported no ARM clock range";
	} else if (fGovTickNs == 0u) {
		why = "the kernel's hz is unavailable";
	}
	fGovOn = (why == nullptr);
	if (fGovOn) {
		IOLog(
		    "dtvclock: gov: on: %u levels %u..%u MHz, sample %u ms, up %u%%, target %u%%, "
		    "hold %u samples\n",
		    fGovTable.count, fGovTable.hz[0] / 1000000u,
		    fGovTable.hz[fGovTable.count - 1u] / 1000000u, DTV_CLOCKGOV_SAMPLE_MS,
		    fGovParams.up_permille / 10u, fGovParams.target_permille / 10u,
		    fGovParams.down_factor);
	} else {
		IOLog("dtvclock: gov: off: %s; the guard goes on every 10 s\n", why);
	}
}

/* One governor evaluation: the busiest CPU's load over the window since the last evaluation,
 * the governor's pick, and -- only when the level changes -- one SET_CLOCK_RATE(ARM, level)
 * through the core (clamped into [min, max] as dtv_clock_raise clamps), the answered rate
 * checked and recorded, never the request.  A CPU whose counters cannot be read counts as
 * fully busy: a failed reading must never lower the clock. */
void DtvClock::govEval(uint64_t now)
{
	uint64_t elapsed = now - fGovPrevSampleNs;
	uint32_t busiest = 0u;
	uint32_t next;
	uint32_t c;

	fGovPrevSampleNs = now;
	for (c = 0u; c < fGovNcpu; c++) {
		uint32_t idle = 0u;
		uint32_t l;

		if (!govReadIdle(c, &idle)) {
			busiest = 1000u;
			continue;
		}
		l = dtv_clockgov_load_permille(fGovPrevIdle[c], idle, fGovTickNs, elapsed);
		fGovPrevIdle[c] = idle;
		if (l > busiest) {
			busiest = l;
		}
	}
	fGovLastLoad = busiest;
	next = dtv_clockgov_evaluate(&fGovTable, &fGovParams, &fGovState, busiest, 0u);
	if (next == fGovState.idx) {
		return;
	}
	{
		uint32_t want = fGovTable.hz[next];
		uint32_t asked = 0u;
		uint32_t answered = 0u;
		int rc = dtv_clock_set_arm(&fClock, want, &asked, &answered);

		if (rc == 0 && answered != 0u) {
			/* The state follows what the firmware answered, never the request. */
			uint32_t prev = fGovCurHz;

			fGovCurHz = answered;
			fGovState.idx = dtv_clockgov_nearest_index(&fGovTable, answered);
			if (answered != prev) {
				fGovChanges++;
				if (fGovChanges <= (uint32_t)kGovLogChanges) {
					IOLog("dtvclock: gov: ARM %u -> %u MHz (asked %u, load "
					      "%u.%u%%)%s\n",
					      prev / 1000000u, answered / 1000000u,
					      asked / 1000000u, busiest / 10u, busiest % 10u,
					      dtv_clockgov_ack_accepted(asked, answered)
						  ? ""
						  : " not honoured");
				}
			}
		}
		if (rc != 0 || !dtv_clockgov_ack_accepted(asked, answered)) {
			fGovFailures++;
			if (fGovFailures <= 4u) {
				IOLog("dtvclock: gov: ARM %u MHz not applied (errno %d, answered "
				      "%u MHz)\n",
				      want / 1000000u, -rc, answered / 1000000u);
			}
			if (fGovFailures >= (uint32_t)kGovMaxFailures) {
				fGovOn = false;
				IOLog("dtvclock: gov: SET_CLOCK_RATE kept failing: the governor "
				      "stops for this boot\n");
			}
		} else {
			fGovFailures = 0u;
		}
	}
}

/* The once-a-minute summary: the time spent at each level, the changes, the last load. */
void DtvClock::govSummary()
{
	char tis[DTV_CLOCKGOV_MAX_LEVELS * 16u];

	dtv_clockgov_format_tis(&fGovTable, fGovTisNs, tis, (uint32_t)sizeof(tis));
	IOLog("dtvclock: gov: %u MHz, changes %u, load %u.%u%%, tis[s] %s\n", fGovCurHz / 1000000u,
	      fGovChanges, fGovLastLoad / 10u, fGovLastLoad % 10u, tis);
}

/* One wake of dtvclock=3.  Three schedules share the thread call: the governor's evaluation
 * (every 100 ms, stretched to rate_mult samples -- 5 s -- after a boost), the thermal guard
 * (every 10 s, exactly as dtvclock=2 runs it, the same lines: a sample, the guard on its
 * temperature, an unreadable temperature counting as hot; when it fires the minimum is
 * written, the state latches and the governor stops for the boot), and the summary (every
 * 60 s, while the governor runs).  The next wake is the nearest of the three, so the guard
 * keeps its own cadence whatever the governor's hold does. */
void DtvClock::govTick()
{
	uint64_t now;
	uint64_t next;
	uint64_t delay;
	uint64_t deadline = 0u;

	if (fStopping) {
		return;
	}
	now = uptimeNs();
	if (fTicks == 0u) {
		govStart(now);
	}
	/* The time since the last wake belongs to the level the governor holds now. */
	if (fGovOn) {
		uint32_t i = fGovState.idx < fGovTable.count ? fGovState.idx : 0u;

		fGovTisNs[i] += now - fGovPrevTisNs;
		fGovPrevTisNs = now;
	}

	/* The thermal guard, every 10 s, as dtvclock=2 runs it (the first tick included: a die
	 * already hot is cooled before the governor ever raises it). */
	if (now >= fGovNextGuardNs) {
		struct dtv_clock_sample sample;
		uint32_t asked = 0u;
		uint32_t v3d_asked = 0u;
		uint32_t core_asked = 0u;
		uint32_t temp;
		int rc;

		fGovNextGuardNs = now + 10ull * 1000000000ull;
		dtv_clock_sample(&fClock, &sample);
		/* A temperature that cannot be read counts as hot: the clock is not left
		 * raised blind. */
		temp = sample.temp_millic != 0u ? sample.temp_millic : DTV_CLOCK_GUARD_MILLIC;
		rc = dtv_clock_guard(&fClock, temp, &asked, &v3d_asked, &core_asked);
		if (rc > 0) {
			char extra[48] = "";
			char core_extra[40] = "";

			if (v3d_asked != 0u) {
				snprintf(extra, sizeof(extra), ", V3D -> %u MHz (its minimum)",
					 v3d_asked / 1000000u);
			}
			if (core_asked != 0u) {
				snprintf(core_extra, sizeof(core_extra),
					 ", CORE -> %u MHz (its minimum)", core_asked / 1000000u);
			}
			IOLog("dtvclock: guard: %u.%u C >= 80 C: ARM -> %u MHz (the minimum)%s%s, "
			      "latched: no raise again this boot\n",
			      temp / 1000u, (temp % 1000u) / 100u, asked / 1000000u, extra,
			      core_extra);
		} else if (rc < 0) {
			IOLog("dtvclock: guard: %u.%u C >= 80 C: the minimum could not be written "
			      "(errno %d), latched all the same\n",
			      temp / 1000u, (temp % 1000u) / 100u, -rc);
		}
		if (fClock.latched && fGovOn) {
			fGovOn = false;
			IOLog("dtvclock: gov: the guard has fired: the governor stops for this "
			      "boot\n");
		}
		/* The V3D watchdog on the guard tick. */
		v3dWatch();
		/* The CORE watchdog on the guard tick. */
		coreWatch();
	}

	/* dtvclock_v3d=1: the V3D raise at the governor's start, after the guard above, so a
	 * die already hot is cooled first and the raise refuses on the latch, as in mode 2. */
	if (fTicks == 0u && fV3D) {
		v3dRaise();
	}
	/* dtvclock_core=1: the CORE raise at the governor's start too, after the V3D raise
	 * when both are given. */
	if (fTicks == 0u && fCore) {
		coreRaise();
	}

	/* The governor, every 100 ms (stretched after a boost: rate_mult is what the last
	 * evaluation left). */
	if (fGovOn && now >= fGovNextEvalNs) {
		uint32_t mult;

		govEval(now);
		mult = fGovState.rate_mult != 0u ? fGovState.rate_mult : 1u;
		fGovNextEvalNs = now + (uint64_t)DTV_CLOCKGOV_SAMPLE_MS * mult * 1000000ull;
	}

	/* The summary, every 60 s, while the governor runs. */
	if (fGovOn && now >= fGovNextSummaryNs) {
		fGovNextSummaryNs = now + 60ull * 1000000000ull;
		govSummary();
	}

	fTicks++;
	if (fStopping) {
		return;
	}
	next = fGovNextGuardNs;
	if (fGovOn && fGovNextEvalNs < next) {
		next = fGovNextEvalNs;
	}
	if (fGovOn && fGovNextSummaryNs < next) {
		next = fGovNextSummaryNs;
	}
	delay = (next > now) ? next - now : 0u;
	if (delay == 0u) {
		delay = 1000000ull; /* never re-arm for now itself: that would busy-loop */
	}
	/* All three schedules are multiples of 100 ms, so milliseconds lose nothing. */
	clock_interval_to_deadline((uint32_t)((delay + 999999ull) / 1000000ull), kMillisecondScale,
				   &deadline);
	thread_call_enter_delayed(fTick, deadline);
}

/* --- start, stop ----------------------------------------------------------------------------- */

bool DtvClock::start(IOService *provider)
{
	static const struct dtv_clock_ops kOps = {fwProperty};
	int mode = 0;
	int v3d = 0;
	int core = 0;
	bool on = false;

	(void)PE_parse_boot_argn("dtvclock_v3d", &v3d, sizeof(v3d));
	(void)PE_parse_boot_argn("dtvclock_core", &core, sizeof(core));
	on = PE_parse_boot_argn("dtvclock", &mode, sizeof(mode)) && mode != 0;
	if (v3d == 1 && (!on || (mode != 2 && mode != 3))) {
		/* dtvclock_v3d takes effect only with dtvclock=2 or 3. */
		IOLog("dtvclock: dtvclock_v3d=1 needs dtvclock=2 or 3: ignored\n");
		v3d = 0;
	}
	if (core == 1 && (!on || (mode != 2 && mode != 3))) {
		/* dtvclock_core takes effect only with dtvclock=2 or 3. */
		IOLog("dtvclock: dtvclock_core=1 needs dtvclock=2 or 3: ignored\n");
		core = 0;
	}
	/* OFF BY DEFAULT: without dtvclock= (or with 0) nothing is read and start() fails, as
	 * a driver that has no device here would. */
	if (!on) {
		return false;
	}
	if (mode != 1 && mode != 2 && mode != 3) {
		IOLog("dtvclock: dtvclock=%d is no mode: off\n", mode);
		return false;
	}
	if (!IOService::start(provider)) {
		return false;
	}
	fMode = (uint32_t)mode;
	fV3D = (v3d == 1);
	fCore = (core == 1);
	fLimit = fMode == 1u ? 13u : (fMode == 2u ? 61u : 0u); /* 3 runs for the boot */
	fClock.ops = &kOps;
	fClock.ctx = this;
	fTick = thread_call_allocate(tickTrampoline, this);
	if (fTick == nullptr) {
		IOLog("dtvclock: no thread call: off\n");
		return false;
	}
	thread_call_enter(fTick);
	return true;
}

void DtvClock::stop(IOService *provider)
{
	fStopping = true;
	if (fTick != nullptr) {
		(void)thread_call_cancel_wait(fTick);
	}
	IOService::stop(provider);
}

void DtvClock::free(void)
{
	if (fTick != nullptr) {
		(void)thread_call_free(fTick);
		fTick = nullptr;
	}
	IOService::free();
}
