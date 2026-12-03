// (no #pragma once: included at the end of each shim, after host headers)
//
// Host headers #define ENOBUFS and friends to the host's numbers, which
// would turn the kernel's Errno::ENOBUFS into Errno::55. The kernel's own
// names win here.
#undef EPERM
#undef ENOENT
#undef EINTR
#undef EIO
#undef ENOEXEC
#undef E2BIG
#undef EBADF
#undef ECHILD
#undef EAGAIN
#undef ENOMEM
#undef EACCES
#undef EFAULT
#undef ENODEV
#undef ENOTDIR
#undef EISDIR
#undef EINVAL
#undef EMFILE
#undef EFBIG
#undef ESPIPE
#undef EPIPE
#undef ERANGE
#undef EROFS
#undef ENAMETOOLONG
#undef ENOSYS
#undef ELOOP
#undef EOVERFLOW
#undef EMSGSIZE
#undef ENOBUFS
#undef ENETUNREACH
