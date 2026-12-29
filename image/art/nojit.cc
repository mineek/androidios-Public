// libart without the compiler: there is no JIT on iOS.
#include <ostream>
#include "intrinsics_enum.h"
#include "jit_create.h"
namespace art HIDDEN {
namespace jit { JitCompilerInterface* jit_create() { return nullptr; } }
std::ostream& operator<<(std::ostream& os, const Intrinsics& intrinsic) { return os << static_cast<uint32_t>(intrinsic); }
}
