#include <iostream>
#include <string>

std::string greet(const std::string& name) {
    return "Hello from " + name + "!";
}

int main() {
    std::cout << greet("C++") << '\n';
}
