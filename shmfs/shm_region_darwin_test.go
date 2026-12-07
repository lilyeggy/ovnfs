package shmfs

import (
	"os"
	"testing"
	"unsafe"

	"golang.org/x/sys/unix"
)

func TestDarwinRegionHandoff(t *testing.T) {
	for _, epoch := range []bool{false, true} {
		size := os.Getpagesize()
		mem, fd, err := backing("", size, epoch)
		if err != nil {
			t.Fatal(err)
		}
		defer fd.Close()
		defer unix.Munmap(mem)
		p, err := unix.BytePtrFromString(fd.Name())
		if err != nil {
			t.Fatal(err)
		}
		reopened, _, errno := shmSyscall(shmOpenAddr, uintptr(unsafe.Pointer(p)), unix.O_RDONLY, 0)
		if errno == 0 {
			unix.Close(int(reopened))
		}
		if errno != unix.ENOENT {
			t.Fatalf("reopen after unlink: %v", errno)
		}
		if err := fd.Truncate(int64(size * 2)); err == nil {
			t.Fatal("resized shared object")
		}
		view, err := unix.Mmap(int(fd.Fd()), 0, size, unix.PROT_READ, unix.MAP_SHARED)
		if err != nil {
			t.Fatal(err)
		}
		defer unix.Munmap(view)
		mem[0] = 77
		if view[0] != 77 {
			t.Fatal("reader did not observe write")
		}
		rw, err := unix.Mmap(int(fd.Fd()), 0, size, unix.PROT_READ|unix.PROT_WRITE, unix.MAP_SHARED)
		if err == nil {
			defer unix.Munmap(rw)
		}
		if epoch && err == nil || !epoch && err != nil {
			t.Fatalf("epoch=%v: writable mapping: %v", epoch, err)
		}
	}
}
