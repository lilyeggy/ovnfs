package export

import (
	"os"
	"unsafe"

	"golang.org/x/sys/unix"
)

// HostFilePath returns the kernel's path for the opened descriptor, not a
// resolution of its caller-supplied name.
func HostFilePath(f *os.File) (string, error) {
	var p [unix.PathMax]byte
	_, _, err := unix.Syscall(unix.SYS_FCNTL, f.Fd(), unix.F_GETPATH, uintptr(unsafe.Pointer(&p[0])))
	if err != 0 {
		return "", err
	}
	return unix.ByteSliceToString(p[:]), nil
}
