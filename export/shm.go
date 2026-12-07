package export

import (
	"context"
	"errors"
	"os"
	"path"
	"syscall"
	"time"

	"github.com/go-git/go-billy/v5"
	"github.com/stencil-hq/ovnfs/checkout"
	"github.com/stencil-hq/ovnfs/internal/durable"
	"github.com/stencil-hq/ovnfs/overlay"
)

// SHMBackend serves shared-memory clients on the ordinary export namespace.
type SHMBackend struct{ *Nodes }

// SHM returns a frontend that drains other writers, never its own write queue.
func (e *Export) SHM() *SHMBackend {
	rt := &Router{routerState: e.rt.routerState, barrierOwner: "shm", writeRecalls: e.fs.recalls}
	fs := &nodeFS{Filesystem: rt, Change: rt, rt: rt, recalls: e.fs.recalls}
	return &SHMBackend{&Nodes{nodeFS: fs, volume: e.volume}}
}

// Mkdir atomically creates one directory under an existing parent.
func (b *SHMBackend) Mkdir(name string, mode os.FileMode) error { return b.rt.Mkdir(name, mode) }

// RenameNoReplace moves from without overwriting any destination entry.
func (b *SHMBackend) RenameNoReplace(from, to string) error {
	b.recall(from)
	return b.rt.RenameNoReplace(from, to)
}

// SetNativeAttrs updates Darwin birth time and BSD flags, returning ENOTSUP on other hosts.
func (b *SHMBackend) SetNativeAttrs(p string, follow bool, birthtime *time.Time, flags *uint32) error {
	b.recall(p)
	return b.rt.mutate("setattrlist", p, func(f *overlay.FS, rel string) error {
		return f.SetNativeAttrs(rel, follow, birthtime, flags)
	})
}

// Lookup returns attributes and their file ID, slot and life from one generation.
func (b *SHMBackend) Lookup(name string, follow bool) (os.FileInfo, uint64, uint16, uint32, error) {
	info, fid, slot, life, err := b.rt.lookupInfo(name, follow)
	if err == nil && !follow {
		info = b.linked(name, info)
	}
	return info, fid, slot, life, err
}

// ReadDirBulk lists visible children with the directory's pinned slot and life.
func (b *SHMBackend) ReadDirBulk(name string) ([]os.FileInfo, uint16, uint32, error) {
	co, p := splitRouterPath(name)
	if co == "" {
		infos, err := b.ReadDir(name)
		return infos, 0, 0, err
	}
	if marker(co, p) {
		return nil, 0, 0, syscall.ENOTDIR
	}
	var s checkout.Session
	if err := b.rt.enter(co, "readdir", name, &s); err != nil {
		return nil, 0, 0, err
	}
	defer s.Done()
	slot, life := s.Slot()
	infos, err := s.FS.ReadDir(p)
	if err != nil {
		return nil, slot, life, err
	}
	return b.visibleEntries(name, infos), slot, life, nil
}

// SlotOf returns the slot and life of a registered checkout.
func (b *SHMBackend) SlotOf(co string) (uint16, uint32, bool) { return b.rt.reg.Slot(co) }

// SyncFile makes the current backing of id durable without copying up a frozen writer.
func (b *SHMBackend) SyncFile(p string, id uint64, f billy.File) error {
	if id == rootID && f == nil {
		return durable.Dir(b.volume)
	}
	return b.rt.syncFile(p, id, f, nil)
}

func (r *Router) syncFile(p string, id uint64, f billy.File, valid func(life uint32) bool) error {
	slot, entry := splitFileID(id)
	if slot == 0 {
		switch id {
		case rootID:
			return syscall.EISDIR
		case markerID:
			return nil
		default:
			return syscall.ESTALE
		}
	}
	rf, _ := f.(*routerFile)
	if rf != nil {
		rf.mu.Lock()
		defer rf.mu.Unlock()
		if rf.closed || rf.life.retired.Load() || rf.identity != entry {
			return syscall.ESTALE
		}
	}
	var s checkout.Session
	co, life, err := r.reg.EnterSlotExcluding(r.barrierOwner, slot, &s)
	if err != nil {
		return syscall.ESTALE
	}
	defer s.Done()
	name, rel := splitRouterPath(p)
	if co != name || valid != nil && !valid(life) || rf != nil && (rf.co != co || rf.life.retired.Load()) {
		return syscall.ESTALE
	}
	var opened billy.File
	if rf != nil && rf.gen == s.Gen {
		opened = rf.file
	}
	err = s.FS.SyncFile(rel, entry, opened)
	if valid == nil && f == nil && errors.Is(err, syscall.EISDIR) {
		return s.FS.SyncDir(rel, entry)
	}
	return err
}

// OpenMmapBacking resolves the descriptor, not a possibly reused caller-supplied path.
func (b *SHMBackend) OpenMmapBacking(f billy.File, exportPath string, writable bool) (hostFile *os.File, upperRel string, checkoutName string, slot uint16, isUpperRW bool, err error) {
	rf, ok := f.(*routerFile)
	if !ok || rf.router.routerState != b.rt.routerState {
		err = syscall.EBADF
		return
	}
	// A file opened for writing alone may lend a writable descriptor (fcopyfile
	// writes through one), never a readable one.
	flag := os.O_RDONLY
	if writable {
		flag = rf.flags & (os.O_WRONLY | os.O_RDWR)
	}
	if !writable && rf.flags&os.O_WRONLY != 0 || writable && flag == os.O_RDONLY {
		err = syscall.EACCES
		return
	}
	err = rf.inspect(func(s *checkout.Session, rel string, opened billy.File) error {
		checkoutName = rf.co
		slot, _ = s.Slot()
		var upper bool
		var e error
		hostFile, upperRel, upper, e = s.FS.OpenMappedFile(rel, opened, flag)
		isUpperRW = upper && writable
		return e
	})
	return
}

// ResolveExecPath returns a usable host path or the mode for materializing an executable.
func (b *SHMBackend) ResolveExecPath(exportPath string) (string, bool, os.FileMode, error) {
	co, rel := splitRouterPath(exportPath)
	if co == "" {
		return "", false, os.ModeDir, syscall.EISDIR
	}
	if marker(co, rel) {
		return "", false, 0, syscall.EACCES
	}
	var s checkout.Session
	if err := b.rt.enter(co, "exec", exportPath, &s); err != nil {
		return "", false, 0, err
	}
	defer s.Done()
	return s.FS.HostExecPath(rel)
}

// SetWriteBarrier registers the shared-memory writer and returns its cancellation.
func (b *SHMBackend) SetWriteBarrier(fn func(context.Context) (func(), error)) func() {
	return b.rt.reg.AddWriteBarrier(b.rt.barrierOwner, fn)
}

// RefreshUpperStat publishes an external mapped write to stat and other frontends.
func (b *SHMBackend) RefreshUpperStat(co, rel string) {
	var s checkout.Session
	if err := b.rt.enter(co, "msync", rel, &s); err != nil {
		return
	}
	defer s.Done()
	if err := s.FS.RefreshUpperStat(rel); err != nil {
		return
	}
	s.Touch()
	slot, _ := s.Slot()
	p := path.Join(co, overlay.Clean(rel))
	b.rt.notifyMutate(slot, p, MutateData)
	if b.recalls.active() {
		if info, err := s.FS.Lstat(rel); err == nil {
			if id := b.rt.entryID(co, info); id != 0 {
				b.recalls.notify(Recall{First: id, Last: id, Path: p})
			}
		}
	}
}
