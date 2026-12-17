#include "nexus/version.hpp"

#include <iostream>

int main() {
    std::cout << nexus::format_version_banner() << '\n';
    return 0;
}
