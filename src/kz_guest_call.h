#pragma once

#include "ps2_runtime.h"
#include "ps2_cg_dsp.h"

// Hooks that work after the function they wrap (PS2Runtime::replaceFunction) must finish it first. The function map
// splits many guest functions at inner labels, and a part that runs on into the next one returns with a marked tail
// jump (ps2DspTail: ctx->pc = target | 1) that the call site follows. To a wrapper this looks like a guest yield.
// Call this right after the original: it runs the remaining parts the way the call site would.
//   entry = the hooked address, ra = $ra on entry.
// Returns true when the guest function has returned to ra. false: it yielded or left non-locally; the wrapper must return
// at once, and the rest finishes in guest code without it.
inline bool kzFinishGuestCall(uint8_t *rdram, R5900Context *ctx, PS2Runtime *rt, uint32_t entry, uint32_t ra)
{
    if (!g_ps2GuestUnwinding && ctx->pc == ra)
        return true;
    return ps2DspAfterCallSlow(rdram, ctx, rt, entry, ra);
}
