/* Compiled for aarch64 Linux: fails to compile if src/linux_abi.h disagrees with the real headers. */
#define _GNU_SOURCE
#include <asm/unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/mman.h>
#include <time.h>
#include <elf.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <stddef.h>
#include <sys/statfs.h>
#include "../src/linux_abi.h"
#define EQ(a, b) _Static_assert((a) == (b), #a " != " #b);
EQ(L_getcwd, __NR_getcwd) EQ(L_dup, __NR_dup) EQ(L_dup3, __NR_dup3) EQ(L_fcntl, __NR_fcntl) EQ(L_ioctl, __NR_ioctl)
EQ(L_mkdirat, __NR_mkdirat) EQ(L_unlinkat, __NR_unlinkat) EQ(L_symlinkat, __NR_symlinkat) EQ(L_linkat, __NR_linkat)
EQ(L_renameat, __NR_renameat) EQ(L_ftruncate, __NR_ftruncate) EQ(L_faccessat, __NR_faccessat) EQ(L_chdir, __NR_chdir)
EQ(L_fchdir, __NR_fchdir) EQ(L_fchmod, __NR_fchmod) EQ(L_fchmodat, __NR_fchmodat) EQ(L_fchownat, __NR_fchownat)
EQ(L_openat, __NR_openat) EQ(L_close, __NR_close) EQ(L_pipe2, __NR_pipe2) EQ(L_getdents64, __NR_getdents64)
EQ(L_lseek, __NR_lseek) EQ(L_read, __NR_read) EQ(L_write, __NR_write) EQ(L_readv, __NR_readv) EQ(L_writev, __NR_writev)
EQ(L_pread64, __NR_pread64) EQ(L_pwrite64, __NR_pwrite64) EQ(L_ppoll, __NR_ppoll) EQ(L_readlinkat, __NR_readlinkat)
EQ(L_newfstatat, __NR_newfstatat) EQ(L_fstat, __NR_fstat) EQ(L_fsync, __NR_fsync) EQ(L_utimensat, __NR_utimensat)
EQ(L_exit, __NR_exit) EQ(L_exit_group, __NR_exit_group) EQ(L_set_tid_address, __NR_set_tid_address)
EQ(L_futex, __NR_futex) EQ(L_set_robust_list, __NR_set_robust_list) EQ(L_nanosleep, __NR_nanosleep)
EQ(L_clock_gettime, __NR_clock_gettime) EQ(L_clock_getres, __NR_clock_getres) EQ(L_clock_nanosleep, __NR_clock_nanosleep)
EQ(L_sched_setaffinity, __NR_sched_setaffinity) EQ(L_sched_getaffinity, __NR_sched_getaffinity)
EQ(L_sched_yield, __NR_sched_yield) EQ(L_kill, __NR_kill) EQ(L_tkill, __NR_tkill) EQ(L_tgkill, __NR_tgkill)
EQ(L_sigaltstack, __NR_sigaltstack) EQ(L_rt_sigaction, __NR_rt_sigaction) EQ(L_rt_sigprocmask, __NR_rt_sigprocmask)
EQ(L_setpriority, __NR_setpriority) EQ(L_getpriority, __NR_getpriority) EQ(L_uname, __NR_uname)
EQ(L_getrlimit, __NR_getrlimit) EQ(L_setrlimit, __NR_setrlimit) EQ(L_getrusage, __NR_getrusage) EQ(L_umask, __NR_umask)
EQ(L_prctl, __NR_prctl) EQ(L_gettimeofday, __NR_gettimeofday) EQ(L_getpid, __NR_getpid) EQ(L_getppid, __NR_getppid)
EQ(L_getuid, __NR_getuid) EQ(L_geteuid, __NR_geteuid) EQ(L_getgid, __NR_getgid) EQ(L_getegid, __NR_getegid)
EQ(L_gettid, __NR_gettid) EQ(L_sysinfo, __NR_sysinfo) EQ(L_brk, __NR_brk) EQ(L_munmap, __NR_munmap)
EQ(L_mremap, __NR_mremap) EQ(L_clone, __NR_clone) EQ(L_execve, __NR_execve) EQ(L_mmap, __NR_mmap)
EQ(L_mprotect, __NR_mprotect) EQ(L_mlock, __NR_mlock) EQ(L_madvise, __NR_madvise) EQ(L_prlimit64, __NR_prlimit64)
EQ(L_renameat2, __NR_renameat2) EQ(L_getrandom, __NR_getrandom) EQ(L_membarrier, __NR_membarrier)
EQ(L_statx, __NR_statx) EQ(L_rseq, __NR_rseq) EQ(L_clone3, __NR_clone3) EQ(L_faccessat2, __NR_faccessat2)
EQ(L_fdatasync, __NR_fdatasync) EQ(L_setpgid, __NR_setpgid) EQ(L_getpgid, __NR_getpgid) EQ(L_getsid, __NR_getsid)
EQ(L_setsid, __NR_setsid) EQ(L_wait4, __NR_wait4) EQ(L_waitid, __NR_waitid) EQ(L_execveat, __NR_execveat)
EQ(L_close_range, __NR_close_range) EQ(L_fadvise64, __NR_fadvise64) EQ(L_socketpair, __NR_socketpair)
EQ(L_flock, __NR_flock) EQ(L_fchown, __NR_fchown) EQ(L_shutdown, __NR_shutdown) EQ(L_sendto, __NR_sendto) EQ(L_recvfrom, __NR_recvfrom)
EQ(L_bind, __NR_bind) EQ(L_listen, __NR_listen) EQ(L_accept, __NR_accept) EQ(L_connect, __NR_connect) EQ(L_getsockname, __NR_getsockname)
EQ(L_getpeername, __NR_getpeername) EQ(L_setsockopt, __NR_setsockopt) EQ(L_getsockopt, __NR_getsockopt) EQ(L_sendmsg, __NR_sendmsg)
EQ(L_recvmsg, __NR_recvmsg) EQ(L_accept4, __NR_accept4) EQ(L_sendmmsg, __NR_sendmmsg)
EQ(LE_PROTONOSUPPORT, EPROTONOSUPPORT) EQ(LE_PROTOTYPE, EPROTOTYPE) EQ(LE_MSGSIZE, EMSGSIZE) EQ(LE_AFNOSUPPORT, EAFNOSUPPORT)
EQ(LE_NOPROTOOPT, ENOPROTOOPT) EQ(LE_CONNABORTED, ECONNABORTED) EQ(LE_NETDOWN, ENETDOWN) EQ(LE_NETRESET, ENETRESET)
EQ(LE_SHUTDOWN, ESHUTDOWN) EQ(LE_HOSTDOWN, EHOSTDOWN) EQ(LE_DESTADDRREQ, EDESTADDRREQ)
EQ(LE_AGAIN, EAGAIN) EQ(LE_DEADLK, EDEADLK) EQ(LE_NAMETOOLONG, ENAMETOOLONG) EQ(LE_NOSYS, ENOSYS)
EQ(LE_NOTEMPTY, ENOTEMPTY) EQ(LE_LOOP, ELOOP) EQ(LE_OVERFLOW, EOVERFLOW) EQ(LE_ILSEQ, EILSEQ) EQ(LE_NOTSOCK, ENOTSOCK)
EQ(LE_OPNOTSUPP, EOPNOTSUPP) EQ(LE_ADDRINUSE, EADDRINUSE) EQ(LE_ADDRNOTAVAIL, EADDRNOTAVAIL)
EQ(LE_NETUNREACH, ENETUNREACH) EQ(LE_CONNRESET, ECONNRESET) EQ(LE_NOBUFS, ENOBUFS) EQ(LE_ISCONN, EISCONN)
EQ(LE_NOTCONN, ENOTCONN) EQ(LE_TIMEDOUT, ETIMEDOUT) EQ(LE_CONNREFUSED, ECONNREFUSED) EQ(LE_HOSTUNREACH, EHOSTUNREACH)
EQ(LE_ALREADY, EALREADY) EQ(LE_INPROGRESS, EINPROGRESS) EQ(LE_NOLCK, ENOLCK) EQ(LE_TXTBSY, ETXTBSY)
EQ(LO_CREAT, O_CREAT) EQ(LO_EXCL, O_EXCL) EQ(LO_NOCTTY, O_NOCTTY) EQ(LO_TRUNC, O_TRUNC) EQ(LO_APPEND, O_APPEND)
EQ(LO_NONBLOCK, O_NONBLOCK) EQ(LO_DIRECTORY, O_DIRECTORY) EQ(LO_NOFOLLOW, O_NOFOLLOW) EQ(LO_CLOEXEC, O_CLOEXEC)
EQ(LO_PATH, O_PATH) EQ(L_AT_FDCWD, AT_FDCWD) EQ(L_AT_SYMLINK_NOFOLLOW, AT_SYMLINK_NOFOLLOW)
EQ(L_AT_REMOVEDIR, AT_REMOVEDIR) EQ(L_AT_EACCESS, AT_EACCESS) EQ(L_AT_EMPTY_PATH, AT_EMPTY_PATH)
EQ(LF_DUPFD_CLOEXEC, F_DUPFD_CLOEXEC) EQ(LF_GETLK, F_GETLK) EQ(LF_SETLK, F_SETLK) EQ(LF_SETLKW, F_SETLKW)
EQ(LMAP_ANONYMOUS, MAP_ANONYMOUS) EQ(LMAP_NORESERVE, MAP_NORESERVE) EQ(LMAP_FIXED_NOREPLACE, MAP_FIXED_NOREPLACE)
EQ(LCLOCK_MONOTONIC_RAW, CLOCK_MONOTONIC_RAW) EQ(LCLOCK_BOOTTIME, CLOCK_BOOTTIME)
EQ(LCLOCK_MONOTONIC_COARSE, CLOCK_MONOTONIC_COARSE) EQ(LCLOCK_REALTIME_COARSE, CLOCK_REALTIME_COARSE)
EQ(LAT_RANDOM, AT_RANDOM) EQ(LAT_EXECFN, AT_EXECFN) EQ(LAT_HWCAP2, AT_HWCAP2) EQ(LAT_SECURE, AT_SECURE)
EQ(LAT_PLATFORM, AT_PLATFORM) EQ(LAT_CLKTCK, AT_CLKTCK)
EQ(sizeof(struct l_stat), sizeof(struct stat)) EQ(offsetof(struct l_stat, size), offsetof(struct stat, st_size))
EQ(offsetof(struct l_stat, blocks), offsetof(struct stat, st_blocks))
EQ(offsetof(struct l_stat, mtime), offsetof(struct stat, st_mtim))
EQ(offsetof(struct l_stat, ctime_ns), offsetof(struct stat, st_ctim.tv_nsec))
EQ(sizeof(struct l_sysinfo), sizeof(struct sysinfo)) EQ(offsetof(struct l_sysinfo, mem_unit), offsetof(struct sysinfo, mem_unit))
EQ(offsetof(struct l_sysinfo, procs), offsetof(struct sysinfo, procs))
EQ(sizeof(struct l_utsname), sizeof(struct utsname))
EQ(L_getxattr, __NR_getxattr) EQ(L_lgetxattr, __NR_lgetxattr) EQ(L_fgetxattr, __NR_fgetxattr)
EQ(L_listxattr, __NR_listxattr) EQ(L_llistxattr, __NR_llistxattr) EQ(L_flistxattr, __NR_flistxattr)
EQ(L_statfs, __NR_statfs) EQ(L_fstatfs, __NR_fstatfs) EQ(L_pselect6, __NR_pselect6) EQ(L_socket, __NR_socket)
EQ(LE_AFNOSUPPORT, EAFNOSUPPORT) EQ(LE_NODATA, ENODATA)
EQ(sizeof(struct l_statfs), sizeof(struct statfs)) EQ(offsetof(struct l_statfs, namelen), offsetof(struct statfs, f_namelen))
int main(void) { return 0; }
