/* Linux aarch64 user ABI: the numbers a Linux program uses (test/abi_check.c checks them against the real headers). */
#pragma once
#include <stdint.h>

enum {
    L_getcwd = 17, L_dup = 23, L_dup3 = 24, L_fcntl = 25, L_ioctl = 29, L_mkdirat = 34, L_unlinkat = 35,
    L_symlinkat = 36, L_linkat = 37, L_renameat = 38, L_ftruncate = 46, L_faccessat = 48, L_chdir = 49,
    L_fchdir = 50, L_fchmod = 52, L_fchmodat = 53, L_fchownat = 54, L_openat = 56, L_close = 57, L_pipe2 = 59,
    L_getdents64 = 61, L_lseek = 62, L_read = 63, L_write = 64, L_readv = 65, L_writev = 66, L_pread64 = 67,
    L_pwrite64 = 68, L_ppoll = 73, L_readlinkat = 78, L_newfstatat = 79, L_fstat = 80, L_fsync = 82,
    L_utimensat = 88, L_exit = 93, L_exit_group = 94, L_set_tid_address = 96, L_futex = 98,
    L_set_robust_list = 99, L_nanosleep = 101, L_clock_gettime = 113, L_clock_getres = 114,
    L_clock_nanosleep = 115, L_sched_setaffinity = 122, L_sched_getaffinity = 123, L_sched_yield = 124,
    L_kill = 129, L_tkill = 130, L_tgkill = 131, L_sigaltstack = 132, L_rt_sigaction = 134,
    L_rt_sigprocmask = 135, L_setpriority = 140, L_getpriority = 141, L_uname = 160, L_getrlimit = 163,
    L_setrlimit = 164, L_getrusage = 165, L_umask = 166, L_prctl = 167, L_gettimeofday = 169, L_getpid = 172,
    L_getppid = 173, L_getuid = 174, L_geteuid = 175, L_getgid = 176, L_getegid = 177, L_gettid = 178,
    L_sysinfo = 179, L_brk = 214, L_munmap = 215, L_mremap = 216, L_clone = 220, L_execve = 221, L_mmap = 222,
    L_mprotect = 226, L_mlock = 228, L_madvise = 233, L_prlimit64 = 261, L_renameat2 = 276, L_getrandom = 278,
    L_membarrier = 283, L_statx = 291, L_rseq = 293, L_clone3 = 435, L_faccessat2 = 439,
    L_getxattr = 8, L_lgetxattr = 9, L_fgetxattr = 10, L_listxattr = 11, L_llistxattr = 12, L_flistxattr = 13,
    L_statfs = 43, L_fstatfs = 44, L_pselect6 = 72, L_socket = 198, L_fdatasync = 83, L_setpgid = 154,
    L_getpgid = 155, L_getsid = 156, L_setsid = 157, L_wait4 = 260, L_waitid = 95, L_fadvise64 = 223, L_socketpair = 199, L_shutdown = 210, L_sendto = 206, L_recvfrom = 207,
    L_bind = 200, L_listen = 201, L_accept = 202, L_connect = 203, L_getsockname = 204, L_getpeername = 205,
    L_setsockopt = 208, L_getsockopt = 209, L_sendmsg = 211, L_recvmsg = 212, L_accept4 = 242, L_sendmmsg = 269, L_flock = 32, L_fchown = 55, L_execveat = 281, L_close_range = 436,
};

/* errno */
enum {
    LE_PERM = 1, LE_NOENT = 2, LE_SRCH = 3, LE_INTR = 4, LE_IO = 5, LE_NXIO = 6, LE_2BIG = 7, LE_NOEXEC = 8,
    LE_BADF = 9, LE_CHILD = 10, LE_AGAIN = 11, LE_NOMEM = 12, LE_ACCES = 13, LE_FAULT = 14, LE_BUSY = 16,
    LE_EXIST = 17, LE_XDEV = 18, LE_NODEV = 19, LE_NOTDIR = 20, LE_ISDIR = 21, LE_INVAL = 22, LE_NFILE = 23,
    LE_MFILE = 24, LE_NOTTY = 25, LE_TXTBSY = 26, LE_FBIG = 27, LE_NOSPC = 28, LE_SPIPE = 29, LE_ROFS = 30,
    LE_MLINK = 31, LE_PIPE = 32, LE_DOM = 33, LE_RANGE = 34, LE_DEADLK = 35, LE_NAMETOOLONG = 36,
    LE_NOLCK = 37, LE_NOSYS = 38, LE_NOTEMPTY = 39, LE_LOOP = 40, LE_OVERFLOW = 75, LE_ILSEQ = 84,
    LE_NOTSOCK = 88, LE_OPNOTSUPP = 95, LE_ADDRINUSE = 98, LE_ADDRNOTAVAIL = 99, LE_NETUNREACH = 101,
    LE_CONNRESET = 104, LE_NOBUFS = 105, LE_ISCONN = 106, LE_NOTCONN = 107, LE_TIMEDOUT = 110,
    LE_CONNREFUSED = 111, LE_NOPROTOOPT = 92, LE_CONNABORTED = 103, LE_NETDOWN = 100, LE_NETRESET = 102,
    LE_SHUTDOWN = 108, LE_HOSTDOWN = 112, LE_DESTADDRREQ = 89, LE_HOSTUNREACH = 113, LE_ALREADY = 114, LE_INPROGRESS = 115, LE_AFNOSUPPORT = 97, LE_NODATA = 61,
    LE_PROTONOSUPPORT = 93, LE_PROTOTYPE = 91, LE_MSGSIZE = 90,
};

