/* Copyright (c) 2013-2018 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include <mgba/internal/gba/timer.h>

#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#ifdef GS_PERF_LOG
#include <stdio.h>
#endif

#define GBA_REG_TMCNT_LO(X) (GBA_REG_TM0CNT_LO + ((X) << 2))

#ifdef __3DS__
/* Timer 0 feeding the sound FIFOs (no IRQ, no count-up timer behind it, no
 * prescaler) overflows every few hundred cycles, an event each time (GS2:
 * every 266 cycles, ~1050 a frame), and every event stops the CPU loop and
 * the natives. Of those overflows only the ones that start a FIFO DMA have
 * to stop it; the others only pop the FIFOs and write their sample slots. So
 * the event is scheduled at the next overflow that starts a DMA (found by
 * stepping the FIFOs ahead), and the ones before it are done by mTimingTick
 * (gsTimerLazyTick) in the batch of events where they come due, in their
 * place among the batch's events and with the times the event would have
 * had there (mGBA gives a late event the batch's time, plus the cycles an
 * IRQ taken earlier in the batch added), or, when the CPU itself reads or
 * writes the sound, DMA or timer registers before that, there
 * (gsTimerLazySync). The samples, DMAs and timer register are the same as
 * with an event per overflow.
 */
bool gsTmLazyEnabled = true;
unsigned gsTmLazyDone = 0;
bool gsTmLazy = false; // (core/timing.c checks it)
static struct GBA* gsTmGba;
static int32_t gsTmNext; // the first overflow not done yet
static int32_t gsTmLastEvent; // timer 0's lastEvent and counter after the last one done
static uint16_t gsTmLastCount;
#define GS_TM_AHEAD 64

static void _gsTmFifos(struct GBA* gba, uint32_t cyclesLate) {
	if (gba->audio.enable) {
		if ((gba->audio.chALeft || gba->audio.chARight) && gba->audio.chATimer == 0) {
			GBAAudioSampleFIFO(&gba->audio, 0, cyclesLate);
		}
		if ((gba->audio.chBLeft || gba->audio.chBRight) && gba->audio.chBTimer == 0) {
			GBAAudioSampleFIFO(&gba->audio, 1, cyclesLate);
		}
	}
}

// Overflows from now (1 = the next) until one starts this FIFO's DMA, as
// GBAAudioSampleFIFO checks and pops it.
static int _gsTmFifoAhead(struct GBA* gba, const struct GBAAudioFIFO* ch, int max) {
	int size = ch->fifoWrite >= ch->fifoRead ? ch->fifoWrite - ch->fifoRead : GBA_AUDIO_FIFO_SIZE - ch->fifoRead + ch->fifoWrite;
	int rem = ch->internalRemaining;
	bool dma = ch->dmaSource > 0 && GBADMARegisterGetTiming(gba->memory.dma[ch->dmaSource].reg) == GBA_DMA_TIMING_CUSTOM;
	int k;
	for (k = 1; k < max; ++k) {
		if (dma && GBA_AUDIO_FIFO_SIZE - size > 4) {
			return k;
		}
		if (!rem && size) {
			--size;
			rem = 4;
		}
		if (rem) {
			--rem;
		}
	}
	return max;
}

#ifdef GS_PERF_LOG
// Overflows done here that would have started a DMA (they must be events).
unsigned gsTmMispredict = 0;
static bool _gsTmStartsDma(struct GBA* gba) {
	const struct GBAAudio* au = &gba->audio;
	return au->enable && ((((au->chALeft || au->chARight) && au->chATimer == 0) && _gsTmFifoAhead(gba, &au->chA, 2) == 1) ||
	                      (((au->chBLeft || au->chBRight) && au->chBTimer == 0) && _gsTmFifoAhead(gba, &au->chB, 2) == 1));
}
#endif

