/* Golden Sun (Spain) ROM addresses in the loaded game. Golden Sun Reloaded 1
 * (AGSI, 16MB) is the same code moved by one fixed offset per stretch of ROM
 * (STATUS.md, 2026-11-02), and so is the English one (USA/Europe, AGSE,
 * 2026-12-08: all the addresses below found by the code around them), so the
 * natives name Spain's addresses through GS_ROM and gsRomSetGame (from
 * GBAReset) sets each stretch's offset. All the offsets are multiples of 4:
 * word alignment, and with it every cycle count, stays as in Spain. Its RAM
 * layout is Spain's too (6625 of the RAM addresses its code names, the same).
 */
#ifndef GS_ROM_H
#define GS_ROM_H

#include <mgba-util/common.h>

#include <string.h>

enum { GS_GAME_OTHER, GS_GAME_SPAIN, GS_GAME_RELOADED1, GS_GAME_ENGLISH };

#define GS_ROM_SEGMENTS 9
extern int gsRomGame;
extern uint32_t gsRomOffset[GS_ROM_SEGMENTS];
// New on every gsRomSetGame (never NULL): the natives' code checks cache
// their result under it, so a reset or another game checks again even if
// its ROM lands at the same host address.
extern const void* gsRomKey;

// Stretches of Spain's ROM with one offset each (the boundaries fall between
// addresses the natives use), gs_particles.c gsRomSetGame. Folds to a
// constant for a constant address.
#define GS_ROM_SEGMENT(A) \
	((A) < 0x08002E00u ? 0 : (A) < 0x08008000u ? 1 : (A) < 0x08015000u ? 2 : (A) < 0x0801D040u ? 3 : \
	 (A) < 0x0801E000u ? 4 : (A) < 0x0801FD00u ? 5 : (A) < 0x08090000u ? 6 : (A) < 0x080CC000u ? 7 : 8)
#define GS_ROM(A) ((uint32_t) (A) + gsRomOffset[GS_ROM_SEGMENT((uint32_t) (A))])

// The game from the cartridge header's code and the ROM size: Golden Sun
// (Spain) AGSS, Reloaded 1, AGSI expanded to 16MB (the Italian original is
// 8MB), or the English one (USA and Europe), AGSE.
static inline int gsRomGameOf(const char* code, size_t romSize) {
	if (!memcmp(code, "AGSS", 4)) {
		return GS_GAME_SPAIN;
	}
	if (!memcmp(code, "AGSE", 4) && romSize == 0x800000) {
		return GS_GAME_ENGLISH;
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
// The English one (USA and Europe, AGFE) too: its RAM layout is Spain's
// (11737 of the RAM addresses its code names, the same; 2026-12-09) and so is
// the sprite table; its code moved, so the natives that check their code stay
// off there.
static inline bool gsRomIsGs2(const char* code, size_t romSize) {
	return !memcmp(code, "AGFS", 4) || (!memcmp(code, "AGFI", 4) && romSize > 0x1000000) ||
	    (!memcmp(code, "AGFE", 4) && romSize == 0x1000000);
}

static inline bool gsRomIsGs2Reloaded(const char* code, size_t romSize) {
	return !memcmp(code, "AGFI", 4) && romSize > 0x1000000;
}

#endif
