// cxx_make_module: experimental generator of named module facades for
// installed C/C++ libraries (see make_module.hpp).
#include "make_module.hpp"
#include <iostream>

int main(int argc, char **argv) {
    cxx::install_signals();
    cxx::Strings args(argv + 1, argv + argc);
    try {
        return cxx::modgen::main(args, std::cout, std::cerr);
    } catch (const std::exception &e) {
        std::cerr << "cxx_make_module: " << e.what() << '\n';
        return 1;
    }
}
