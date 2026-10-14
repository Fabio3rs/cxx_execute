#!/usr/bin/env -S cxx_execute
#include <print>

int main(int argc, char **argv) {
    std::println("Hello from C++!");
    for (int i = 1; i < argc; ++i) {
        std::println("arg: {}", argv[i]);
    }
}