// The overflows before `limit` not done yet, in order, each as its event
// would have been run at `base` (the batch's time): cyclesLate base - t, and
// timer 0's lastEvent and counter as GBATimerUpdateRegister leaves them.
static void _gsTmCatchUp(struct GBA* gba, int32_t limit, int32_t base) {
	int32_t now = mTimingCurrentTime(&gba->timing);
	uint16_t reload = gba->timers[0].reload;
	int32_t period = 0x10000 - reload;
	while ((int32_t) (gsTmNext - limit) < 0) {
#ifdef GS_PERF_LOG
		if (_gsTmStartsDma(gba)) {
			++gsTmMispredict;
		}
#endif
		uint32_t late = base - gsTmNext;
		_gsTmFifos(gba, late);
		gsTmLastEvent = now - late;
		gsTmLastCount = reload + (gsTmLastEvent - gsTmNext);
		gsTmNext += period;
		++gsTmLazyDone;
	}
}

// Right after timer 0's overflow was done (its event rescheduled at the next
// one): the event goes to the next overflow that must stop the CPU loop.
static void _gsTmPlan(struct GBA* gba) {
	struct GBATimer* timer = &gba->timers[0];
	const struct GBATimer* next = &gba->timers[1];
	if (!gsTmLazyEnabled || !GBATimerFlagsIsEnable(timer->flags) || GBATimerFlagsIsDoIrq(timer->flags) ||
	    GBATimerFlagsGetPrescaleBits(timer->flags) || (GBATimerFlagsIsCountUp(next->flags) && GBATimerFlagsIsEnable(next->flags)) ||
	    !mTimingIsScheduled(&gba->timing, &timer->event)) {
		return;
	}
	struct GBAAudio* audio = &gba->audio;
	if (!audio->enable) {
		return;
	}
	int n = GS_TM_AHEAD;
	bool any = false;
	if ((audio->chALeft || audio->chARight) && audio->chATimer == 0) {
		n = _gsTmFifoAhead(gba, &audio->chA, n);
		any = true;
	}
	if ((audio->chBLeft || audio->chBRight) && audio->chBTimer == 0) {
		n = _gsTmFifoAhead(gba, &audio->chB, n);
		any = true;
	}
	if (!any || n < 2) {
		return;
	}
	int32_t period = 0x10000 - timer->reload;
	gsTmGba = gba;
	gsTmNext = timer->event.when; // the next overflow, as GBATimerUpdateRegister put it
	gsTmLastEvent = timer->lastEvent;
	gsTmLastCount = gba->memory.io[GBA_REG_TM0CNT_LO >> 1];
	gsTmLazy = true;
	mTimingDeschedule(&gba->timing, &timer->event);
	mTimingScheduleAbsolute(&gba->timing, &timer->event, gsTmNext + (n - 1) * period);
}

// mTimingTick, before running an event (`when`, `priority`) of a batch run at
// `base`: the overflows queued ahead of it (same cycle: timer 0 first unless
// the event's priority goes before). After the batch (no event): the ones up
// to `base`.
void gsTimerLazyTick(int32_t when, unsigned priority, int32_t base, bool event) {
	struct GBA* gba = gsTmGba;
	int32_t limit = event ? when + (priority > gba->timers[0].event.priority) : base + 1;
	_gsTmCatchUp(gba, limit, base);
}

// Before the CPU reads or writes the sound, DMA or timer registers, a save or
// a mix of the sample slots: the overflows due are done (an instruction's
// accesses see the time of its start, where the events up to that cycle
// were run; inside an event mTimingTick has done them already) and, but for
// a mix, timer 0 is back to an event at its next overflow, as without the
// skipping.
extern const struct mTimingEvent* gsTickEvent;
static void _gsTmDue(struct GBA* gba) {
	if (!gsTickEvent) {
		int32_t now = mTimingCurrentTime(&gba->timing);
		_gsTmCatchUp(gba, now + 1, now);
	}
}

void gsTimerLazySync(struct GBA* gba) {
	if (!gsTmLazy) {
		return;
	}
	_gsTmDue(gba);
	gsTmLazy = false;
	struct GBATimer* timer = &gba->timers[0];
	timer->lastEvent = gsTmLastEvent;
	gba->memory.io[GBA_REG_TM0CNT_LO >> 1] = gsTmLastCount;
	mTimingDeschedule(&gba->timing, &timer->event);
	mTimingScheduleAbsolute(&gba->timing, &timer->event, gsTmNext);
}

