#!/usr/bin/env -S cxx_execute
#include <iostream>

int main(int argc, char **argv) {
    std::cout << "Hello from C++!\n";
    for (int i = 1; i < argc; ++i) {
        std::cout << "arg: " << argv[i] << '\n';
    }
}
