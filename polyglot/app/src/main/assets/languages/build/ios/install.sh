# iOS: Debian's gcc driver, collect2 and cc1 are fixed-address (ET_EXEC) programs, which lxl cannot load; clang
# and ld.bfd are position-independent. So clang is the C/C++ compiler, also under gcc's names (in /usr/local/bin,
# ahead of /usr/bin), for Makefiles, CMake, cargo build scripts (cc crate) and rustc's linker `cc`.
apt_install clang make pkg-config libc6-dev
for n in cc gcc; do ln -sf /usr/bin/clang "/usr/local/bin/$n"; done
for n in c++ g++; do ln -sf /usr/bin/clang++ "/usr/local/bin/$n"; done
# (clang is not run here: on iOS its code memory is prepared at the next launch, together with what the
# install that needs it brings, e.g. Rust; the check runs it)
