// F1 > Display > V-Sync (runtime/nvn/vulkan/present_rules.h): the mode that runs, for every set a surface can offer.
#include <assert.h>
#include <stdio.h>

#include "nvn/vulkan/present_rules.h"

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
    return 0;
}
