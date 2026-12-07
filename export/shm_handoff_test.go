//go:build !windows

package export_test

import (
	"errors"
	"os"
	"testing"

	"golang.org/x/sys/unix"
)

func TestSHMWriteOnlyHandoff(t *testing.T) {
	stack := newStack(t, map[string]string{"dest": "source"})
	stack.create(t, "co")
	shm := stack.export.SHM()
	h, err := shm.OpenFile("co/dest", os.O_WRONLY, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer h.Close()
	if _, _, _, _, _, err := shm.OpenMmapBacking(h, "co/dest", false); !errors.Is(err, unix.EACCES) {
		t.Fatalf("read handoff: %v", err)
	}
	fd, _, _, _, lease, err := shm.OpenMmapBacking(h, "co/dest", true)
	if err != nil {
		t.Fatal(err)
	}
	defer fd.Close()
	if !lease {
		t.Fatal("missing write lease")
	}
	if _, err := fd.WriteAt([]byte("x"), 0); err != nil {
		t.Fatal(err)
	}
	if _, err := fd.ReadAt(make([]byte, 1), 0); !errors.Is(err, unix.EBADF) {
		t.Fatalf("read on write-only handoff: %v", err)
	}
	if mem, err := unix.Mmap(int(fd.Fd()), 0, 1, unix.PROT_WRITE, unix.MAP_SHARED); err == nil {
		unix.Munmap(mem)
		t.Fatal("shared writable mapping accepted write-only handoff")
	}
}
