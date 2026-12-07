//go:build !windows

package export_test

import (
	"context"
	"errors"
	"io"
	"os"
	"path/filepath"
	"slices"
	"syscall"
	"testing"

	"github.com/stencil-hq/ovnfs/checkout"
	exportfs "github.com/stencil-hq/ovnfs/export"
	"github.com/stencil-hq/ovnfs/overlay"
)

func TestSHMObserversAndAdmission(t *testing.T) {
	stack := newStack(t, map[string]string{"a": "source"})
	stack.create(t, "co")
	e, shm := stack.export, stack.export.SHM()
	var primary, extra int
	e.OnRecall(func(exportfs.Recall) { primary++ })
	cancel := e.AddRecall(func(exportfs.Recall) { extra++ })
	e.Recall(shm.ID("co/a"), "co/a")
	e.OnRecall(nil)
	e.Recall(shm.ID("co/a"), "co/a")
	cancel()
	e.Recall(shm.ID("co/a"), "co/a")
	if primary != 1 || extra != 2 {
		t.Fatalf("recall counts %d/%d", primary, extra)
	}
	var calls []string
	slot, life, ok := shm.SlotOf("co")
	if !ok {
		t.Fatal("checkout not found")
	}
	stop := e.OnMutate(func(s uint16, p string, kind exportfs.Mutation) {
		if s != slot {
			t.Errorf("mutation slot %d, want %d", s, slot)
		}
		if kind != exportfs.MutateData {
			p += "/"
		}
		calls = append(calls, p)
	})
	f, err := e.NFS().OpenFile("/co/a", os.O_RDWR, 0)
	if err != nil {
		t.Fatal(err)
	}
	defer f.Close()
	if _, err := f.(io.WriterAt).WriteAt([]byte("new"), 0); err != nil {
		t.Fatal(err)
	}
	if err := shm.RenameNoReplace("co/a", "co/b"); err != nil {
		t.Fatal(err)
	}
	if err := f.Truncate(3); err != nil {
		t.Fatal(err)
	}
	stop()
	if err := e.SMB().Chmod("co/b", 0o600); err != nil {
		t.Fatal(err)
	}
	if want := []string{"co/a", "co/a", "co/a/", "co/b/", "co/b"}; !slices.Equal(calls, want) {
		t.Fatalf("mutations %v, want %v", calls, want)
	}
	var nfsDrained, shmDrained int
	stack.reg.SetWriteBarrier(func(context.Context) (func(), error) { nfsDrained++; return func() {}, nil })
	defer stack.reg.SetWriteBarrier(nil)
	unregister := shm.SetWriteBarrier(func(context.Context) (func(), error) { shmDrained++; return func() {}, nil })
	defer unregister()
	info, id, sl, lf, err := shm.Lookup("co/b", false)
	if err != nil || id == 0 || info.Size() != 3 || sl != slot || lf != life || shmDrained != 0 || nfsDrained != 1 {
		t.Fatalf("SHM lookup %v %d %d/%d %v; drains %d/%d", info, id, sl, lf, err, nfsDrained, shmDrained)
	}
	if _, err := e.NFS().Lstat("co/b"); err != nil || shmDrained != 1 || nfsDrained != 1 {
		t.Fatalf("NFS drains %d/%d: %v", nfsDrained, shmDrained, err)
	}
}

func TestSHMGuardedDonorUsesCapturedReader(t *testing.T) {
	stack := newStack(t, map[string]string{"source": "captured bytes"})
	stack.create(t, "co")
	shm := stack.export.SHM()
	h, err := shm.Open("co/source")
	if err != nil {
		t.Fatal(err)
	}
	defer h.Close()
	if fd, _, _, _, _, err := shm.OpenMmapBacking(h, "co/source", false); fd != nil || !errors.Is(err, overlay.ErrNeedMaterialize) {
		t.Fatalf("guarded donor returned %v, %v", fd, err)
	}
	if err := os.WriteFile(stack.lower+"/source", []byte("changed"), 0o644); err != nil {
		t.Fatal(err)
	}
	data, err := io.ReadAll(h)
	if err != nil || string(data) != "captured bytes" {
		t.Fatalf("materialization reader = %q, %v", data, err)
	}
}

