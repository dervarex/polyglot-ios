#include <iostream>
#include "greet.hpp"

int main() {
    if (greet("Ada") != "Hello, Ada!") {
        std::cout << "FAIL greet: " << greet("Ada") << '\n';
        return 1;
    }
    std::cout << "ok   greet\n";
}
