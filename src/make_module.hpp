#pragma once
// Generation of named module facades for installed C/C++ libraries
// (cxx_make_module, experimental). One implementation, also used by
// cxx_execute's "modules" commands.
#include "cxx_execute.hpp"
#include <iosfwd>

namespace cxx::modgen {

// The persistent registry: $XDG_DATA_HOME/cxx_execute/packages, falling
// back to ~/.local/share/cxx_execute/packages.
fs::path packages_root();

// Runs the command line `args` (without the program name). Returns the
// exit status; diagnostics go to err, results to out.
int main(const Strings &args, std::ostream &out, std::ostream &err);

std::string usage();

} // namespace cxx::modgen
