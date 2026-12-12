#pragma once
// The PSP FPU traps (crashes the game) on division by zero, invalid operations (NaN) and overflow,
// and on denormal numbers. Real reals are floats on PSP (USE_FLOAT_REALS), so GML math that yields
// inf/NaN would kill the game on hardware; PPSSPP does not emulate these traps.
// FCR31 is per thread: call this at the start of every thread that does float math.
static inline unsigned int pspFpuMakeSafe(void) {
    unsigned int before, fcr;
    __asm__ volatile("cfc1 %0, $31" : "=r"(before));
    fcr = before;
    fcr &= ~(0x1Fu << 7);  // disable all FPU exception traps (inexact, underflow, overflow, div0, invalid)
    fcr &= ~(0x3Fu << 12); // clear pending exception causes
    fcr |= (1u << 24);     // FS: flush denormals to zero instead of trapping
    __asm__ volatile("ctc1 %0, $31" :: "r"(fcr));
    return before;
}
