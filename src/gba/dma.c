/* Copyright (c) 2013-2015 Jeffrey Pfau
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include <mgba/internal/gba/dma.h>

#include <mgba/internal/arm/macros.h>
#include <mgba/internal/gba/gba.h>
#include <mgba/internal/gba/io.h>
#include <mgba/internal/gba/serialize.h>

mLOG_DEFINE_CATEGORY(GBA_DMA, "GBA DMA", "gba.dma");

#if defined(__3DS__) && defined(GS_DIAGNOSTICS)
#include <3ds.h>
float gsDmaAccumMs = 0;
#define GS_DMA_TIME_START() u64 _gsDmT0 = svcGetSystemTick()
#define GS_DMA_TIME_END() gsDmaAccumMs += (float) ((svcGetSystemTick() - _gsDmT0) / CPU_TICKS_PER_MSEC)
// Investigation: DMA cost spiked to ~9ms while just walking (vs ~1-2ms
// typical), never explained. GBADMAService is called once per transferred
// UNIT (one word/halfword), so counting calls this frame per destination
// region directly gives total words moved there this frame -- cheap single
// array increment, no behavior change. Regions follow BASE_OFFSET's shift
// (addr>>24 & 0xF): 0=BIOS 2=EWRAM 3=IWRAM 4=IO 5=PALETTE 6=VRAM 7=OAM
// 8+=ROM. Also bucket by GBA DMA timing mode (0=immediate 1=vblank
// 2=hblank 3=special) and by channel (0-3), reset each frame alongside
// gsDmaAccumMs.
uint32_t gsDmaDestRegionCount[16];
uint32_t gsDmaTimingCount[4];
uint32_t gsDmaChannelCount[4];
#else
#define GS_DMA_TIME_START()
#define GS_DMA_TIME_END()
#endif

#if defined(__3DS__) && defined(GS_HOST_TIME)
// DMA events and units moved per channel (gui-runner.c reads and resets
// them), next to core/timing.c's time for the "GBA DMA" event.
uint32_t gsHtDmaEv[4], gsHtDmaUnits[4];
#define GS_HT_DMA_EV(N) ++gsHtDmaEv[(N) & 3]
#define GS_HT_DMA_UNITS(N, U) gsHtDmaUnits[(N) & 3] += (U)
#else
#define GS_HT_DMA_EV(N)
#define GS_HT_DMA_UNITS(N, U)
#endif

static void _dmaEvent(struct mTiming* timing, void* context, uint32_t cyclesLate);

static void GBADMAService(struct GBA* gba, int number, struct GBADMA* info);

static const int DMA_OFFSET[] = { 1, -1, 0, 1 };

static const uint32_t DMA_SRC_MASK[] = {
	0x07FFFFFE,
	0x0FFFFFFE,
	0x0FFFFFFE,
	0x0FFFFFFE,
};

static const uint32_t DMA_DST_MASK[] = {
	0x07FFFFFE,
	0x07FFFFFE,
	0x07FFFFFE,
	0x0FFFFFFE,
};

void GBADMAInit(struct GBA* gba) {
	gba->memory.dmaEvent.name = "GBA DMA";
	gba->memory.dmaEvent.callback = _dmaEvent;
	gba->memory.dmaEvent.context = gba;
	gba->memory.dmaEvent.priority = 0x40;
}

void GBADMAReset(struct GBA* gba) {
	memset(gba->memory.dma, 0, sizeof(gba->memory.dma));
	int i;
	for (i = 0; i < 4; ++i) {
		gba->memory.dma[i].count = 0x4000;
		gba->memory.dma[i].latch = 0;
	}
	gba->memory.dma[3].count = 0x10000;
	gba->memory.activeDMA = -1;
}
static bool _isValidDMASAD(int dma, uint32_t address) {
	if (dma == 0 && address >= GBA_BASE_ROM0 && address < GBA_BASE_SRAM) {
		return false;
	}
	return address >= GBA_BASE_EWRAM;
}

static bool _isValidDMADAD(int dma, uint32_t address) {
	return dma == 3 || address < GBA_BASE_ROM0;
}

uint32_t GBADMAWriteSAD(struct GBA* gba, int dma, uint32_t address) {
	struct GBAMemory* memory = &gba->memory;
	if (!_isValidDMASAD(dma, address)) {
		mLOG(GBA_DMA, GAME_ERROR, "Invalid DMA source address: 0x%08X", address);
	}
	memory->dma[dma].source = address & DMA_SRC_MASK[dma];
	return memory->dma[dma].source;
}

uint32_t GBADMAWriteDAD(struct GBA* gba, int dma, uint32_t address) {
	struct GBAMemory* memory = &gba->memory;
	if (!_isValidDMADAD(dma, address)) {
		mLOG(GBA_DMA, GAME_ERROR, "Invalid DMA destination address: 0x%08X", address);
	}
	memory->dma[dma].dest = address & DMA_DST_MASK[dma];
	return memory->dma[dma].dest;
}

void GBADMAReload(struct GBA* gba, int dma) {
	struct GBAMemory* memory = &gba->memory;
	memory->dma[dma].count = memory->io[(GBA_REG_DMA0CNT_LO + dma * (GBA_REG_DMA1CNT_LO - GBA_REG_DMA0CNT_LO)) >> 1];
	if (dma == 3) {
		if (!memory->dma[dma].count) {
			memory->dma[dma].count = 0x10000;
		}
	} else {
		memory->dma[dma].count &= 0x3FFF;
		if (!memory->dma[dma].count) {
			memory->dma[dma].count = 0x4000;
		}
	}
}

uint16_t GBADMAWriteCNT_HI(struct GBA* gba, int dma, uint16_t control) {
	struct GBAMemory* memory = &gba->memory;
	struct GBADMA* currentDma = &memory->dma[dma];
	int wasEnabled = GBADMARegisterIsEnable(currentDma->reg);
	if (dma < 3) {
		control &= 0xF7E0;
	} else {
		control &= 0xFFE0;
	}
	currentDma->reg = control;

	uint32_t width = 2 << GBADMARegisterGetWidth(currentDma->reg);
	if (currentDma->source >= GBA_BASE_ROM0 && currentDma->source < GBA_BASE_SRAM) {
		currentDma->sourceOffset = width;
	} else {
		currentDma->sourceOffset = DMA_OFFSET[GBADMARegisterGetSrcControl(currentDma->reg)] * width;
	}
	currentDma->destOffset = DMA_OFFSET[GBADMARegisterGetDestControl(currentDma->reg)] * width;

	if (GBADMARegisterIsDRQ(currentDma->reg)) {
		mLOG(GBA_DMA, STUB, "DRQ not implemented");
	}

	if (!wasEnabled && GBADMARegisterIsEnable(currentDma->reg)) {
		currentDma->nextSource = currentDma->source;
		currentDma->nextDest = currentDma->dest;
		GBADMAReload(gba, dma);

		if (currentDma->nextSource & (width - 1)) {
			mLOG(GBA_DMA, GAME_ERROR, "Misaligned DMA source address: 0x%08X", currentDma->nextSource);
		}
		if (currentDma->nextDest & (width - 1)) {
			mLOG(GBA_DMA, GAME_ERROR, "Misaligned DMA destination address: 0x%08X", currentDma->nextDest);
		}
		mLOG(GBA_DMA, INFO, "Starting DMA %i 0x%08X -> 0x%08X (%04X:%04X)", dma,
		     currentDma->nextSource, currentDma->nextDest,
		     currentDma->reg, currentDma->count & 0xFFFF);

		currentDma->nextSource &= -width;
		currentDma->nextDest &= -width;

		if (GBADMARegisterGetTiming(currentDma->reg) == GBA_DMA_TIMING_NOW) {
			currentDma->nextCount = currentDma->count;
			currentDma->when = mTimingCurrentTime(&gba->timing) + 3; // DMAs take 3 cycles to start
			GBADMAUpdate(gba);
		}
	}
	// If the DMA has already occurred, this value might have changed since the function started
	return currentDma->reg;
}

void GBADMARunHblank(struct GBA* gba, int32_t cycles) {
	struct GBAMemory* memory = &gba->memory;
	struct GBADMA* dma;
	bool found = false;
	int i;
	for (i = 0; i < 4; ++i) {
		dma = &memory->dma[i];
		if (GBADMARegisterIsEnable(dma->reg) && GBADMARegisterGetTiming(dma->reg) == GBA_DMA_TIMING_HBLANK) {
			dma->when = mTimingCurrentTime(&gba->timing) + 3 + cycles;
			if (!dma->nextCount) {
				dma->nextCount = dma->count;
			}
			found = true;
		}
	}
	if (found) {
		GBADMAUpdate(gba);
	}
}

void GBADMARunVblank(struct GBA* gba, int32_t cycles) {
	struct GBAMemory* memory = &gba->memory;
	struct GBADMA* dma;
	bool found = false;
	int i;
	for (i = 0; i < 4; ++i) {
		dma = &memory->dma[i];
		if (GBADMARegisterIsEnable(dma->reg) && GBADMARegisterGetTiming(dma->reg) == GBA_DMA_TIMING_VBLANK) {
			dma->when = mTimingCurrentTime(&gba->timing) + 3 + cycles;
			if (!dma->nextCount) {
				dma->nextCount = dma->count;
			}
			found = true;
		}
	}
	if (found) {
		GBADMAUpdate(gba);
	}
}

void GBADMARunDisplayStart(struct GBA* gba, int32_t cycles) {
	struct GBAMemory* memory = &gba->memory;
	struct GBADMA* dma = &memory->dma[3];
	if (GBADMARegisterIsEnable(dma->reg) && GBADMARegisterGetTiming(dma->reg) == GBA_DMA_TIMING_CUSTOM) {
		dma->when = mTimingCurrentTime(&gba->timing) + 3 + cycles;
		if (!dma->nextCount) {
			dma->nextCount = dma->count;
		}
		GBADMAUpdate(gba);
	}
}

#ifdef GS_NO_DMA_BATCH
bool gsDmaBatchEnabled = false;
#else
bool gsDmaBatchEnabled = true;
#endif
unsigned gsDmaBatchedUnits = 0;

// Regions a batched unit may read or write: plain memory only. I/O (timers,
// FIFOs, DMA registers...) can depend on the current time or start other
// transfers, and ROM2_EX/SRAM may be EEPROM/save hardware.
static bool _gsDmaPlainSource(uint32_t region) {
	return (region >= GBA_REGION_EWRAM && region <= GBA_REGION_IWRAM)
		|| (region >= GBA_REGION_PALETTE_RAM && region <= GBA_REGION_ROM2);
}

// ... plus the sound FIFOs (32-bit units): a FIFO write only queues the word
// (GBAAudioWriteFIFO), nothing there depends on the time. The sound DMAs
// move 4 words per transfer, so this saves 3 of their 5 events.
static bool _gsDmaPlainDest(uint32_t dest, struct GBADMA* dma) {
	uint32_t region = dest >> BASE_OFFSET;
	if ((region >= GBA_REGION_EWRAM && region <= GBA_REGION_IWRAM)
		|| (region >= GBA_REGION_PALETTE_RAM && region <= GBA_REGION_OAM)) {
		return true;
	}
	// The display registers from BG0CNT up to the sound ones (scroll, affine,
	// windows, mosaic, blending): GBAIOWrite hands them straight to the
	// renderer, which keeps them in write order (the per-scanline HBlank DMAs
	// of the field effects).
	uint32_t width = 2 << GBADMARegisterGetWidth(dma->reg);
	if (dest >= GBA_BASE_IO + GBA_REG_BG0CNT && dest + width <= GBA_BASE_IO + GBA_REG_SOUND1CNT_LO) {
		return true;
	}
	return (dest == GBA_BASE_IO + GBA_REG_FIFO_A_LO || dest == GBA_BASE_IO + GBA_REG_FIFO_B_LO)
		&& GBADMARegisterGetWidth(dma->reg);
}

// mGBA moves one unit per timing event. When the transfer's next unit is
// also the very next event in the queue, nothing else can run in between
// (the CPU is blocked during DMA), so servicing it right away instead of
// going back through mTimingTick gives the same writes in the same order at
// the same emulated times (each unit's time lives in dma->when). The last
// unit always goes through the queue: it raises the IRQ with cyclesLate.
static bool _gsDmaCanBatch(struct GBA* gba, struct mTiming* timing, int number, struct GBADMA* dma) {
	struct GBAMemory* memory = &gba->memory;
	return memory->activeDMA == number && (dma->nextCount & 0xFFFFF) && timing->root == &memory->dmaEvent
		&& !timing->reroot && !gba->earlyExit && _gsDmaPlainSource(dma->nextSource >> BASE_OFFSET)
		&& _gsDmaPlainDest(dma->nextDest, dma);
}

unsigned gsDmaBulkUnits = 0;

// Units of the burst below moved together: between memories that only hold
// data (RAM or cartridge to RAM or VRAM), onwards or from one place, inside
// one region, all of them starting before `other` and before any channel that
// would take over. The transfer's last unit is never among them. The caller
// has checked the first one may run; returns how many ran, all accounted for.
static unsigned _gsDmaBulk(struct GBA* gba, int number, struct GBADMA* info, const struct mTimingEvent* other) {
	struct GBAMemory* memory = &gba->memory;
	struct ARMCore* cpu = gba->cpu;
	uint32_t count = (info->nextCount & 0xFFFFF) - 1;
	if (count < 4) {
		return 0;
	}
	const uint32_t width = 2 << GBADMARegisterGetWidth(info->reg);
	const uint32_t source = info->nextSource, dest = info->nextDest;
	const uint32_t from = source & 0x00FFFFFF, to = dest & 0x00FFFFFF;
	const uint32_t step = 2 + info->cycles;
	if ((info->sourceOffset && info->sourceOffset != (int32_t) width) || info->destOffset != (int32_t) width || (int32_t) step <= 0 ||
	    ((source | dest) & (width - 1)) || cpu->memory.load32 != GBALoad32 || cpu->memory.store32 != GBAStore32 ||
	    cpu->memory.load16 != GBALoad16 || cpu->memory.store16 != GBAStore16) {
		return 0;
	}
	const uint8_t* src;
	uint32_t srcAt, srcSize;
	switch (source >> BASE_OFFSET) {
	case GBA_REGION_EWRAM:
		src = (const uint8_t*) memory->wram;
		srcSize = GBA_SIZE_EWRAM;
		srcAt = source & (GBA_SIZE_EWRAM - 1);
		break;
	case GBA_REGION_IWRAM:
		src = (const uint8_t*) memory->iwram;
		srcSize = GBA_SIZE_IWRAM;
		srcAt = source & (GBA_SIZE_IWRAM - 1);
		break;
	case GBA_REGION_ROM0:
	case GBA_REGION_ROM0_EX:
		src = (const uint8_t*) memory->rom;
		srcSize = memory->romSize;
		srcAt = source & (GBA_SIZE_ROM0 - 1);
		break;
	default:
		return 0;
	}
	uint8_t* dst;
	uint32_t dstAt, dstSize;
	const bool vram = (dest >> BASE_OFFSET) == GBA_REGION_VRAM;
	switch (dest >> BASE_OFFSET) {
	case GBA_REGION_EWRAM:
		dst = (uint8_t*) memory->wram;
		dstSize = GBA_SIZE_EWRAM;
		dstAt = dest & (GBA_SIZE_EWRAM - 1);
		break;
	case GBA_REGION_IWRAM:
		dst = (uint8_t*) memory->iwram;
		dstSize = GBA_SIZE_IWRAM;
		dstAt = dest & (GBA_SIZE_IWRAM - 1);
		break;
	case GBA_REGION_VRAM:
		if (gba->video.renderer->cache) {
			return 0;
		}
		dst = (uint8_t*) gba->video.vram;
		dstSize = GBA_SIZE_VRAM;
		dstAt = dest & 0x0001FFFF;
		break;
	default:
		return 0;
	}
	// Inside both memories, and short of the regions' ends (their waits are
	// worked out again there).
	if (srcAt + width > srcSize || dstAt + width > dstSize) {
		return 0;
	}
	uint32_t most = (dstSize - dstAt) / width;
	if (count > most) {
		count = most;
	}
	most = (0x00FFFFFF - to) / width;
	if (count > most) {
		count = most;
	}
	if (info->sourceOffset) {
		most = (srcSize - srcAt) / width;
		if (count > most) {
			count = most;
		}
		most = (0x00FFFFFF - from) / width;
		if (count > most) {
			count = most;
		}
	}
	// By time: unit n starts n steps from now.
	if (other) {
		most = ((uint32_t) (other->when - info->when) - 1) / step + 1;
		if (count > most) {
			count = most;
		}
	}
	int i;
	for (i = 0; i < number; ++i) {
		const struct GBADMA* dma = &memory->dma[i];
		if (GBADMARegisterIsEnable(dma->reg) && dma->nextCount) {
			most = ((uint32_t) (dma->when - info->when) - 1) / step + 1;
			if (count > most) {
				count = most;
			}
		}
	}
	if (count < 4) {
		return 0;
	}

	const uint32_t bytes = count * width;
	const uint8_t* s = &src[srcAt];
	uint8_t* d = &dst[dstAt];
	const bool apart = src != dst || srcAt + (info->sourceOffset ? bytes : width) <= dstAt || dstAt + bytes <= srcAt;
	if (!apart) {
		return 0;
	}
	uint32_t value = 0;
	uint32_t n;
	if (vram) {
		// Only what changes is written and told, once every 0x800 bytes (the
		// renderer keeps nothing finer: video-logger.c, video-software.c).
		uint32_t at = dstAt;
		const uint32_t end = dstAt + bytes;
		while (at < end) {
			uint32_t stop = (at | 0x7FF) + 1;
			if (stop > end) {
				stop = end;
			}
			const uint32_t chunk = at;
			uint32_t changed = 0;
			if (width == 4) {
				for (; at < stop; at += 4) {
					uint32_t old;
					LOAD_32(value, 0, s);
					s += info->sourceOffset;
					LOAD_32(old, at, dst);
					if (old != value) {
						STORE_32(value, at, dst);
						changed = 1;
					}
				}
			} else {
				for (; at < stop; at += 2) {
					uint32_t old;
					LOAD_16(value, 0, s);
					s += info->sourceOffset;
					LOAD_16(old, at, dst);
					if (old != value) {
						STORE_16(value, at, dst);
						changed = 1;
					}
				}
			}
			if (changed) {
				gba->video.renderer->writeVRAM(gba->video.renderer, chunk & ~1u);
			}
		}
	} else if (info->sourceOffset) {
		memcpy(d, s, bytes);
		if (width == 4) {
			LOAD_32(value, bytes - 4, d);
		} else {
			LOAD_16(value, bytes - 2, d);
		}
	} else if (width == 4) {
		LOAD_32(value, 0, s);
		for (n = 0; n < bytes; n += 4) {
			STORE_32(value, n, d);
		}
	} else {
		LOAD_16(value, 0, s);
		for (n = 0; n < bytes; n += 2) {
			STORE_16(value, n, d);
		}
	}
	if (dst == (uint8_t*) memory->iwram) {
		++gsIwramWriteGen;
	}
	info->latch = width == 4 ? value : (value & 0xFFFF) | value << 16;
	gba->bus = info->latch;
	info->nextSource += info->sourceOffset * count;
	info->nextDest += bytes;
	info->when += step * count;
	info->nextCount -= count;
	for (i = 0; i < 4; ++i) {
		struct GBADMA* dma = &memory->dma[i];
		if (GBADMARegisterIsEnable(dma->reg) && dma->nextCount && (int32_t) (dma->when - info->when) < 0) {
			dma->when = info->when;
		}
	}
	gsDmaBulkUnits += count;
	return count;
}

// Services the transfer's following units back to back, each exactly as
// GBADMAService would (same reads/writes, latch, bus, cycle accounting and
// pushing of other channels' start times), for as long as each unit's start
// time stays before the next queued event and no other channel would take
// over. Reschedules the DMA event once at the end instead of per unit. The
// caller has already taken the DMA event off the queue.
static void _gsDmaBurst(struct GBA* gba, struct mTiming* timing, int number, struct GBADMA* info) {
	struct GBAMemory* memory = &gba->memory;
	struct ARMCore* cpu = gba->cpu;
	struct mTimingEvent* other = timing->root;
	uint32_t width = 2 << GBADMARegisterGetWidth(info->reg);
	enum mMemoryAccessSource oldAccess = cpu->memory.accessSource;
	gba->performingDMA = 1 | (number << 1);
	cpu->memory.accessSource = mACCESS_DMA;
	unsigned units = 0;
	while (info->nextCount & 0xFFFFF) {
		if (other && (int32_t) (info->when - other->when) >= 0) {
			break;
		}
		uint32_t source = info->nextSource;
		uint32_t dest = info->nextDest;
		uint32_t sourceRegion = source >> BASE_OFFSET;
		uint32_t destRegion = dest >> BASE_OFFSET;
		if (!_gsDmaPlainSource(sourceRegion) || !_gsDmaPlainDest(dest, info)) {
			break;
		}
		int i;
		bool preempted = false;
		for (i = 0; i < 4; ++i) {
			struct GBADMA* dma = &memory->dma[i];
			if (i != number && GBADMARegisterIsEnable(dma->reg) && dma->nextCount) {
				int32_t time = dma->when - info->when;
				if (time < 0 || (time == 0 && i < number)) {
					preempted = true;
				}
			}
		}
		if (preempted) {
			break;
		}
		unsigned bulk = _gsDmaBulk(gba, number, info, other);
		if (bulk) {
			units += bulk;
			continue;
		}

		info->when += 2 + info->cycles;
		if (destRegion == GBA_REGION_IWRAM) {
			++gsIwramWriteGen;
		}
		if (width == 4) {
			info->latch = cpu->memory.load32(cpu, source, 0);
			cpu->memory.store32(cpu, dest, info->latch, 0);
			gba->bus = info->latch;
		} else {
			info->latch = cpu->memory.load16(cpu, source, 0);
			info->latch |= info->latch << 16;
			cpu->memory.store16(cpu, dest, info->latch >> (8 * (dest & 2)), 0);
			gba->bus = (info->latch & 0xFFFF) | (info->latch << 16);
		}

		info->nextSource += info->sourceOffset;
		info->nextDest += info->destOffset;
		if (UNLIKELY(sourceRegion != info->nextSource >> BASE_OFFSET) || UNLIKELY(destRegion != info->nextDest >> BASE_OFFSET)) {
			if (info->nextSource >= GBA_BASE_ROM0 && info->nextSource < GBA_BASE_SRAM) {
				info->sourceOffset = width;
			} else {
				info->sourceOffset = DMA_OFFSET[GBADMARegisterGetSrcControl(info->reg)] * width;
			}
			if (width == 4) {
				info->cycles = memory->waitstatesSeq32[info->nextSource >> BASE_OFFSET] + memory->waitstatesSeq32[info->nextDest >> BASE_OFFSET];
			} else {
				info->cycles = memory->waitstatesSeq16[info->nextSource >> BASE_OFFSET] + memory->waitstatesSeq16[info->nextDest >> BASE_OFFSET];
			}
		}
		--info->nextCount;

		for (i = 0; i < 4; ++i) {
			struct GBADMA* dma = &memory->dma[i];
			if (GBADMARegisterIsEnable(dma->reg) && dma->nextCount) {
				int32_t time = dma->when - info->when;
				if (time < 0) {
					dma->when = info->when;
				}
			}
		}
		if (!info->nextCount) {
			info->nextCount |= 0x80000000;
			if (sourceRegion < GBA_REGION_ROM0 || destRegion < GBA_REGION_ROM0) {
				info->when += 2;
			}
		}
		++units;
	}
	gba->performingDMA = 0;
	cpu->memory.accessSource = oldAccess;
	gsDmaBatchedUnits += units;
	GS_HT_DMA_UNITS(number, units);
	GBADMAUpdate(gba);
}

void _dmaEvent(struct mTiming* timing, void* context, uint32_t cyclesLate) {
	UNUSED(cyclesLate);
	struct GBA* gba = context;
	struct GBAMemory* memory = &gba->memory;
	struct GBADMA* dma = &memory->dma[memory->activeDMA];
	if (dma->nextCount == dma->count) {
		dma->when = mTimingCurrentTime(&gba->timing);
	}
	GS_HT_DMA_EV(memory->activeDMA);
	if (dma->nextCount & 0xFFFFF) {
		int number = memory->activeDMA;
		GBADMAService(gba, number, dma);
		GS_HT_DMA_UNITS(number, 1);
		if (gsDmaBatchEnabled && _gsDmaCanBatch(gba, timing, number, dma)) {
			// What mTimingTick does before calling us again.
			timing->root = memory->dmaEvent.next;
			_gsDmaBurst(gba, timing, number, dma);
		}
	} else {
		dma->nextCount = 0;
		bool noRepeat = !GBADMARegisterIsRepeat(dma->reg);
		noRepeat |= GBADMARegisterGetTiming(dma->reg) == GBA_DMA_TIMING_NOW;
		noRepeat |= memory->activeDMA == 3 && GBADMARegisterGetTiming(dma->reg) == GBA_DMA_TIMING_CUSTOM && gba->video.vcount == GBA_VIDEO_VERTICAL_PIXELS + 1;
		if (noRepeat) {
			dma->reg = GBADMARegisterClearEnable(dma->reg);

			// Clear the enable bit in memory
			memory->io[(GBA_REG_DMA0CNT_HI + memory->activeDMA * (GBA_REG_DMA1CNT_HI - GBA_REG_DMA0CNT_HI)) >> 1] &= 0x7FE0;
		} else {
			GBADMAReload(gba, memory->activeDMA);
		}
		if (GBADMARegisterGetDestControl(dma->reg) == GBA_DMA_INCREMENT_RELOAD) {
			dma->nextDest = dma->dest;
		}
		if (GBADMARegisterIsDoIRQ(dma->reg)) {
			GBARaiseIRQ(gba, GBA_IRQ_DMA0 + memory->activeDMA, cyclesLate);
		}
		GBADMAUpdate(gba);
	}
}

void GBADMAUpdate(struct GBA* gba) {
	int i;
	struct GBAMemory* memory = &gba->memory;
	uint32_t currentTime = mTimingCurrentTime(&gba->timing);
	int32_t leastTime = INT_MAX;
	memory->activeDMA = -1;
	for (i = 0; i < 4; ++i) {
		struct GBADMA* dma = &memory->dma[i];
		if (GBADMARegisterIsEnable(dma->reg) && dma->nextCount) {
			int32_t time = dma->when - currentTime;
			if (memory->activeDMA == -1 || time < leastTime) {
				leastTime = time;
				memory->activeDMA = i;
			}
		}
	}

	if (memory->activeDMA >= 0) {
		gba->dmaPC = gba->cpu->gprs[ARM_PC];
		mTimingDeschedule(&gba->timing, &memory->dmaEvent);
		mTimingSchedule(&gba->timing, &memory->dmaEvent, memory->dma[memory->activeDMA].when - currentTime);
	} else {
		gba->cpuBlocked = false;
	}
}

void GBADMAService(struct GBA* gba, int number, struct GBADMA* info) {
	GS_DMA_TIME_START();
	struct GBAMemory* memory = &gba->memory;
	struct ARMCore* cpu = gba->cpu;
	uint32_t width = 2 << GBADMARegisterGetWidth(info->reg);
	uint32_t source = info->nextSource;
	uint32_t dest = info->nextDest;
	uint32_t sourceRegion = source >> BASE_OFFSET;
	uint32_t destRegion = dest >> BASE_OFFSET;
#if defined(__3DS__) && defined(GS_DIAGNOSTICS)
	++gsDmaDestRegionCount[destRegion & 0xF];
	++gsDmaTimingCount[GBADMARegisterGetTiming(info->reg) & 0x3];
	++gsDmaChannelCount[number & 0x3];
#endif
	enum mMemoryAccessSource oldAccess = cpu->memory.accessSource;
	int32_t cycles = 2;
	if (destRegion == GBA_REGION_IWRAM) {
		++gsIwramWriteGen;
	}

	gba->cpuBlocked = true;
	gba->performingDMA = 1 | (number << 1);
	cpu->memory.accessSource = mACCESS_DMA;

	if (info->count == info->nextCount) {
		if (width == 4) {
			cycles += memory->waitstatesNonseq32[sourceRegion] + memory->waitstatesNonseq32[destRegion];
			info->cycles = memory->waitstatesSeq32[sourceRegion] + memory->waitstatesSeq32[destRegion];
		} else {
			if (source >= GBA_BASE_EWRAM) {
				info->latch = cpu->memory.load32(cpu, source, 0);
			}
			cycles += memory->waitstatesNonseq16[sourceRegion] + memory->waitstatesNonseq16[destRegion];
			info->cycles = memory->waitstatesSeq16[sourceRegion] + memory->waitstatesSeq16[destRegion];
		}
	} else {
		cycles += info->cycles;
	}
	info->when += cycles;

	if (width == 4) {
		if (source >= GBA_BASE_EWRAM) {
			info->latch = cpu->memory.load32(cpu, source, 0);
		}
		cpu->memory.store32(cpu, dest, info->latch, 0);
		gba->bus = info->latch;
	} else {
		if (sourceRegion == GBA_REGION_ROM2_EX && (memory->savedata.type == GBA_SAVEDATA_EEPROM || memory->savedata.type == GBA_SAVEDATA_EEPROM512)) {
			info->latch = GBASavedataReadEEPROM(&memory->savedata);
			info->latch |= info->latch << 16;
		} else if (source >= GBA_BASE_EWRAM) {
			info->latch = cpu->memory.load16(cpu, source, 0);
			info->latch |= info->latch << 16;
		}
		if (UNLIKELY(destRegion == GBA_REGION_ROM2_EX)) {
			if (memory->savedata.type == GBA_SAVEDATA_AUTODETECT) {
				mLOG(GBA_MEM, INFO, "Detected EEPROM savegame");
				GBASavedataInitEEPROM(&memory->savedata);
			}
			if (memory->savedata.type == GBA_SAVEDATA_EEPROM512 || memory->savedata.type == GBA_SAVEDATA_EEPROM) {
				GBASavedataWriteEEPROM(&memory->savedata, info->latch, info->nextCount);
			}
		} else {
			cpu->memory.store16(cpu, dest, info->latch >> (8 * (dest & 2)), 0);
		}
		gba->bus = (info->latch & 0xFFFF) | (info->latch << 16);
	}

	info->nextSource += info->sourceOffset;
	info->nextDest += info->destOffset;
	if (UNLIKELY(sourceRegion != info->nextSource >> BASE_OFFSET) || UNLIKELY(destRegion != info->nextDest >> BASE_OFFSET)) {
		// Crossed region boundary
		if (info->nextSource >= GBA_BASE_ROM0 && info->nextSource < GBA_BASE_SRAM) {
			info->sourceOffset = width;
		} else {
			info->sourceOffset = DMA_OFFSET[GBADMARegisterGetSrcControl(info->reg)] * width;
		}

		// Recalculate cached cycles
		if (width == 4) {
			info->cycles = memory->waitstatesSeq32[info->nextSource >> BASE_OFFSET] + memory->waitstatesSeq32[info->nextDest >> BASE_OFFSET];
		} else {
			info->cycles = memory->waitstatesSeq16[info->nextSource >> BASE_OFFSET] + memory->waitstatesSeq16[info->nextDest >> BASE_OFFSET];
		}
	}
	--info->nextCount;

	gba->performingDMA = 0;
	cpu->memory.accessSource = oldAccess;

	int i;
	for (i = 0; i < 4; ++i) {
		struct GBADMA* dma = &memory->dma[i];
		if (GBADMARegisterIsEnable(dma->reg) && dma->nextCount) {
			int32_t time = dma->when - info->when;
			if (time < 0) {
				dma->when = info->when;
			}
		}
	}

	if (!info->nextCount) {
		info->nextCount |= 0x80000000;
		if (sourceRegion < GBA_REGION_ROM0 || destRegion < GBA_REGION_ROM0) {
			info->when += 2;
		}
	}
	GBADMAUpdate(gba);
	GS_DMA_TIME_END();
}

void GBADMARecalculateCycles(struct GBA* gba) {
	int i;
	for (i = 0; i < 4; ++i) {
		struct GBADMA* dma = &gba->memory.dma[i];
		if (!GBADMARegisterIsEnable(dma->reg)) {
			continue;
		}

		uint32_t width = GBADMARegisterGetWidth(dma->reg);
		uint32_t sourceRegion = dma->nextSource >> BASE_OFFSET;
		uint32_t destRegion = dma->nextDest >> BASE_OFFSET;
		if (width) {
			dma->cycles = gba->memory.waitstatesSeq32[sourceRegion] + gba->memory.waitstatesSeq32[destRegion];
		} else {
			dma->cycles = gba->memory.waitstatesSeq16[sourceRegion] + gba->memory.waitstatesSeq16[destRegion];
		}
	}
}

void GBADMASerialize(const struct GBA* gba, struct GBASerializedState* state) {
	int i;
	for (i = 0; i < 4; ++i) {
		STORE_32(gba->memory.dma[i].nextSource, 0, &state->dma[i].nextSource);
		STORE_32(gba->memory.dma[i].nextDest, 0, &state->dma[i].nextDest);
		STORE_32(gba->memory.dma[i].nextCount, 0, &state->dma[i].nextCount);
		STORE_32(gba->memory.dma[i].when, 0, &state->dma[i].when);
		STORE_16(gba->memory.dma[i].count, 0, &state->dmaCountLatch[i]);
	}

	STORE_32(gba->memory.dma[0].latch, 0, &state->dmaTransferRegister);
	STORE_32(gba->memory.dma[1].latch, 0, &state->dmaLatch[0]);
	STORE_32(gba->memory.dma[2].latch, 0, &state->dmaLatch[1]);
	STORE_32(gba->memory.dma[3].latch, 0, &state->dmaLatch[2]);
	STORE_32(gba->dmaPC, 0, &state->dmaBlockPC);
}

void GBADMADeserialize(struct GBA* gba, const struct GBASerializedState* state) {
	uint32_t version;
	LOAD_32(version, 0, &state->versionMagic);

	int i;
	for (i = 0; i < 4; ++i) {
		LOAD_16(gba->memory.dma[i].reg, (GBA_REG_DMA0CNT_HI + i * 12), state->io);
		LOAD_32(gba->memory.dma[i].nextSource, 0, &state->dma[i].nextSource);
		LOAD_32(gba->memory.dma[i].nextDest, 0, &state->dma[i].nextDest);
		LOAD_32(gba->memory.dma[i].nextCount, 0, &state->dma[i].nextCount);
		LOAD_32(gba->memory.dma[i].when, 0, &state->dma[i].when);
		if (version >= GBASavestateMagic + 0xB) {
			LOAD_16(gba->memory.dma[i].count, 0, &state->dmaCountLatch[i]);
		} else {
			gba->memory.dma[i].count = gba->memory.io[(GBA_REG_DMA0CNT_LO + i * (GBA_REG_DMA1CNT_LO - GBA_REG_DMA0CNT_LO)) >> 1];
		}
		if (i == 3) {
			if (!gba->memory.dma[i].count) {
				gba->memory.dma[i].count = 0x10000;
			}
		} else {
			gba->memory.dma[i].count &= 0x3FFF;
			if (!gba->memory.dma[i].count) {
				gba->memory.dma[i].count = 0x4000;
			}
		}

		uint32_t width = 2 << GBADMARegisterGetWidth(gba->memory.dma[i].reg);
		if (gba->memory.dma[i].source >= GBA_BASE_ROM0 && gba->memory.dma[i].source < GBA_BASE_SRAM) {
			gba->memory.dma[i].sourceOffset = width;
		} else {
			gba->memory.dma[i].sourceOffset = DMA_OFFSET[GBADMARegisterGetSrcControl(gba->memory.dma[i].reg)] * width;
		}
		gba->memory.dma[i].destOffset = DMA_OFFSET[GBADMARegisterGetDestControl(gba->memory.dma[i].reg)] * width;
	}
	LOAD_32(gba->memory.dma[0].latch, 0, &state->dmaTransferRegister);
	if (version >= GBASavestateMagic + 0xA) {
		LOAD_32(gba->memory.dma[1].latch, 0, &state->dmaLatch[0]);
		LOAD_32(gba->memory.dma[2].latch, 0, &state->dmaLatch[1]);
		LOAD_32(gba->memory.dma[3].latch, 0, &state->dmaLatch[2]);
	} else {
		gba->memory.dma[1].latch = gba->memory.dma[0].latch;
		gba->memory.dma[2].latch = gba->memory.dma[0].latch;
		gba->memory.dma[3].latch = gba->memory.dma[0].latch;
	}
	LOAD_32(gba->dmaPC, 0, &state->dmaBlockPC);

	GBADMARecalculateCycles(gba);
	GBADMAUpdate(gba);
}
