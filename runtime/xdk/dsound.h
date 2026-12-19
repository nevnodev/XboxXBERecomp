#pragma once
#include <memory>
#include <mutex>

namespace dsound {

// the layer's own state beside the title's memory (its voices: positions, queued stream packets; callbacks still to
// run): taken and put back with a rewind of the title's memory (a game's rollback research), under Lock, which the
// mixer holds while it writes packet results into the title's memory
struct HostState;
std::shared_ptr<HostState> SaveHostState();
void RestoreHostState(const HostState& s);
std::recursive_mutex& Lock();

}  // namespace dsound
