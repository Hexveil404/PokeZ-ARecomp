// F1 > Display > V-Sync: the present mode it asks for, and the one that runs on a window that has only some of them.
// No Vulkan headers: tools/test_present.c.
#pragma once
#include "../../settings.h"

enum { PM_IMMEDIATE = 0, PM_MAILBOX = 1, PM_FIFO = 2 };  // (the values of VkPresentModeKHR)

static inline int present_want(int vsync) { return vsync == VSYNC_OFF ? PM_IMMEDIATE : vsync == VSYNC_ON ? PM_FIFO : PM_MAILBOX; }
// offered: a bit (1u << PM_*) for each mode the window's surface has. Off without it: Fast; Fast without it: On, which
// every surface has
static inline int present_pick(unsigned offered, int want) {
    if (want == PM_IMMEDIATE && !(offered >> PM_IMMEDIATE & 1)) want = PM_MAILBOX;
    if (want == PM_MAILBOX && !(offered >> PM_MAILBOX & 1)) want = PM_FIFO;
    return want == PM_IMMEDIATE || want == PM_MAILBOX ? want : PM_FIFO;
}
