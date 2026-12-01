/* Copyright (c) 2013-2016 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include <mgba/internal/gba/audio.h>

#include <mgba/internal/arm/macros.h>
#include <mgba/core/sync.h>
#include <mgba/internal/gba/dma.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/serialize.h>
#include <mgba/internal/gba/video.h>
#include <mgba-util/crc32.h>

#define MP2K_LOCK_MAX 8

#if defined(__3DS__) && defined(GS_DIAGNOSTICS)
#include <3ds.h>
float gsAudioAccumMs = 0;
#define GS_AUDIO_TIME_START() u64 _gsAt0 = svcGetSystemTick()
#define GS_AUDIO_TIME_END() gsAudioAccumMs += (float) ((svcGetSystemTick() - _gsAt0) / CPU_TICKS_PER_MSEC)
#else
#define GS_AUDIO_TIME_START()
#define GS_AUDIO_TIME_END()
#endif

#if defined(__3DS__) && defined(GS_HOST_TIME)
// Host time inside _sample, split in 5 parts (mix, buffer write, determinism
// CRC, frontend post, sync + reschedule), for about one in 4 events that
// core/timing.c isn't timing itself; gui-runner.c reads and resets it.
#include <3ds/svc.h>
extern bool gsHtEvTimedNow;
uint64_t gsHtAudTicks[5];
uint32_t gsHtAudTimed;
static uint32_t gsHtAudSeq;
static bool gsHtAudOn;
static uint64_t gsHtAudLast;
#define GS_HT_AUD_BEGIN() do { \
	gsHtAudSeq = gsHtAudSeq * 1664525u + 1013904223u; \
	gsHtAudOn = !gsHtEvTimedNow && !(gsHtAudSeq >> 30); \
	if (gsHtAudOn) { gsHtAudLast = svcGetSystemTick(); ++gsHtAudTimed; } \
} while (0)
#define GS_HT_AUD_MARK(K) do { \
	if (gsHtAudOn) { uint64_t _t = svcGetSystemTick(); gsHtAudTicks[K] += _t - gsHtAudLast; gsHtAudLast = _t; } \
} while (0)
#else
#define GS_HT_AUD_BEGIN()
#define GS_HT_AUD_MARK(K)
#endif

mLOG_DEFINE_CATEGORY(GBA_AUDIO, "GBA Audio", "gba.audio");

const unsigned GBA_AUDIO_SAMPLES = 2048;
const int GBA_AUDIO_VOLUME_MAX = 0x100;

// The sample event runs every GBA_AUDIO_BATCH blocks of 1024 cycles instead
// of every block (Golden Sun at 32768Hz: 2 samples a block, 274 events a
// frame -> 34). The samples don't change: GBAAudioSample already produces
// them lazily, each from the PSG run up to its own time, and everything that
// advances the PSG calls it first. FIFO pops place their value by time
// within the interval, so a longer interval only shifts the index.
// Savestates keep the one-block layout (GBAAudioSerialize).
static const int SAMPLE_BLOCK = GBA_ARM7TDMI_FREQUENCY / 0x4000;
static const int SAMPLE_INTERVAL = GBA_ARM7TDMI_FREQUENCY / 0x4000 * GBA_AUDIO_BATCH;

static int _blockSamples(const struct GBAAudio* audio) {
	return 2 << GBARegisterSOUNDBIASGetResolution(audio->soundbias);
}

#if defined(__3DS__) && (defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG))
// The determinism log's audio CRC (video.c) must cover the same samples as
// when the event ran every block: whole blocks up to the log line. Samples
// of the current interval up to here are in it already.
static unsigned gsDetAudioCrcIndex;

static void _detAudioCrc(struct GBAAudio* audio, unsigned end) {
	extern uint32_t gsDetAudioCrc;
	if (end > gsDetAudioCrcIndex) {
		gsDetAudioCrc = crc32(gsDetAudioCrc, (const uint8_t*) &audio->currentSamples[gsDetAudioCrcIndex],
		                      (end - gsDetAudioCrcIndex) * sizeof(audio->currentSamples[0]));
		gsDetAudioCrcIndex = end;
	}
}

// Blocks of this interval whose per-block event (one block apart, back from
// the batched one) is already past.
static int32_t _detBlocks(struct GBAAudio* audio) {
	int32_t until = mTimingUntil(&audio->p->timing, &audio->sampleEvent);
	int32_t blocks = GBA_AUDIO_BATCH - (until + SAMPLE_BLOCK - 1) / SAMPLE_BLOCK;
	if (blocks < 0) {
		return 0;
	}
	return blocks < GBA_AUDIO_BATCH ? blocks : GBA_AUDIO_BATCH - 1;
}

// Check start (CRC reset): the next CRC covers the current block whole.
void gsAudioDetStart(struct GBAAudio* audio) {
	gsDetAudioCrcIndex = _detBlocks(audio) * _blockSamples(audio);
}

// Before a log line: the blocks that ended by now.
void gsAudioDetCatchUp(struct GBAAudio* audio) {
	int32_t blocks = _detBlocks(audio);
	if (blocks) {
		GBAAudioSample(audio, audio->sampleEvent.when - (GBA_AUDIO_BATCH - blocks) * SAMPLE_BLOCK);
		_detAudioCrc(audio, blocks * _blockSamples(audio));
	}
}
#endif

static int _applyBias(struct GBAAudio* audio, int sample);
static void _sample(struct mTiming* timing, void* user, uint32_t cyclesLate);

void GBAAudioInit(struct GBAAudio* audio, size_t samples) {
	audio->sampleEvent.context = audio;
	audio->sampleEvent.name = "GBA Audio Sample";
	audio->sampleEvent.callback = _sample;
	audio->sampleEvent.priority = 0x18;
	audio->psg.p = NULL;
	uint8_t* nr52 = (uint8_t*) &audio->p->memory.io[GBA_REG(SOUNDCNT_X)];
#ifdef __BIG_ENDIAN__
	++nr52;
#endif
	GBAudioInit(&audio->psg, samples, nr52, GB_AUDIO_GBA);
	audio->psg.timing = &audio->p->timing;
	audio->psg.frameEvent.context = audio;
	audio->samples = samples;

	audio->forceDisableChA = false;
	audio->forceDisableChB = false;
	audio->masterVolume = GBA_AUDIO_VOLUME_MAX;
	audio->sampleInterval = GBA_ARM7TDMI_FREQUENCY / 0x8000;
}

void GBAAudioReset(struct GBAAudio* audio) {
	GBAudioReset(&audio->psg);
	mTimingDeschedule(&audio->p->timing, &audio->psg.frameEvent);
	mTimingSchedule(&audio->p->timing, &audio->psg.frameEvent, 0);
	mTimingDeschedule(&audio->p->timing, &audio->sampleEvent);
	mTimingSchedule(&audio->p->timing, &audio->sampleEvent, 0);
	audio->chA.dmaSource = 1;
	audio->chB.dmaSource = 2;
	audio->chA.fifoWrite = 0;
	audio->chA.fifoRead = 0;
	audio->chA.internalSample = 0;
	audio->chA.internalRemaining = 0;
	memset(audio->chA.fifo, 0, sizeof(audio->chA.fifo));
	audio->chB.fifoWrite = 0;
	audio->chB.fifoRead = 0;
	audio->chB.internalSample = 0;
	audio->chB.internalRemaining = 0;
	memset(audio->chB.fifo, 0, sizeof(audio->chB.fifo));
	memset(audio->chA.samples, 0, sizeof(audio->chA.samples));
	memset(audio->chB.samples, 0, sizeof(audio->chB.samples));
	audio->soundbias = 0x200;
	audio->volume = 0;
	audio->volumeChA = false;
	audio->volumeChB = false;
	audio->lastSample = 0;
	audio->sampleIndex = 0;
	audio->chARight = false;
	audio->chALeft = false;
	audio->chATimer = false;
	audio->chBRight = false;
	audio->chBLeft = false;
	audio->chBTimer = false;
	audio->enable = false;
	if (audio->sampleInterval != GBA_ARM7TDMI_FREQUENCY / 0x8000) {
		audio->sampleInterval = GBA_ARM7TDMI_FREQUENCY / 0x8000;
		if (audio->p->stream && audio->p->stream->audioRateChanged) {
			audio->p->stream->audioRateChanged(audio->p->stream, GBA_ARM7TDMI_FREQUENCY / audio->sampleInterval);
		}
	}
	audio->psg.sampleInterval = audio->sampleInterval;
}

void GBAAudioDeinit(struct GBAAudio* audio) {
	GBAudioDeinit(&audio->psg);
}

void GBAAudioResizeBuffer(struct GBAAudio* audio, size_t samples) {
	mCoreSyncLockAudio(audio->p->sync);
	audio->samples = samples;
	audio->psg.samples = samples;
	mCoreSyncConsumeAudio(audio->p->sync);
}

void GBAAudioScheduleFifoDma(struct GBAAudio* audio, int number, struct GBADMA* info) {
	info->reg = GBADMARegisterSetDestControl(info->reg, GBA_DMA_FIXED);
	info->reg = GBADMARegisterSetWidth(info->reg, 1);
	info->destOffset = 0;
	// The width was just forced to 32-bit, but sourceOffset was cached at CNT_HI
	// write time from the width the game programmed. Rescale it, keeping the
	// direction the source control selected.
	if (info->sourceOffset > 0) {
		info->sourceOffset = 4;
	} else if (info->sourceOffset < 0) {
		info->sourceOffset = -4;
	}
	switch (info->dest) {
	case GBA_BASE_IO | GBA_REG_FIFO_A_LO:
		audio->chA.dmaSource = number;
		break;
	case GBA_BASE_IO | GBA_REG_FIFO_B_LO:
		audio->chB.dmaSource = number;
		break;
	default:
		mLOG(GBA_AUDIO, GAME_ERROR, "Invalid FIFO destination: 0x%08X", info->dest);
		return;
	}
}

void GBAAudioWriteSOUND1CNT_LO(struct GBAAudio* audio, uint16_t value) {
	GBAAudioSample(audio, mTimingCurrentTime(&audio->p->timing));
	GBAudioWriteNR10(&audio->psg, value);
}

void GBAAudioWriteSOUND1CNT_HI(struct GBAAudio* audio, uint16_t value) {
	GBAAudioSample(audio, mTimingCurrentTime(&audio->p->timing));
	GBAudioWriteNR11(&audio->psg, value);
	GBAudioWriteNR12(&audio->psg, value >> 8);
}

void GBAAudioWriteSOUND1CNT_X(struct GBAAudio* audio, uint16_t value) {
	GBAAudioSample(audio, mTimingCurrentTime(&audio->p->timing));
	GBAudioWriteNR13(&audio->psg, value);
	GBAudioWriteNR14(&audio->psg, value >> 8);
}

void GBAAudioWriteSOUND2CNT_LO(struct GBAAudio* audio, uint16_t value) {
	GBAAudioSample(audio, mTimingCurrentTime(&audio->p->timing));
	GBAudioWriteNR21(&audio->psg, value);
	GBAudioWriteNR22(&audio->psg, value >> 8);
}

void GBAAudioWriteSOUND2CNT_HI(struct GBAAudio* audio, uint16_t value) {
	GBAAudioSample(audio, mTimingCurrentTime(&audio->p->timing));
	GBAudioWriteNR23(&audio->psg, value);
	GBAudioWriteNR24(&audio->psg, value >> 8);
}

void GBAAudioWriteSOUND3CNT_LO(struct GBAAudio* audio, uint16_t value) {
	GBAAudioSample(audio, mTimingCurrentTime(&audio->p->timing));
	audio->psg.ch3.size = GBAudioRegisterBankGetSize(value);
	audio->psg.ch3.bank = GBAudioRegisterBankGetBank(value);
	GBAudioWriteNR30(&audio->psg, value);
}

void GBAAudioWriteSOUND3CNT_HI(struct GBAAudio* audio, uint16_t value) {
	GBAAudioSample(audio, mTimingCurrentTime(&audio->p->timing));
	GBAudioWriteNR31(&audio->psg, value);
	audio->psg.ch3.volume = GBAudioRegisterBankVolumeGetVolumeGBA(value >> 8);
}

void GBAAudioWriteSOUND3CNT_X(struct GBAAudio* audio, uint16_t value) {
	GBAAudioSample(audio, mTimingCurrentTime(&audio->p->timing));
	GBAudioWriteNR33(&audio->psg, value);
	GBAudioWriteNR34(&audio->psg, value >> 8);
}

void GBAAudioWriteSOUND4CNT_LO(struct GBAAudio* audio, uint16_t value) {
	GBAAudioSample(audio, mTimingCurrentTime(&audio->p->timing));
	GBAudioWriteNR41(&audio->psg, value);
	GBAudioWriteNR42(&audio->psg, value >> 8);
}

void GBAAudioWriteSOUND4CNT_HI(struct GBAAudio* audio, uint16_t value) {
	GBAAudioSample(audio, mTimingCurrentTime(&audio->p->timing));
	GBAudioWriteNR43(&audio->psg, value);
	GBAudioWriteNR44(&audio->psg, value >> 8);
}

void GBAAudioWriteSOUNDCNT_LO(struct GBAAudio* audio, uint16_t value) {
	GBAAudioSample(audio, mTimingCurrentTime(&audio->p->timing));
	GBAudioWriteNR50(&audio->psg, value);
	GBAudioWriteNR51(&audio->psg, value >> 8);
}

void GBAAudioWriteSOUNDCNT_HI(struct GBAAudio* audio, uint16_t value) {
	audio->volume = GBARegisterSOUNDCNT_HIGetVolume(value);
	audio->volumeChA = GBARegisterSOUNDCNT_HIGetVolumeChA(value);
	audio->volumeChB = GBARegisterSOUNDCNT_HIGetVolumeChB(value);
	audio->chARight = GBARegisterSOUNDCNT_HIGetChARight(value);
	audio->chALeft = GBARegisterSOUNDCNT_HIGetChALeft(value);
	audio->chATimer = GBARegisterSOUNDCNT_HIGetChATimer(value);
	audio->chBRight = GBARegisterSOUNDCNT_HIGetChBRight(value);
	audio->chBLeft = GBARegisterSOUNDCNT_HIGetChBLeft(value);
	audio->chBTimer = GBARegisterSOUNDCNT_HIGetChBTimer(value);
	if (GBARegisterSOUNDCNT_HIIsChAReset(value)) {
		audio->chA.fifoWrite = 0;
		audio->chA.fifoRead = 0;
	}
	if (GBARegisterSOUNDCNT_HIIsChBReset(value)) {
		audio->chB.fifoWrite = 0;
		audio->chB.fifoRead = 0;
	}
}

void GBAAudioWriteSOUNDCNT_X(struct GBAAudio* audio, uint16_t value) {
	GBAAudioSample(audio, mTimingCurrentTime(&audio->p->timing));
	audio->enable = GBAudioEnableGetEnable(value);
	GBAudioWriteNR52(&audio->psg, value);
	if (!audio->enable) {
		int i;
		for (i = GBA_REG_SOUND1CNT_LO; i < GBA_REG_SOUNDCNT_HI; i += 2) {
			audio->p->memory.io[i >> 1] = 0;
		}
		audio->psg.ch3.size = 0;
		audio->psg.ch3.bank = 0;
		audio->psg.ch3.volume = 0;
		audio->volume = 0;
		audio->volumeChA = 0;
		audio->volumeChB = 0;
		audio->p->memory.io[GBA_REG(SOUNDCNT_HI)] &= 0xFF00;
	}
}

void GBAAudioWriteSOUNDBIAS(struct GBAAudio* audio, uint16_t value) {
	int32_t timestamp = mTimingCurrentTime(&audio->p->timing);
	GBAAudioSample(audio, timestamp);
#ifdef GS_AUDIO_32K
	// Golden Sun selects 65536Hz; its m4a mixer output is ~13kHz, so 32768Hz
	// loses nothing audible and halves the per-sample mixing/PSG work.
	value = GBARegisterSOUNDBIASSetResolution(value, 0);
#endif
	audio->soundbias = value;
	int32_t oldSampleInterval = audio->sampleInterval;
	audio->sampleInterval = 0x200 >> GBARegisterSOUNDBIASGetResolution(value);
	if (oldSampleInterval != audio->sampleInterval) {
		timestamp -= audio->lastSample;
		audio->sampleIndex = timestamp >> (9 - GBARegisterSOUNDBIASGetResolution(value));
		if (audio->sampleIndex >= GBA_MAX_BATCH_SAMPLES) {
			audio->sampleIndex = 0;
		}
		if (audio->p->stream && audio->p->stream->audioRateChanged) {
			audio->p->stream->audioRateChanged(audio->p->stream, GBA_ARM7TDMI_FREQUENCY / audio->sampleInterval);
		}
	}
}

void GBAAudioWriteWaveRAM(struct GBAAudio* audio, int address, uint32_t value) {
	int bank = !audio->psg.ch3.bank;

	// When the audio hardware is turned off, it acts like bank 0 has been
	// selected in SOUND3CNT_L, so any read comes from bank 1.
	if (!audio->enable) {
		bank = 1;
	}

	GBAudioRun(&audio->psg, mTimingCurrentTime(audio->psg.timing), 0x4);
	audio->psg.ch3.wavedata32[address | (bank * 4)] = value;
}

uint32_t GBAAudioReadWaveRAM(struct GBAAudio* audio, int address) {
	int bank = !audio->psg.ch3.bank;

	// When the audio hardware is turned off, it acts like bank 0 has been
	// selected in SOUND3CNT_L, so any read comes from bank 1.
	if (!audio->enable) {
		bank = 1;
	}

	GBAudioRun(&audio->psg, mTimingCurrentTime(audio->psg.timing), 0x4);
	return audio->psg.ch3.wavedata32[address | (bank * 4)];
}

uint32_t GBAAudioWriteFIFO(struct GBAAudio* audio, int address, uint32_t value) {
	struct GBAAudioFIFO* channel;
	switch (address) {
	case GBA_REG_FIFO_A_LO:
		channel = &audio->chA;
		break;
	case GBA_REG_FIFO_B_LO:
		channel = &audio->chB;
		break;
	default:
		mLOG(GBA_AUDIO, ERROR, "Bad FIFO write to address 0x%03x", address);
		return value;
	}
	channel->fifo[channel->fifoWrite] = value;
	++channel->fifoWrite;
	if (channel->fifoWrite == GBA_AUDIO_FIFO_SIZE) {
		channel->fifoWrite = 0;
	}
	return channel->fifo[channel->fifoWrite];
}

void GBAAudioSampleFIFO(struct GBAAudio* audio, int fifoId, int32_t cycles) {
	struct GBAAudioFIFO* channel;
	if (fifoId == 0) {
		channel = &audio->chA;
	} else if (fifoId == 1) {
		channel = &audio->chB;
	} else {
		mLOG(GBA_AUDIO, ERROR, "Bad FIFO write to address 0x%03x", fifoId);
		return;
	}
	int fifoSize;
	if (channel->fifoWrite >= channel->fifoRead) {
		fifoSize = channel->fifoWrite - channel->fifoRead;
	} else {
		fifoSize = GBA_AUDIO_FIFO_SIZE - channel->fifoRead + channel->fifoWrite;
	}
	if (GBA_AUDIO_FIFO_SIZE - fifoSize > 4 && channel->dmaSource > 0) {
		struct GBADMA* dma = &audio->p->memory.dma[channel->dmaSource];
		if (GBADMARegisterGetTiming(dma->reg) == GBA_DMA_TIMING_CUSTOM) {
			dma->when = mTimingCurrentTime(&audio->p->timing) - cycles;
			dma->nextCount = 4;
			GBADMARecalculateCycles(audio->p);
			GBAAudioScheduleFifoDma(audio, channel->dmaSource, dma);
			GBADMAUpdate(audio->p);
		}
	}
	if (!channel->internalRemaining && fifoSize) {
		channel->internalSample = channel->fifo[channel->fifoRead];
		channel->internalRemaining = 4;
		++channel->fifoRead;
		if (channel->fifoRead == GBA_AUDIO_FIFO_SIZE) {
			channel->fifoRead = 0;
		}
	}
	// The slot counts back from the sample event. Upstream counts from the
	// current time, so a pop processed a few cycles late can land a slot
	// later; here it is from the pop's own time (the overflow's, as on the
	// hardware), so it doesn't depend on when it is processed: timer.c does
	// most of timer 0's overflows later than their events would have run.
	// The count is from that block's event: the first one after the pop's
	// time (on the same cycle the sample event goes first), `ahead` blocks
	// before the batched event.
	int32_t untilEvent = mTimingUntil(&audio->p->timing, &audio->sampleEvent);
#ifdef __3DS__
	untilEvent += cycles;
	int32_t ahead = (untilEvent - 1) / SAMPLE_BLOCK;
#else
	int32_t ahead = (untilEvent + cycles - 1) / SAMPLE_BLOCK;
#endif
	if (ahead < 0) {
		ahead = 0;
	} else if (ahead >= GBA_AUDIO_BATCH) {
		ahead = GBA_AUDIO_BATCH - 1;
	}
	int perBlock = _blockSamples(audio);
	int bits = perBlock * GBA_AUDIO_BATCH;
	int32_t until = untilEvent - ahead * SAMPLE_BLOCK - 1;
	until += 1 << (9 - GBARegisterSOUNDBIASGetResolution(audio->soundbias));
	until >>= 9 - GBARegisterSOUNDBIASGetResolution(audio->soundbias);
	if (UNLIKELY(perBlock < until)) {
		until = perBlock;
	}
	if (until > 0) {
		int i;
		for (i = (GBA_AUDIO_BATCH - ahead) * perBlock - until; i < bits; ++i) {
			channel->samples[i] = channel->internalSample;
		}
	}
	if (channel->internalRemaining) {
		channel->internalSample >>= 8;
		--channel->internalRemaining;
	}
}

static int _applyBias(struct GBAAudio* audio, int sample) {
	sample += GBARegisterSOUNDBIASGetBias(audio->soundbias);
	if (sample >= 0x400) {
		sample = 0x3FF;
	} else if (sample < 0) {
		sample = 0;
	}
	return ((sample - GBARegisterSOUNDBIASGetBias(audio->soundbias)) * audio->masterVolume * 3) >> 4;
}

#ifdef __3DS__
// Silent PSG batches (perf_det.log): when no PSG channel's sample can change
// up to the batch's last sample, GBAudioRun once at that time and one
// GBAudioSamplePSG give every sample of the batch the same values the
// per-sample calls would (the channels' runs only depend on the end time).
bool gsPsgHoldEnabled = true;
unsigned gsPsgHoldBatches, gsPsgHoldMiss;

static bool _gsPsgHeld(const struct GBAudio* psg, int32_t last) {
	if ((psg->playingCh1 && psg->ch1.envelope.dead != 2) || last - psg->ch1.lastUpdate > 0x40000000) {
		return false;
	}
	if ((psg->playingCh2 && psg->ch2.envelope.dead != 2) || last - psg->ch2.lastUpdate > 0x40000000) {
		return false;
	}
	if (psg->playingCh3) {
		return false;
	}
	// Noise at volume 0 writes lsb * 0: only if its sample is 0 already.
	return !psg->playingCh4 || (!psg->ch4.envelope.currentVolume && !psg->ch4.sample);
}
#endif

void GBAAudioSample(struct GBAAudio* audio, int32_t timestamp) {
#ifdef __3DS__
	// The timer 0 overflows due by now (timer.c) wrote the slots mixed here.
	extern void gsTimerLazyBeforeMix(struct GBA* gba);
	gsTimerLazyBeforeMix(audio->p);
#endif
	timestamp -= audio->lastSample;
	timestamp -= audio->sampleIndex * audio->sampleInterval; // TODO: This can break if the interval changes between samples

	int maxSample = _blockSamples(audio) * GBA_AUDIO_BATCH;
	int sample;
#ifdef __3DS__
	bool held = false;
	int16_t heldLeft = 0;
	int16_t heldRight = 0;
	if (gsPsgHoldEnabled && timestamp >= audio->sampleInterval && audio->sampleIndex < maxSample) {
		int n = timestamp / audio->sampleInterval;
		if (n > maxSample - audio->sampleIndex) {
			n = maxSample - audio->sampleIndex;
		}
		int32_t last = (audio->sampleIndex + n - 1) * audio->sampleInterval + audio->lastSample;
		// (With the PSG off its runs do nothing and the samples stay as they are.)
		if (!audio->psg.enable || _gsPsgHeld(&audio->psg, last)) {
			GBAudioRun(&audio->psg, last, 0xF);
			GBAudioSamplePSG(&audio->psg, &heldLeft, &heldRight);
			held = true;
			++gsPsgHoldBatches;
		} else {
			++gsPsgHoldMiss;
		}
	}
#endif
	for (sample = audio->sampleIndex; timestamp >= audio->sampleInterval && sample < maxSample; ++sample, timestamp -= audio->sampleInterval) {
		int16_t sampleLeft = 0;
		int16_t sampleRight = 0;
		int psgShift = 4 - audio->volume;
#ifdef __3DS__
		if (held) {
			sampleLeft = heldLeft;
			sampleRight = heldRight;
		} else
#endif
		{
			GBAudioRun(&audio->psg, sample * audio->sampleInterval + audio->lastSample, 0xF);
			GBAudioSamplePSG(&audio->psg, &sampleLeft, &sampleRight);
		}
		sampleLeft >>= psgShift;
		sampleRight >>= psgShift;

		if (!audio->forceDisableChA) {
			if (audio->chALeft) {
				sampleLeft += (audio->chA.samples[sample] << 2) >> !audio->volumeChA;
			}

			if (audio->chARight) {
				sampleRight += (audio->chA.samples[sample] << 2) >> !audio->volumeChA;
			}
		}

		if (!audio->forceDisableChB) {
			if (audio->chBLeft) {
				sampleLeft += (audio->chB.samples[sample] << 2) >> !audio->volumeChB;
			}

			if (audio->chBRight) {
				sampleRight += (audio->chB.samples[sample] << 2) >> !audio->volumeChB;
			}
		}

		sampleLeft = _applyBias(audio, sampleLeft);
		sampleRight = _applyBias(audio, sampleRight);
		audio->currentSamples[sample].left = sampleLeft;
		audio->currentSamples[sample].right = sampleRight;
	}

	audio->sampleIndex = sample;
	if (sample == maxSample) {
		audio->lastSample += SAMPLE_INTERVAL;
		audio->sampleIndex = 0;
	}
}

static void _sample(struct mTiming* timing, void* user, uint32_t cyclesLate) {
	GS_AUDIO_TIME_START();
	GS_HT_AUD_BEGIN();
	struct GBAAudio* audio = user;
	GBAAudioSample(audio, mTimingCurrentTime(&audio->p->timing) - cyclesLate);
	GS_HT_AUD_MARK(0);

	int samples = _blockSamples(audio) * GBA_AUDIO_BATCH;
	memset(audio->chA.samples, audio->chA.samples[samples - 1], sizeof(audio->chA.samples));
	memset(audio->chB.samples, audio->chB.samples[samples - 1], sizeof(audio->chB.samples));

	mCoreSyncLockAudio(audio->p->sync);
	mAudioBufferWrite(&audio->psg.buffer, (int16_t*) audio->currentSamples, samples);
	GS_HT_AUD_MARK(1);
#if defined(__3DS__) && (defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG))
	// Running CRC of every emitted sample, for the determinism check: the
	// audio the game produces must not depend on the audio HLE.
	{
		_detAudioCrc(audio, samples);
		gsDetAudioCrcIndex = 0;
		// Raw samples of the whole battle (5) / boot-menu (7) check, to tell
		// tiny timing shifts from real mixing differences between builds.
		extern int gsDeterminismSlot(void);
		extern int gsDeterminismFrameIndex(void);
		int detFrame = gsDeterminismFrameIndex();
		int detSlot = gsDeterminismSlot();
		if ((detSlot == 7 || detSlot == 5) && detFrame >= 0) {
			extern void gsDetAudioAppend(const void* data, size_t bytes);
			gsDetAudioAppend(audio->currentSamples, samples * sizeof(audio->currentSamples[0]));
		}
	}
#endif
	GS_HT_AUD_MARK(2);
	if (audio->p->stream) {
		if (audio->p->stream->postAudioFrame) {
			int i;
			for (i = 0; i < samples; ++i) {
				audio->p->stream->postAudioFrame(audio->p->stream, audio->currentSamples[i].left,audio->currentSamples[i].right);
			}
		}
		if (audio->p->stream->postAudioBuffer) {
			unsigned produced = mAudioBufferAvailable(&audio->psg.buffer);
			bool wait = produced >= audio->samples;
			if (wait) {
				audio->p->stream->postAudioBuffer(audio->p->stream, &audio->psg.buffer);
			}
		}
	}
	GS_HT_AUD_MARK(3);
	if (!mCoreSyncProduceAudio(audio->p->sync, &audio->psg.buffer)) {
		// Interrupted
		GBAInterrupt(audio->p);
	}
	mTimingSchedule(timing, &audio->sampleEvent, SAMPLE_INTERVAL - cyclesLate);
	GS_HT_AUD_MARK(4);
	GS_AUDIO_TIME_END();
}

void GBAAudioSerialize(const struct GBAAudio* audio, struct GBASerializedState* state) {
	GBAudioPSGSerialize(&audio->psg, &state->audio.psg, &state->audio.flags);

	STORE_32(audio->chA.internalSample, 0, &state->audio.internalA);
	STORE_32(audio->chB.internalSample, 0, &state->audio.internalB);

	// Stored as the current block alone, as if the event ran every block
	// (the format other builds read). The per-block events are one block
	// apart back from the batched one; the blocks whose event is past are
	// produced first, and their samples, not yet emitted, are left out.
	int32_t now = mTimingCurrentTime(&audio->p->timing);
	int32_t until = mTimingUntil(&audio->p->timing, &audio->sampleEvent);
	int32_t block = GBA_AUDIO_BATCH - (until + SAMPLE_BLOCK - 1) / SAMPLE_BLOCK;
	if (block < 0) {
		block = 0;
	} else if (block >= GBA_AUDIO_BATCH) {
		block = GBA_AUDIO_BATCH - 1;
	}
	if (block) {
		GBAAudioSample((struct GBAAudio*) audio, audio->sampleEvent.when - (GBA_AUDIO_BATCH - block) * SAMPLE_BLOCK);
	}
	int perBlock = _blockSamples(audio);
	unsigned first = block * perBlock;
	int32_t blockStart = audio->lastSample + block * SAMPLE_BLOCK;
	unsigned blockIndex = audio->sampleIndex > first ? audio->sampleIndex - first : 0;
	if (blockStart > now) {
		// The last block was finished before its event, and the interval
		// wrapped: so would the block alone.
		blockStart = audio->lastSample;
		blockIndex = 0;
	} else if (blockIndex >= (unsigned) perBlock) {
		blockStart += SAMPLE_BLOCK;
		blockIndex = 0;
	}
	memcpy(state->samples.chA, &audio->chA.samples[first], sizeof(state->samples.chA));
	memcpy(state->samples.chB, &audio->chB.samples[first], sizeof(state->samples.chB));

	size_t i;
	for (i = 0; i < GBA_MAX_SAMPLES; ++i) {
		STORE_16(audio->currentSamples[first + i].left, 0, &state->currentSamples[i].left);
		STORE_16(audio->currentSamples[first + i].right, 0, &state->currentSamples[i].right);
	}
	STORE_32(blockStart, 0, &state->audio.lastSample);

	int readA = audio->chA.fifoRead;
	int readB = audio->chB.fifoRead;
	for (i = 0; i < GBA_AUDIO_FIFO_SIZE; ++i) {
		STORE_32(audio->chA.fifo[readA], i << 2, state->audio.fifoA);
		STORE_32(audio->chB.fifo[readB], i << 2, state->audio.fifoB);
		++readA;
		if (readA == GBA_AUDIO_FIFO_SIZE) {
			readA = 0;
		}
		++readB;
		if (readB == GBA_AUDIO_FIFO_SIZE) {
			readB = 0;
		}
	}

	int fifoSizeA;
	if (audio->chA.fifoWrite >= audio->chA.fifoRead) {
		fifoSizeA = audio->chA.fifoWrite - audio->chA.fifoRead;
	} else {
		fifoSizeA = GBA_AUDIO_FIFO_SIZE - audio->chA.fifoRead + audio->chA.fifoWrite;
	}

	int fifoSizeB;
	if (audio->chB.fifoWrite >= audio->chB.fifoRead) {
		fifoSizeB = audio->chB.fifoWrite - audio->chB.fifoRead;
	} else {
		fifoSizeB = GBA_AUDIO_FIFO_SIZE - audio->chB.fifoRead + audio->chB.fifoWrite;
	}

	GBASerializedAudioFlags flags = 0;
	flags = GBASerializedAudioFlagsSetFIFOSamplesA(flags, fifoSizeA);
	flags = GBASerializedAudioFlagsSetFIFOSamplesB(flags, fifoSizeB);
	flags = GBASerializedAudioFlagsSetFIFOInternalSamplesA(flags, audio->chA.internalRemaining);
	flags = GBASerializedAudioFlagsSetFIFOInternalSamplesB(flags, audio->chB.internalRemaining);
	STORE_16(flags, 0, &state->audio.gbaFlags);

	GBASerializedAudioFlags2 flags2 = 0;
	flags2 = GBASerializedAudioFlags2SetSampleIndex(flags2, blockIndex);
	// This flag was introduced in 0.11 and will only ever be 0, 1 or 2, so we
	// add 1 and use a non-zero value to mark its presence in the state file
	flags2 = GBASerializedAudioFlags2SetChASource(flags2, audio->chA.dmaSource + 1);
	flags2 = GBASerializedAudioFlags2SetChBSource(flags2, audio->chB.dmaSource + 1);
	STORE_32(flags2, 0, &state->audio.gbaFlags2);

	STORE_32(until - (GBA_AUDIO_BATCH - 1 - block) * SAMPLE_BLOCK, 0, &state->audio.nextSample);
}

// Before GBAIODeserialize: its sound register writes sample and run the PSG,
// so they must not depend on what ran before the load.
void GBAAudioPrepareDeserialize(struct GBAAudio* audio) {
	GBAudioClearChannels(&audio->psg);
	audio->lastSample = mTimingCurrentTime(&audio->p->timing);
	audio->sampleIndex = 0;
}

void GBAAudioDeserialize(struct GBAAudio* audio, const struct GBASerializedState* state) {
	GBAudioPSGDeserialize(&audio->psg, &state->audio.psg, &state->audio.flags);

	uint16_t reg;
	LOAD_16(reg, GBA_REG_SOUND1CNT_X, state->io);
	GBAIOWrite(audio->p, GBA_REG_SOUND1CNT_X, reg & 0x7FFF);
	LOAD_16(reg, GBA_REG_SOUND2CNT_HI, state->io);
	GBAIOWrite(audio->p, GBA_REG_SOUND2CNT_HI, reg & 0x7FFF);
	LOAD_16(reg, GBA_REG_SOUND3CNT_X, state->io);
	GBAIOWrite(audio->p, GBA_REG_SOUND3CNT_X, reg & 0x7FFF);
	LOAD_16(reg, GBA_REG_SOUND4CNT_HI, state->io);
	GBAIOWrite(audio->p, GBA_REG_SOUND4CNT_HI, reg & 0x7FFF);

	LOAD_32(audio->chA.internalSample, 0, &state->audio.internalA);
	LOAD_32(audio->chB.internalSample, 0, &state->audio.internalB);
	// One block's samples; the interval's later blocks start out as its
	// last one, as the per-block event's fill would leave them.
	memcpy(audio->chA.samples, state->samples.chA, sizeof(state->samples.chA));
	memcpy(audio->chB.samples, state->samples.chB, sizeof(state->samples.chB));
	int perBlock = _blockSamples(audio);
	memset(&audio->chA.samples[perBlock], audio->chA.samples[perBlock - 1], sizeof(audio->chA.samples) - perBlock);
	memset(&audio->chB.samples[perBlock], audio->chB.samples[perBlock - 1], sizeof(audio->chB.samples) - perBlock);

	size_t i;
	for (i = 0; i < GBA_MAX_SAMPLES; ++i) {
		LOAD_16(audio->currentSamples[i].left, 0, &state->currentSamples[i].left);
		LOAD_16(audio->currentSamples[i].right, 0, &state->currentSamples[i].right);
	}
	LOAD_32(audio->lastSample, 0, &state->audio.lastSample);

	int readA = 0;
	int readB = 0;
	for (i = 0; i < GBA_AUDIO_FIFO_SIZE; ++i) {
		LOAD_32(audio->chA.fifo[readA], i << 2, state->audio.fifoA);
		LOAD_32(audio->chB.fifo[readB], i << 2, state->audio.fifoB);
		++readA;
		++readB;
	}
	audio->chA.fifoRead = 0;
	audio->chB.fifoRead = 0;

	GBASerializedAudioFlags flags;
	LOAD_16(flags, 0, &state->audio.gbaFlags);
	audio->chA.fifoWrite = GBASerializedAudioFlagsGetFIFOSamplesA(flags);
	audio->chB.fifoWrite = GBASerializedAudioFlagsGetFIFOSamplesB(flags);
	audio->chA.internalRemaining = GBASerializedAudioFlagsGetFIFOInternalSamplesA(flags);
	audio->chB.internalRemaining = GBASerializedAudioFlagsGetFIFOInternalSamplesB(flags);

	GBASerializedAudioFlags2 flags2;
	LOAD_32(flags2, 0, &state->audio.gbaFlags2);
	audio->sampleIndex = GBASerializedAudioFlags2GetSampleIndex(flags2);
	// This flag was introduced in 0.11 and will only ever be 0, 1 or 2, so we
	// add 1 and use a non-zero value to mark its presence in the state file
	if (GBASerializedAudioFlags2GetChASource(flags2) > 0) {
		audio->chA.dmaSource = GBASerializedAudioFlags2GetChASource(flags2) - 1;
	}
	if (GBASerializedAudioFlags2GetChBSource(flags2) > 0) {
		audio->chB.dmaSource = GBASerializedAudioFlags2GetChBSource(flags2) - 1;
	}

	uint32_t when;
	LOAD_32(when, 0, &state->audio.nextSample);
	if (state->versionMagic < 0x01000007) {
		audio->lastSample = when - SAMPLE_BLOCK;
	}
	// The stored block starts this interval.
	mTimingSchedule(&audio->p->timing, &audio->sampleEvent, when + SAMPLE_INTERVAL - SAMPLE_BLOCK);
#if defined(__3DS__) && (defined(GS_DIAGNOSTICS) || defined(GS_PERF_LOG))
	gsDetAudioCrcIndex = 0;
#endif
}
