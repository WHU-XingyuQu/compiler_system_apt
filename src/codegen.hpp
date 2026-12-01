#pragma once

#include "ast.hpp"

#include <string>

namespace toyc {

// Emit RV64GC / LP64D assembly. All ToyC integer operations remain 32-bit.
std::string generateAssembly(const Program& program, bool optimize);

} // namespace toyc
