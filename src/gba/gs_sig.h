/* Code signatures for the natives (gs_*.c): the game code a native stands
 * for is checked by a 32-bit signature of it (rotate-and-xor over 16- or
 * 32-bit units: one ARM instruction per unit, cheaper than the memcmp it
 * replaces), so none of that code is copied into the emulator. A different
 * routine at the same address matches by chance once in 2^32. */
#ifndef GS_SIG_H
#define GS_SIG_H

#include <stdint.h>

#define GS_SIG_SEED 0x811C9DC5u

static inline uint32_t gsSigStep(uint32_t h, uint32_t v) {
	return v ^ ((h << 5) | (h >> 27));
}

static inline uint32_t gsSig16(const void* p, int n) {
	const uint16_t* q = (const uint16_t*) p;
	uint32_t h = GS_SIG_SEED;
	int i;
	for (i = 0; i < n; ++i) {
		h = gsSigStep(h, q[i]);
	}
	return h;
}

static inline uint32_t gsSig32(const void* p, int n) {
	const uint32_t* q = (const uint32_t*) p;
	uint32_t h = GS_SIG_SEED;
	int i;
	for (i = 0; i < n; ++i) {
		h = gsSigStep(h, q[i]);
	}
	return h;
}

// A lossy 16-bit hint of one instruction, for quick opcode checks before the
// whole signature (it can't give the instruction back).
static inline uint16_t gsHint16(uint32_t w) {
	return (uint16_t) ((w * 2654435761u) >> 16);
}

#endif
