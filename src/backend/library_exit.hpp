#pragma once

#include "backend/debug_backend.hpp"
#include "core/cpu_state.hpp"

namespace tashdeb {

// Where to stop a target that is in library code, so that it is back in the program:
// - usually at the return address of the call that left the program. It is on top of the
//   stack, or further up if the library was entered through the Linux lazy binding stub,
//   by a return from a callback, or if the target already is deep inside.
// - at main(), if this is the call with which a Linux program starts its C library.
//   That call never returns, and main() would run unseen.
// - nowhere (to_end) if no caller in the program is left, as after main() returned.
//
// Known limit: what the library does not return from (a C++ exception, longjmp) or calls
// back into (a comparison function) runs unseen until the next stop.
[[nodiscard]] RunRequest find_library_exit(const IDebugBackend& backend,
                                           const RegisterSet& registers);

}  // namespace tashdeb
