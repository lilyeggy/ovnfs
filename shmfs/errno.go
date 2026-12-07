//go:build darwin || linux

package shmfs

import (
	"context"
	"errors"
	"os"
	"syscall"

	"github.com/go-git/go-billy/v5"
	"golang.org/x/sys/unix"
)

var linuxErrno = map[syscall.Errno]uint32{
	unix.EPERM: 1, unix.ENOENT: 2, unix.EINTR: 4, unix.EIO: 5, unix.ENXIO: 6, unix.EBADF: 9, unix.EAGAIN: 11, unix.ENOMEM: 12, unix.EACCES: 13, unix.EFAULT: 14, unix.EBUSY: 16, unix.EEXIST: 17, unix.EXDEV: 18, unix.ENODEV: 19, unix.ENOTDIR: 20, unix.EISDIR: 21, unix.EINVAL: 22, unix.ENFILE: 23, unix.EMFILE: 24, unix.ETXTBSY: 26, unix.EFBIG: 27, unix.ENOSPC: 28, unix.ESPIPE: 29, unix.EROFS: 30, unix.EMLINK: 31, unix.ERANGE: 34, unix.EDEADLK: 35, unix.ENAMETOOLONG: 36, unix.ENOLCK: 37, unix.ENOSYS: 38, unix.ENOTEMPTY: 39, unix.ELOOP: 40, absentAttr: 61, unix.EOVERFLOW: 75, unix.EILSEQ: 84, unix.EMSGSIZE: 90, unix.ENOTSUP: 95, unix.ESTALE: 116, unix.EDQUOT: 122, unix.ECANCELED: 125,
}

func errno(err error) uint32 {
	if err == nil {
		return 0
	}
	var n syscall.Errno
	if errors.As(err, &n) {
		if v := linuxErrno[n]; v != 0 {
			return v
		}
	}
	switch {
	case errors.Is(err, context.Canceled):
		return 125
	case errors.Is(err, os.ErrNotExist):
		return 2
	case errors.Is(err, os.ErrPermission):
		return 13
	case errors.Is(err, os.ErrClosed):
		return 116
	case errors.Is(err, os.ErrExist):
		return 17
	case errors.Is(err, os.ErrInvalid):
		return 22
	case errors.Is(err, unix.EOPNOTSUPP), errors.Is(err, errors.ErrUnsupported), errors.Is(err, billy.ErrNotSupported):
		return 95
	}
	return 5
}