/* open flags (aarch64) */
enum {
    LO_ACCMODE = 3, LO_CREAT = 0100, LO_EXCL = 0200, LO_NOCTTY = 0400, LO_TRUNC = 01000, LO_APPEND = 02000,
    LO_NONBLOCK = 04000, LO_DIRECTORY = 040000, LO_NOFOLLOW = 0100000, LO_CLOEXEC = 02000000,
    LO_PATH = 010000000,
};
enum { L_AT_FDCWD = -100, L_AT_SYMLINK_NOFOLLOW = 0x100, L_AT_REMOVEDIR = 0x200, L_AT_EACCESS = 0x200,
       L_AT_EMPTY_PATH = 0x1000 };
enum { LF_DUPFD = 0, LF_GETFD = 1, LF_SETFD = 2, LF_GETFL = 3, LF_SETFL = 4, LF_GETLK = 5, LF_SETLK = 6,
       LF_SETLKW = 7, LF_DUPFD_CLOEXEC = 1030 };

/* mmap */
enum { LMAP_SHARED = 1, LMAP_PRIVATE = 2, LMAP_FIXED = 0x10, LMAP_ANONYMOUS = 0x20, LMAP_NORESERVE = 0x4000,
       LMAP_FIXED_NOREPLACE = 0x100000 };

/* clocks */
enum { LCLOCK_REALTIME = 0, LCLOCK_MONOTONIC = 1, LCLOCK_PROCESS_CPUTIME_ID = 2, LCLOCK_THREAD_CPUTIME_ID = 3,
       LCLOCK_MONOTONIC_RAW = 4, LCLOCK_REALTIME_COARSE = 5, LCLOCK_MONOTONIC_COARSE = 6, LCLOCK_BOOTTIME = 7 };

/* auxv */
enum { LAT_NULL = 0, LAT_PHDR = 3, LAT_PHENT = 4, LAT_PHNUM = 5, LAT_PAGESZ = 6, LAT_BASE = 7, LAT_FLAGS = 8,
       LAT_ENTRY = 9, LAT_UID = 11, LAT_EUID = 12, LAT_GID = 13, LAT_EGID = 14, LAT_PLATFORM = 15,
       LAT_HWCAP = 16, LAT_CLKTCK = 17, LAT_SECURE = 23, LAT_RANDOM = 25, LAT_HWCAP2 = 26, LAT_EXECFN = 31 };

/* struct stat as the aarch64 kernel fills it (asm-generic) */
struct l_stat {
    uint64_t dev, ino;
    uint32_t mode, nlink, uid, gid;
    uint64_t rdev, pad1;
    int64_t size;
    int32_t blksize, pad2;
    int64_t blocks;
    int64_t atime; uint64_t atime_ns;
    int64_t mtime; uint64_t mtime_ns;
    int64_t ctime; uint64_t ctime_ns;
    uint32_t unused4, unused5;
};

struct l_utsname { char sysname[65], nodename[65], release[65], version[65], machine[65], domainname[65]; };

struct l_sysinfo {
    int64_t uptime; uint64_t loads[3];
    uint64_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad; uint32_t pad2;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit;
    char f[4];
};

struct l_dirent64 { uint64_t ino; int64_t off; uint16_t reclen; uint8_t type; char name[]; };
struct l_statfs {
    int64_t type, bsize;
    uint64_t blocks, bfree, bavail, files, ffree;
    int32_t fsid[2];
    int64_t namelen, frsize, flags, spare[4];
};

struct l_rlimit { uint64_t cur, max; };
