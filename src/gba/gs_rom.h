/* Golden Sun (Spain) ROM addresses in the loaded game. Golden Sun Reloaded 1
 * (AGSI, 16MB) is the same code moved by one fixed offset per stretch of ROM
 * (STATUS.md, 2026-11-02), so the natives name Spain's addresses through
 * GS_ROM and gsRomSetGame (from GBAReset) sets each stretch's offset. All the
 * offsets are multiples of 4: word alignment, and with it every cycle count,
 * stays as in Spain.
 */
#ifndef GS_ROM_H
#define GS_ROM_H

#include <mgba-util/common.h>

#include <string.h>

enum { GS_GAME_OTHER, GS_GAME_SPAIN, GS_GAME_RELOADED1 };

#define GS_ROM_SEGMENTS 7
extern int gsRomGame;
extern uint32_t gsRomOffset[GS_ROM_SEGMENTS];
// New on every gsRomSetGame (never NULL): the natives' code checks cache
// their result under it, so a reset or another game checks again even if
// its ROM lands at the same host address.
extern const void* gsRomKey;

// Stretches of Spain's ROM with one offset each in Reloaded 1: 0, -0x20,
// +0x800, +0xF8C, +0xF6C, -0x4000, -0x3800 (the boundaries fall between
// addresses the natives use). Folds to a constant for a constant address.
#define GS_ROM_SEGMENT(A) \
	((A) < 0x08002E00u ? 0 : (A) < 0x08008000u ? 1 : (A) < 0x08015000u ? 2 : (A) < 0x0801FD00u ? 3 : \
	 (A) < 0x08090000u ? 4 : (A) < 0x080CC000u ? 5 : 6)
#define GS_ROM(A) ((uint32_t) (A) + gsRomOffset[GS_ROM_SEGMENT((uint32_t) (A))])

// The game from the cartridge header's code and the ROM size: Golden Sun
// (Spain) AGSS, or Reloaded 1, AGSI expanded to 16MB (the Italian original
// is 8MB).
static inline int gsRomGameOf(const char* code, size_t romSize) {
	if (!memcmp(code, "AGSS", 4)) {
		return GS_GAME_SPAIN;
	}
	if (!memcmp(code, "AGSI", 4) && romSize > 0x800000) {
		return GS_GAME_RELOADED1;
	}
	return GS_GAME_OTHER;
}

void gsRomSetGame(int game);

// La Edad Perdida: the Spanish original (AGFS) or Golden Sun Reloaded 2, a
// hack of the Italian one (AGFI) expanded past 16MB, with the same field
// sprite table and RAM layout (ROM checked 2026-11-11). The frontend's GS2
// features (minimap, world map, field leader, windows below) take either.
static inline bool gsRomIsGs2(const char* code, size_t romSize) {
	return !memcmp(code, "AGFS", 4) || (!memcmp(code, "AGFI", 4) && romSize > 0x1000000);
}

static inline bool gsRomIsGs2Reloaded(const char* code, size_t romSize) {
	return !memcmp(code, "AGFI", 4) && romSize > 0x1000000;
}

#endif
