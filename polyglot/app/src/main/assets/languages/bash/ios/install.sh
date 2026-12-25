# iOS: bash only. ShellCheck is a fixed-address (ET_EXEC) Haskell program, which lxl cannot load, so Check uses
# bash -n; bash-language-server loads WebAssembly modules, and node runs with --jitless on iOS, which has no
# WebAssembly at all, so no language server and no Node.js either.
apt_install bash bash-completion
