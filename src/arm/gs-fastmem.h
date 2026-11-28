/* Single loads/stores from the ARM/Thumb instruction handlers. On 3DS they go
 * through GBAFast* (gba/memory.c), which handles EWRAM/IWRAM inline and falls
 * back to the cpu->memory callbacks for everything else; elsewhere they are
 * the plain callbacks. */
#ifndef GS_FASTMEM_H
#define GS_FASTMEM_H

#if defined(__3DS__) && defined(M_CORE_GBA) && !defined(GS_NO_FASTMEM)
struct ARMCore;
uint32_t GBAFastLoad32(struct ARMCore* cpu, uint32_t address, int* cycleCounter);
uint32_t GBAFastLoad16(struct ARMCore* cpu, uint32_t address, int* cycleCounter);
uint32_t GBAFastLoad8(struct ARMCore* cpu, uint32_t address, int* cycleCounter);
void GBAFastStore32(struct ARMCore* cpu, uint32_t address, int32_t value, int* cycleCounter);
void GBAFastStore16(struct ARMCore* cpu, uint32_t address, int16_t value, int* cycleCounter);
void GBAFastStore8(struct ARMCore* cpu, uint32_t address, int8_t value, int* cycleCounter);
uint32_t GBAFastLoadMultiple(struct ARMCore* cpu, uint32_t address, int mask, enum LSMDirection direction, int* cycleCounter);
uint32_t GBAFastStoreMultiple(struct ARMCore* cpu, uint32_t address, int mask, enum LSMDirection direction, int* cycleCounter);
#define GS_loadMultiple GBAFastLoadMultiple
#define GS_storeMultiple GBAFastStoreMultiple
#define GS_LOAD32 GBAFastLoad32
#define GS_LOAD16 GBAFastLoad16
#define GS_LOAD8 GBAFastLoad8
#define GS_STORE32 GBAFastStore32
#define GS_STORE16 GBAFastStore16
#define GS_STORE8 GBAFastStore8
#else
#define GS_loadMultiple(CPU, ...) (CPU)->memory.loadMultiple(CPU, __VA_ARGS__)
#define GS_storeMultiple(CPU, ...) (CPU)->memory.storeMultiple(CPU, __VA_ARGS__)
#define GS_LOAD32(CPU, ...) (CPU)->memory.load32(CPU, __VA_ARGS__)
#define GS_LOAD16(CPU, ...) (CPU)->memory.load16(CPU, __VA_ARGS__)
#define GS_LOAD8(CPU, ...) (CPU)->memory.load8(CPU, __VA_ARGS__)
#define GS_STORE32(CPU, ...) (CPU)->memory.store32(CPU, __VA_ARGS__)
#define GS_STORE16(CPU, ...) (CPU)->memory.store16(CPU, __VA_ARGS__)
#define GS_STORE8(CPU, ...) (CPU)->memory.store8(CPU, __VA_ARGS__)
#endif

#endif
