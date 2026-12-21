// What disc.cpp uses from the runtime's memory and is never set in the launcher: the hook before host file reads
// into guest memory (memory.cpp, f18ddf4), left empty here, so the launcher links without the whole memory map.
#include <cstddef>

namespace mem {
void (*g_host_writes)(void* host, size_t size) = nullptr;
}  // namespace mem
