# iOS: the compiler is clang (also as gcc/cc, from the build component: Debian's gcc cannot run under lxl).
# No gdb (it needs ptrace, which lxl does not have).
apt_install make cmake clangd libc6-dev
