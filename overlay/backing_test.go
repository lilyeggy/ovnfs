package overlay

import (
	"errors"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"syscall"
	"testing"
)

func TestMappedBackingCopyUpAndSpill(t *testing.T) {
	bottom := dirBottom{tree(t, map[string]string{"src/tool": "lower"})}
	must(t, os.Chmod(filepath.Join(bottom.dir, "src/tool"), 0o755))
	f, err := New(t.TempDir(), nil, bottom, NewMemory(1<<20, 1<<18, 0))
	must(t, err)
	must(t, f.Symlink("src", "d"))
	must(t, f.Symlink("d/tool", "run"))
	fd, host, upper, err := f.SpillAndOpenHost("run", false)
	must(t, err)
	wantHost := filepath.Join(bottom.dir, "src/tool")
	if host != wantHost || upper {
		t.Fatalf("lower backing = %q upper=%v", host, upper)
	}
	if _, err := fd.WriteAt([]byte("x"), 0); err == nil {
		t.Fatal("read-only handoff allowed write")
	}
	must(t, fd.Close())
	h, err := f.OpenFile("src/tool", os.O_RDWR, 0)
	must(t, err)
	defer h.Close()
	fd, host, upper, err = f.SpillAndOpenHost("d/tool", true)
	must(t, err)
	defer fd.Close()
	if host != filepath.Join(f.Upper(), "src/tool") || !upper {
		t.Fatalf("writable backing = %q upper=%v", host, upper)
	}
	_, err = fd.WriteAt([]byte("spilled"), 0)
	must(t, err)
	must(t, f.RefreshUpperStat("src/tool"))
	info, err := f.Lstat("src/tool")
	must(t, err)
	if info.Size() != 7 {
		t.Fatalf("refreshed size = %d", info.Size())
	}
	if n := hardLinks(info); n != 1 {
		t.Fatalf("private pin changed visible hard-link count to %d", n)
	}
	buf := make([]byte, 7)
	_, err = h.ReadAt(buf, 0)
	must(t, err)
	if string(buf) != "spilled" {
		t.Fatalf("retained reader = %q", buf)
	}
	data, err := os.ReadFile(wantHost)
	must(t, err)
	if string(data) != "lower" {
		t.Fatalf("modified donor: %q", data)
	}
	if runtime.GOOS != "windows" {
		p, ok, mode, err := f.HostExecPath("run")
		if err != nil || !ok || p != host || mode.Perm() != 0o755 {
			t.Fatalf("exec = %q %v %v %v", p, ok, mode, err)
		}
		must(t, f.Chmod("src/tool", 0o600))
		if _, _, _, err := f.HostExecPath("run"); !errors.Is(err, syscall.EACCES) {
			t.Fatalf("non-executable = %v", err)
		}
	}
	must(t, f.Symlink("cycle", "cycle"))
	if _, _, _, err := f.HostExecPath("cycle"); !errors.Is(err, syscall.ELOOP) {
		t.Fatalf("cycle = %v", err)
	}
}

func TestMappedBackingUnlinkedBeforeFreeze(t *testing.T) {
	if !queueHost {
		t.Skip("SHM writable mappings are Unix-only")
	}
	f, err := New(t.TempDir(), nil, nil, nil)
	must(t, err)
	h, err := f.Create("old")
	must(t, err)
	must(t, h.Close())
	fd, _, _, err := f.SpillAndOpenHost("old", true)
	must(t, err)
	defer fd.Close()
	must(t, f.Remove("old"))
	h, err = f.Create("old")
	must(t, err)
	must(t, h.Close())
	must(t, f.Flush())
	// Losing the last visible name must release the private link, even while
	// the otherwise-unlinked inode stays open in another process.
	info, err := fd.Stat()
	must(t, err)
	if n := hardLinks(info); n != 0 {
		t.Fatalf("unlinked backing retained %d names", n)
	}
	paths, err := f.StageMappedFiles("")
	must(t, err)
	if len(paths) != 0 {
		t.Fatalf("staging picked up a replacement inode: %v", paths)
	}
}

func TestMappedBackingStoredLayer(t *testing.T) {
	sf := newStoredFixture(t)
	must(t, sf.layer.Store(sf.ids, "tree", sf.blobs))
	f, err := New(t.TempDir(), []*Layer{sf.layer}, sf.bottom, nil)
	must(t, err)
	// Both entries are frozen, but only the raw layer inode is itself the
	// bytes an OFD reads. A stored blob need not be a raw regular file.
	for _, tc := range []struct {
		name, donor string
	}{{"src/run.sh", ""}, {"keep.log", filepath.Join(sf.dir, "keep.log")}} {
		h, err := f.Open(tc.name)
		must(t, err)
		var got string
		InspectReadDonor(h, func(fd *os.File, _ os.FileInfo) func() {
			got = fd.Name()
			return nil
		})
		must(t, h.Close())
		if got != tc.donor {
			t.Fatalf("read route for %s: %q, want %q", tc.name, got, tc.donor)
		}
	}
	fd, _, upper, err := f.SpillAndOpenHost("src/run.sh", false)
	if !errors.Is(err, ErrNeedMaterialize) || fd != nil || upper {
		t.Fatalf("packed mapping = %v %v %v", fd, upper, err)
	}
	if runtime.GOOS != "windows" {
		p, ok, mode, err := f.HostExecPath("src/run.sh")
		if err != nil || ok || p != "" || mode.Perm()&0o111 == 0 {
			t.Fatalf("packed exec = %q %v %v %v", p, ok, mode, err)
		}
	}
	fd, p, upper, err := f.SpillAndOpenHost("keep.log", false)
	must(t, err)
	defer fd.Close()
	data, err := io.ReadAll(fd)
	must(t, err)
	if string(data) != "raw" || upper || p != filepath.Join(sf.dir, "keep.log") {
		t.Fatalf("raw mapping = %q %q %v", data, p, upper)
	}
}
