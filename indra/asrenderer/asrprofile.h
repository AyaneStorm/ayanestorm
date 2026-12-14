// AyaneStorm new renderer: Tracy hooks, empty unless the viewer is built with USE_TRACY.
// Include from .cpp/.mm files only.
#pragma once

#if defined(TRACY_ENABLE)
#include "tracy/Tracy.hpp"
// A CPU zone named by a string literal, to the end of the scope.
#define ASR_PROFILE_ZONE(name) ZoneScopedN(name)
// A GPU time in milliseconds, one plot per name. The name must be a string that lives as
// long as the program (pass names are literals).
#define ASR_PROFILE_GPU_MS(name, ms) TracyPlot(name, double(ms))
// A secondary frame set (its own frame times in Tracy) and a thread's name.
#define ASR_PROFILE_FRAME(name) FrameMarkNamed(name)
#define ASR_PROFILE_THREAD(name) tracy::SetThreadName(name)
#else
#define ASR_PROFILE_ZONE(name)
#define ASR_PROFILE_GPU_MS(name, ms) ((void)0)
#define ASR_PROFILE_FRAME(name) ((void)0)
#define ASR_PROFILE_THREAD(name) ((void)0)
#endif
