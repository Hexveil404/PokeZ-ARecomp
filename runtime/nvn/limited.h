// What the frame rate is limited by, for the FPS counter's second line (limited.c).
#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef enum {
    LIMIT_NONE,     // not known (a load, a menu, a movie, just started)
    LIMIT_FRAMES,   // the frame limit
    LIMIT_VSYNC,
    LIMIT_DISPLAY,  // the display's refresh rate without V-Sync (frame generation keeps to it)
    LIMIT_OUTSIDE,  // a limiter that isn't ours: SteamOS's, the driver's, another program's
    LIMIT_GPU,
    LIMIT_POWER,    // the power limit the CPU and the GPU share (Linux, AMD APUs: as the Steam Deck)
    LIMIT_GPU_POWER,  // the GPU, held back by it
    LIMIT_DRAW,     // the CPU, on the threads that translate and record the game's drawing
    LIMIT_CPU,      // the CPU: nothing else explains it
    LIMIT_BOTH,     // the CPU (drawing) and the GPU, about the same
    LIMIT_SHADERS,  // shaders built while the game waits for them
} Limit;

// One look at the frame rate, shares of the time between two of them (0..1)
typedef struct {
    double fps, target;    // (target: the frame limit now, 0: none)
    bool chosen;           // (fps_target, any frame rate: not the game's own 60 / 30)
    double paced;          // the frame limit's waits
    double shown;          // waits for a window image or in the present: the display's, or a limiter's outside
    double gpu;            // the GPU at work (< 0: no GPU timer)
    double draw;           // the busier one of the render and the recorder thread
    double build;          // pipelines and shaders built, on all threads (not the ones prepared ahead)
    double draws;          // draws a frame
    double longest;        // the longest frame, s
    bool synced;           // V-Sync On: the window shows a frame a refresh at most
    bool held;             // target is below the frame limit that is set: the display's refresh rate
    bool power;            // the chip's power limit was reached
} LimitLook;
Limit limit_of(const LimitLook *l);  // (no state: tools/test_limited.c)

void limited_frame(uint64_t now);  // once a frame, on the presenting thread (pace.c)
Limit limited_by(void);            // any thread; a new answer has to last a second first, LIMIT_NONE is at once
