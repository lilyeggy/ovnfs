package shmfs

import (
	"crypto/rand"
	"os"
	"syscall"
	"unsafe"

	"golang.org/x/sys/unix"
)

//go:linkname shmSyscall syscall.syscall
//go:uintptrescapes
func shmSyscall(fn, a1, a2, a3 uintptr) (r1, r2 uintptr, err syscall.Errno)

//go:cgo_import_dynamic libc_shm_open shm_open "/usr/lib/libSystem.B.dylib"
//go:cgo_import_dynamic libc_shm_unlink shm_unlink "/usr/lib/libSystem.B.dylib"

var shmOpenAddr, shmUnlinkAddr uintptr

func backing(_ string, size int, epoch bool) ([]byte, *os.File, error) {
	// Darwin limits shm names to 31 bytes. Use 128 random bits encoded as
	// 26 base32 characters, independent of rand.Text's future length.
	name := "/ovn-" + rand.Text()[:26]
	p, err := unix.BytePtrFromString(name)
	if err != nil {
		return nil, nil, err
	}
	open := func(flags int) (*os.File, error) {
		fd, _, errno := shmSyscall(shmOpenAddr, uintptr(unsafe.Pointer(p)), uintptr(flags), 0600)
		if errno != 0 {
			return nil, errno
		}
		// POSIX shm_open sets FD_CLOEXEC.
		return os.NewFile(fd, name), nil
	}
	rw, err := open(unix.O_RDWR | unix.O_CREAT | unix.O_EXCL)
	if err != nil {
		return nil, nil, err
	}
	shared := rw
	if epoch {
		shared, err = open(unix.O_RDONLY)
	}
	_, _, errno := shmSyscall(shmUnlinkAddr, uintptr(unsafe.Pointer(p)), 0, 0)
	if err != nil || errno != 0 {
		rw.Close()
		if shared != nil && shared != rw {
			shared.Close()
		}
		if errno != 0 {
			err = errno
		}
		return nil, nil, err
	}
	if epoch {
		defer rw.Close()
	}
	if err = rw.Truncate(int64(size)); err != nil {
		shared.Close()
		return nil, nil, err
	}
	mem, err := unix.Mmap(int(rw.Fd()), 0, size, unix.PROT_READ|unix.PROT_WRITE, unix.MAP_SHARED)
	if err != nil {
		shared.Close()
		return nil, nil, err
	}
	return mem, shared, nil
}

func socketPair() ([2]int, error) {
	syscall.ForkLock.RLock()
	defer syscall.ForkLock.RUnlock()
	pair, err := unix.Socketpair(unix.AF_UNIX, unix.SOCK_STREAM, 0)
	if err != nil {
		return pair, err
	}
	for _, fd := range pair {
		unix.CloseOnExec(fd)
		if err = unix.SetNonblock(fd, true); err != nil {
			unix.Close(pair[0])
			unix.Close(pair[1])
			break
		}
	}
	return pair, err
}
func nativeAttr(a *OvnfsAttr, sys any) {
	if st, ok := sys.(*syscall.Stat_t); ok && st != nil {
		a.AtimeNs = st.Atimespec.Nano()
		a.CtimeNs = st.Ctimespec.Nano()
		a.BirthtimeNs = st.Birthtimespec.Nano()
		a.AttrFlags |= 1
		a.BSDFlags = st.Flags
		a.Generation = uint64(st.Gen)
		a.Rdev = uint32(st.Rdev)
		a.Nlink = uint32(st.Nlink)
		a.UID = st.Uid
		a.GID = st.Gid
		a.Blksize = uint32(st.Blksize)
	}
}

const absentAttr = unix.ENOATTR