func TestSHMSyncDirPublishesRenamedMemoryFile(t *testing.T) {
	stack := newStack(t, map[string]string{"dir/unchanged": "source"})
	stack.create(t, "co")
	shm := stack.export.SHM()
	h, err := shm.Create("co/temp")
	if err != nil {
		t.Fatal(err)
	}
	if _, err := h.Write([]byte("renamed")); err != nil {
		t.Fatal(err)
	}
	if err := h.Close(); err != nil {
		t.Fatal(err)
	}
	if err := shm.Rename("co/temp", "co/dir/dest"); err != nil {
		t.Fatal(err)
	}
	if err := shm.SyncFile("co/dir", shm.ID("co/dir"), nil); err != nil {
		t.Fatal(err)
	}
	var s checkout.Session
	if err := stack.reg.Enter("co", &s); err != nil {
		t.Fatal(err)
	}
	defer s.Done()
	data, err := os.ReadFile(filepath.Join(s.FS.Upper(), "dir", "dest"))
	if err != nil || string(data) != "renamed" {
		t.Fatalf("fsynced directory on disk = %q, %v", data, err)
	}
}

func TestSHMFileHandoffs(t *testing.T) {
	stack := newStack(t, map[string]string{"existing": "source"})
	stack.create(t, "co")
	shm := stack.export.SHM()
	if err := shm.Mkdir("co/dir", 0o755); err != nil {
		t.Fatal(err)
	}
	if err := shm.Mkdir("co/dir", 0o755); !errors.Is(err, syscall.EEXIST) {
		t.Fatalf("duplicate mkdir = %v", err)
	}
	if err := shm.Mkdir("co/missing/child", 0o755); !errors.Is(err, os.ErrNotExist) {
		t.Fatalf("mkdir absent parent = %v", err)
	}
	if err := shm.RenameNoReplace("co/dir", "co/existing"); !errors.Is(err, syscall.EEXIST) {
		t.Fatalf("no-replace = %v", err)
	}
	h, err := shm.OpenFile("co/dir/program", os.O_RDWR|os.O_CREATE, 0o755)
	if err != nil {
		t.Fatal(err)
	}
	defer h.Close()
	if _, err := h.Write([]byte("program")); err != nil {
		t.Fatal(err)
	}
	id := shm.ID("co/dir/program")
	if err := shm.Rename("co/dir/program", "co/dir/moved"); err != nil {
		t.Fatal(err)
	}
	fd, rel, co, slot, rw, err := shm.OpenMmapBacking(h, "co/existing", true)
	if err != nil {
		t.Fatal(err)
	}
	defer fd.Close()
	if rel != "dir/moved" || co != "co" || slot == 0 || !rw {
		t.Fatalf("mmap name %s/%s slot=%d writable=%v", co, rel, slot, rw)
	}
	if _, err := fd.WriteAt([]byte("!"), 7); err != nil {
		t.Fatal(err)
	}
	shm.RefreshUpperStat(co, rel)
	if err := shm.SyncFile("co/dir/moved", id, h); err != nil {
		t.Fatal(err)
	}
	list, sl, _, err := shm.ReadDirBulk("co/dir")
	if err != nil || len(list) != 1 || list[0].Name() != "moved" || list[0].Size() != 8 || sl != slot {
		t.Fatalf("bulk listing %v slot=%d %v", list, sl, err)
	}
	p, host, _, err := shm.ResolveExecPath("co/dir/moved")
	if err != nil || !host || p != fd.Name() {
		t.Fatalf("exec path %q %v %v", p, host, err)
	}
	ro, err := shm.Open("co/dir/moved")
	if err != nil {
		t.Fatal(err)
	}
	defer ro.Close()
	if _, _, _, _, _, err := shm.OpenMmapBacking(ro, "co/dir/moved", true); !errors.Is(err, syscall.EACCES) {
		t.Fatalf("writable mapping on read-only OFD = %v", err)
	}
}
