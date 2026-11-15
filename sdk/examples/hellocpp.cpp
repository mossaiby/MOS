// C++ on MOS: iostreams, containers, lambdas, exceptions.
#include <iostream>
#include <vector>
#include <string>
#include <algorithm>
#include <stdexcept>

int main() {
    std::vector<std::string> words = {"kernel", "bootloader", "shell", "window"};
    std::sort(words.begin(), words.end());
    std::cout << "Hello from C++ on MOS! Sorted:";
    for (const auto& w : words) std::cout << ' ' << w;
    std::cout << std::endl;
    try {
        throw std::runtime_error("exceptions work");
    } catch (const std::exception& e) {
        std::cout << "caught: " << e.what() << std::endl;
    }
    return 0;
}
