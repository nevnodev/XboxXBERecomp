#pragma once
#include <memory>
#include <mutex>

#include "gpu/state.h"

namespace d3d {

gpu::State& State();
std::recursive_mutex& Lock();
std::mutex& VBlankLock();  // held through each vertical blank's count, event and title callbacks
// a line from the title's code into the XBE_FRAMELOG file while one is being written
void FrameLogNote(const char* text);
// the next frame shown is blended: this much of its image over the last image, and whether the image is a new one
void SetFrameBlend(float weight, bool new_image);
// the layer's own state beside the title's memory (the bound state as drawn, the copy target, the frame surfaces,
// vertex program memory, the push buffer read point): taken and put back with a rewind of the title's memory
// (a game's rollback research), so the two agree after it
struct HostState;
std::shared_ptr<HostState> SaveHostState();
void RestoreHostState(const HostState& s);

}  // namespace d3d
