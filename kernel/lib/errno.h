/* Copyright (C) 2026 Ahmed Gheith and contributors.
 *
 * Use restricted to classroom projects.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY
 * SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN ACTION
 * OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF OR IN
 * CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#pragma once

#include <cstdint>

// Linux's error numbers, negated: what a failing system call returns (libc
// turns -e into -1 and errno = e).
namespace Errno {
constexpr int64_t EPERM = -1;
constexpr int64_t ENOENT = -2;
constexpr int64_t EINTR = -4;
constexpr int64_t EIO = -5;
constexpr int64_t ENOEXEC = -8;
constexpr int64_t E2BIG = -7;
constexpr int64_t EBADF = -9;
constexpr int64_t ECHILD = -10;
constexpr int64_t EAGAIN = -11;
constexpr int64_t ENOMEM = -12;
constexpr int64_t EACCES = -13;
constexpr int64_t EFAULT = -14;
constexpr int64_t ENODEV = -19;
constexpr int64_t ENOTDIR = -20;
constexpr int64_t EISDIR = -21;
constexpr int64_t EINVAL = -22;
constexpr int64_t EMFILE = -24;
constexpr int64_t EFBIG = -27;
constexpr int64_t ESPIPE = -29;
constexpr int64_t EPIPE = -32;
constexpr int64_t ERANGE = -34;
constexpr int64_t EROFS = -30;
constexpr int64_t ENAMETOOLONG = -36;
constexpr int64_t ENOSYS = -38;
constexpr int64_t ELOOP = -40;
constexpr int64_t EOVERFLOW = -75;
// networking (net/)
constexpr int64_t EMSGSIZE = -90;
constexpr int64_t ENOBUFS = -105;
constexpr int64_t ENETUNREACH = -101;
} // namespace Errno
