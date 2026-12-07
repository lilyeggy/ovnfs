package shmfs

import (
	"os"
	"strconv"
	"syscall"

	"golang.org/x/sys/unix"
)

func backing(_ string, size int, epoch bool) (mem []byte, shared *os.File, err error) {
	fd, err := unix.MemfdCreate("ovnfs-shm", unix.MFD_CLOEXEC|unix.MFD_ALLOW_SEALING)
	if err != nil {
		return nil, nil, err
	}
	rw := os.NewFile(uintptr(fd), "ovnfs-shm")
	defer func() {
		if shared != rw {
			rw.Close()
		}
	}()
	if err = rw.Truncate(int64(size)); err != nil {
		return nil, nil, err
	}
	mem, err = unix.Mmap(fd, 0, size, unix.PROT_READ|unix.PROT_WRITE, unix.MAP_SHARED)
	if err != nil {
		return nil, nil, err
	}
	mapped := mem
	defer func() {
		if err != nil {
			unix.Munmap(mapped)
		}
	}()
	seals := unix.F_SEAL_SHRINK | unix.F_SEAL_GROW | unix.F_SEAL_SEAL
	if epoch {
		seals |= unix.F_SEAL_FUTURE_WRITE
	}
	if _, err = unix.FcntlInt(uintptr(fd), unix.F_ADD_SEALS, seals); err != nil {
		return nil, nil, err
	}
	if !epoch {
		return mem, rw, nil
	}
	ro, err := os.Open("/proc/self/fd/" + strconv.Itoa(fd))
	return mem, ro, err
}
func socketPair() ([2]int, error) {
	return unix.Socketpair(unix.AF_UNIX, unix.SOCK_STREAM|unix.SOCK_CLOEXEC|unix.SOCK_NONBLOCK, 0)
}
func nativeAttr(a *OvnfsAttr, sys any) {
	if st, ok := sys.(*syscall.Stat_t); ok && st != nil {
		a.AtimeNs = st.Atim.Nano()
		a.CtimeNs = st.Ctim.Nano()
		a.Rdev = uint32(st.Rdev)
		a.Nlink = uint32(st.Nlink)
		a.UID = st.Uid
		a.GID = st.Gid
		a.Blksize = uint32(st.Blksize)
	}
}

const absentAttr = unix.ENODATA