void gsTimerLazyBeforeMix(struct GBA* gba) {
	if (gsTmLazy) {
		_gsTmDue(gba);
	}
}
#endif

static void GBATimerUpdate(struct GBA* gba, int timerId, uint32_t cyclesLate) {
	struct GBATimer* timer = &gba->timers[timerId];
#ifdef __3DS__
	if (!timerId && gsTmLazy) {
		// (mTimingTick did the overflows before this one.)
		gsTmLazy = false;
		timer->lastEvent = gsTmLastEvent;
		gba->memory.io[GBA_REG_TM0CNT_LO >> 1] = gsTmLastCount;
	}
#endif
	if (GBATimerFlagsIsCountUp(timer->flags)) {
		gba->memory.io[GBA_REG_TMCNT_LO(timerId) >> 1] = timer->reload;
	} else {
		GBATimerUpdateRegister(gba, timerId, cyclesLate);
	}

	if (GBATimerFlagsIsDoIrq(timer->flags)) {
		GBARaiseIRQ(gba, GBA_IRQ_TIMER0 + timerId, cyclesLate);
	}

	if (gba->audio.enable && timerId < 2) {
		if ((gba->audio.chALeft || gba->audio.chARight) && gba->audio.chATimer == timerId) {
			GBAAudioSampleFIFO(&gba->audio, 0, cyclesLate);
		}

		if ((gba->audio.chBLeft || gba->audio.chBRight) && gba->audio.chBTimer == timerId) {
			GBAAudioSampleFIFO(&gba->audio, 1, cyclesLate);
		}
	}

	if (timerId < 3) {
		struct GBATimer* nextTimer = &gba->timers[timerId + 1];
		if (GBATimerFlagsIsCountUp(nextTimer->flags) && GBATimerFlagsIsEnable(nextTimer->flags)) {
			++gba->memory.io[GBA_REG_TMCNT_LO(timerId + 1) >> 1];
			if (!gba->memory.io[GBA_REG_TMCNT_LO(timerId + 1) >> 1] && GBATimerFlagsIsEnable(nextTimer->flags)) {
				GBATimerUpdate(gba, timerId + 1, cyclesLate);
			}
		}
	}
}

static void GBATimerUpdate0(struct mTiming* timing, void* context, uint32_t cyclesLate) {
	UNUSED(timing);
	GBATimerUpdate(context, 0, cyclesLate);
#ifdef __3DS__
	_gsTmPlan(context);
#endif
}

static void GBATimerUpdate1(struct mTiming* timing, void* context, uint32_t cyclesLate) {
	UNUSED(timing);
	GBATimerUpdate(context, 1, cyclesLate);
}

static void GBATimerUpdate2(struct mTiming* timing, void* context, uint32_t cyclesLate) {
	UNUSED(timing);
	GBATimerUpdate(context, 2, cyclesLate);
}

static void GBATimerUpdate3(struct mTiming* timing, void* context, uint32_t cyclesLate) {
	UNUSED(timing);
	GBATimerUpdate(context, 3, cyclesLate);
}

void GBATimerInit(struct GBA* gba) {
#ifdef __3DS__
	gsTmLazy = false;
#endif
	memset(gba->timers, 0, sizeof(gba->timers));
	gba->timers[0].event.name = "GBA Timer 0";
	gba->timers[0].event.callback = GBATimerUpdate0;
	gba->timers[0].event.context = gba;
	gba->timers[0].event.priority = 0x20;
	gba->timers[1].event.name = "GBA Timer 1";
	gba->timers[1].event.callback = GBATimerUpdate1;
	gba->timers[1].event.context = gba;
	gba->timers[1].event.priority = 0x21;
	gba->timers[2].event.name = "GBA Timer 2";
	gba->timers[2].event.callback = GBATimerUpdate2;
	gba->timers[2].event.context = gba;
	gba->timers[2].event.priority = 0x22;
	gba->timers[3].event.name = "GBA Timer 3";
	gba->timers[3].event.callback = GBATimerUpdate3;
	gba->timers[3].event.context = gba;
	gba->timers[3].event.priority = 0x23;
}

