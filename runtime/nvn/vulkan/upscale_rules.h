// "The upscaler the player chose has stopped after errors": output_scale.c counts Render scale as 100% at most then, and
// F1 > Upscaling's note says so. No Vulkan headers: tools/test_present.c.
#pragma once
#include "../../settings.h"

typedef struct { unsigned key; bool stopped; } UpStop;
// key: exec.c vk_taa_settings_key, another for every change of the choice. It stays stopped until then: the smaller size
// the cap gives mustn't start it again. DLSS counts only while it is chosen (its flag stays up otherwise), whatever runs
// behind it. fsr_failed: FSR 2 after errors, or the picture and depth of different sizes
static inline bool up_stopped(UpStop *s, unsigned key, int upscaler, int taa, bool dlss_failed, bool fsr_failed) {
    if (s->key != key) s->key = key, s->stopped = false;
    if (((upscaler == UPSCALE_DLSS || taa == TAA_DLAA) && dlss_failed) || fsr_failed) s->stopped = true;
    return s->stopped;
}
