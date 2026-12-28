// F1 > Frame limit's steps (menu.mm), and the display's own rate where no step is within 1 of it: that rate is Ultra's
// recommended limit (settings.c). tools/test_video_recommend.py
#pragma once

#define FRAME_RATE_STEPS 15  // the most

static const int frame_rate_fixed[] = {30, 40, 45, 50, 60, 72, 75, 90, 100, 120, 144, 165, 240, 1000};  // (1000: "Uncapped")
#define FRAME_RATES_FIXED ((int)(sizeof frame_rate_fixed / sizeof frame_rate_fixed[0]))

// The limit that goes with a display of hz: the step within 1 of it (a 143 Hz display: 144), else hz itself
static inline int frame_rate_own(int hz) {
    if (hz > 998) hz = 998;  // (1000 is Uncapped)
    for (int i = 0; i < FRAME_RATES_FIXED; i++)
        if (frame_rate_fixed[i] >= hz - 1 && frame_rate_fixed[i] <= hz + 1) return frame_rate_fixed[i];
    return hz;
}

// hz: the display's refresh rate (0: not known)
static inline int frame_rate_steps(int hz, int *steps) {
    if (hz > 998) hz = 998;
    int own = hz >= 60 && frame_rate_own(hz) == hz, n = 0;
    for (int i = 0; i < FRAME_RATES_FIXED; i++) {
        if (own && frame_rate_fixed[i] >= hz) {
            if (frame_rate_fixed[i] > hz) steps[n++] = hz;
            own = 0;
        }
        steps[n++] = frame_rate_fixed[i];
    }
    return n;
}
