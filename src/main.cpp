#include "cxx_execute.hpp"
#include <iostream>
int main(int argc, char **argv) {
    try {
        return cxx::run(argc, argv);
    } catch (const cxx::Error &e) {
        std::cerr << "cxx_execute: " << e.what() << '\n';
        return e.code;
    } catch (const std::exception &e) {
        std::cerr << "cxx_execute: " << e.what() << '\n';
        return 1;
    }
}