void GBATimerUpdateRegister(struct GBA* gba, int timer, int32_t cyclesLate) {
	struct GBATimer* currentTimer = &gba->timers[timer];
	if (!GBATimerFlagsIsEnable(currentTimer->flags) || GBATimerFlagsIsCountUp(currentTimer->flags)) {
		return;
	}

	// Align timer
	int prescaleBits = GBATimerFlagsGetPrescaleBits(currentTimer->flags);
	int32_t currentTime = mTimingCurrentTime(&gba->timing) - cyclesLate;
	int32_t tickMask = (1 << prescaleBits) - 1;
	currentTime &= ~tickMask;

	// Update register
	int32_t tickIncrement = currentTime - currentTimer->lastEvent;
	currentTimer->lastEvent = currentTime;
	tickIncrement >>= prescaleBits;
	tickIncrement += gba->memory.io[GBA_REG_TMCNT_LO(timer) >> 1];
	while (tickIncrement >= 0x10000) {
		tickIncrement -= 0x10000 - currentTimer->reload;
	}
	gba->memory.io[GBA_REG_TMCNT_LO(timer) >> 1] = tickIncrement;

	// Schedule next update
	tickIncrement = (0x10000 - tickIncrement) << prescaleBits;
	currentTime += tickIncrement;
	currentTime &= ~tickMask;
	mTimingDeschedule(&gba->timing, &currentTimer->event);
	mTimingScheduleAbsolute(&gba->timing, &currentTimer->event, currentTime);
}

void GBATimerWriteTMCNT_LO(struct GBA* gba, int timer, uint16_t reload) {
	gba->timers[timer].reload = reload;
}

void GBATimerWriteTMCNT_HI(struct GBA* gba, int timer, uint16_t control) {
	struct GBATimer* currentTimer = &gba->timers[timer];
	GBATimerUpdateRegister(gba, timer, 0);

	const unsigned prescaleTable[4] = { 0, 6, 8, 10 };
	unsigned prescaleBits = prescaleTable[control & 0x0003];

	GBATimerFlags oldFlags = currentTimer->flags;
	currentTimer->flags = GBATimerFlagsSetPrescaleBits(currentTimer->flags, prescaleBits);
	currentTimer->flags = GBATimerFlagsTestFillCountUp(currentTimer->flags, timer > 0 && (control & 0x0004));
	currentTimer->flags = GBATimerFlagsTestFillDoIrq(currentTimer->flags, control & 0x0040);
	currentTimer->flags = GBATimerFlagsTestFillEnable(currentTimer->flags, control & 0x0080);

	bool reschedule = false;
	if (GBATimerFlagsIsEnable(oldFlags) != GBATimerFlagsIsEnable(currentTimer->flags)) {
		reschedule = true;
		if (GBATimerFlagsIsEnable(currentTimer->flags)) {
			gba->memory.io[GBA_REG_TMCNT_LO(timer) >> 1] = currentTimer->reload;
		}
	} else if (GBATimerFlagsIsCountUp(oldFlags) != GBATimerFlagsIsCountUp(currentTimer->flags)) {
		reschedule = true;
	} else if (GBATimerFlagsGetPrescaleBits(currentTimer->flags) != GBATimerFlagsGetPrescaleBits(oldFlags)) {
		reschedule = true;
	}

	if (reschedule) {
		mTimingDeschedule(&gba->timing, &currentTimer->event);
		if (GBATimerFlagsIsEnable(currentTimer->flags) && !GBATimerFlagsIsCountUp(currentTimer->flags)) {
			int32_t tickMask = (1 << prescaleBits) - 1;
			currentTimer->lastEvent = mTimingCurrentTime(&gba->timing) & ~tickMask;
			GBATimerUpdateRegister(gba, timer, 0);
		}
	}
}
