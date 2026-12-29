// F1 > Display > V-Sync (runtime/nvn/vulkan/present_rules.h): the mode that runs, for every set a surface can offer.
#include <assert.h>
#include <stdio.h>

#include "nvn/vulkan/present_rules.h"
#include "nvn/vulkan/upscale_rules.h"

int main(void) {
    int cases = 0;
    assert(present_want(VSYNC_OFF) == PM_IMMEDIATE && present_want(VSYNC_ON) == PM_FIFO && present_want(VSYNC_FAST) == PM_MAILBOX);
    for (unsigned offered = 0; offered < 8; offered++) {
        const int imm = offered >> PM_IMMEDIATE & 1, mail = offered >> PM_MAILBOX & 1;  // (FIFO: every surface has it)
        assert(present_pick(offered, PM_IMMEDIATE) == (imm ? PM_IMMEDIATE : mail ? PM_MAILBOX : PM_FIFO));
        assert(present_pick(offered, PM_MAILBOX) == (mail ? PM_MAILBOX : PM_FIFO));
        assert(present_pick(offered, PM_FIFO) == PM_FIFO);
        assert(present_pick(offered, 3) == PM_FIFO);
        cases += 4;
    }
    printf("%d present mode cases passed\n", cases);
    // the chosen upscaler stopped after errors (upscale_rules.h). DLSS's flag stays up until DLSS is asked again
    UpStop s = {0};
    const int F = UPSCALE_SHARP, D = UPSCALE_DLSS;
    assert(!up_stopped(&s, 1, D, TAA_GAME, false, false));
    assert(up_stopped(&s, 1, D, TAA_GAME, true, false));   // DLSS fails
    assert(!up_stopped(&s, 2, F, TAA_GAME, true, false));  // ... then Off
    assert(up_stopped(&s, 3, D, TAA_GAME, true, false));
    assert(!up_stopped(&s, 4, D, TAA_GAME, false, false));  // ... Render scale changed: another chance
    assert(!up_stopped(&s, 5, F, TAA_XESS, true, false));   // XeSS, still building
    assert(!up_stopped(&s, 5, F, TAA_XESS, true, false));   // ... and ready
    assert(up_stopped(&s, 6, D, TAA_GAME, true, false));
    assert(!up_stopped(&s, 7, F, TAA_GAME, false, false));
    assert(!up_stopped(&s, 8, D, TAA_GAME, false, false));  // DLSS again
    assert(up_stopped(&s, 9, D, TAA_FSR3, true, false));    // FSR Native AA behind it
    assert(up_stopped(&s, 10, F, TAA_DLAA, true, false));   // DLAA
    assert(up_stopped(&s, 11, F, TAA_FSR2, false, true));   // FSR 2 fails
    assert(up_stopped(&s, 11, F, TAA_FSR2, false, false));  // ... the capped size starts its context anew: still stopped
    printf("upscaler stop cases passed\n");
    return 0;
}
