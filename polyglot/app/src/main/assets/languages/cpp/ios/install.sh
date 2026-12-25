# iOS: the compiler is clang++ (also as g++/c++, from the build component: Debian's g++ cannot run under lxl).
# No gdb (it needs ptrace, which lxl does not have).
apt_install make cmake clangd libstdc++-14-dev
