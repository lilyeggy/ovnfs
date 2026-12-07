//go:build darwin || linux

package shmfs

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"io"
	"os"
	"path"
	"path/filepath"
	"strings"

	"github.com/stencil-hq/ovnfs/export"
	"github.com/stencil-hq/ovnfs/overlay"
	"golang.org/x/sys/unix"
)

// MmapLease tracks sync and cache invalidation for a client's native mapping.
// The overlay independently records the writable handoff for future freezes.
type MmapLease struct {
	original       string
	id, fid, refs  uint64
	slot           uint16
	checkout, root string
	file           *os.File
}

// names resolves the pinned inode in the current upper. A freeze can move
// it with link/unlink, leaving F_GETPATH (or /proc/self/fd) stale.
func (l *MmapLease) names() []string {
	info, err := l.file.Stat()
	if err != nil {
		return nil
	}
	var paths []string
	note := func(p string) bool {
		rel, err := filepath.Rel(l.root, p)
		if err != nil || !filepath.IsLocal(rel) || rel == "." || strings.HasPrefix(rel, overlay.MappedPinsDir+string(filepath.Separator)) {
			return false
		}
		st, err := os.Lstat(p)
		if err != nil || !os.SameFile(info, st) {
			return false
		}
		paths = append(paths, filepath.ToSlash(rel))
		return true
	}
	var a OvnfsAttr
	nativeAttr(&a, info.Sys())
	if a.Nlink == 2 { // one visible name plus the overlay's private pin
		if note(filepath.Join(l.root, l.original)) {
			return paths
		}
		if p, e := export.HostFilePath(l.file); e == nil && note(p) {
			return paths
		}
	}
	filepath.WalkDir(l.root, func(p string, d os.DirEntry, e error) error {
		if e == nil {
			if d.IsDir() {
				if d.Name() == ".wh..wh.work" || d.Name() == overlay.MappedPinsDir {
					return filepath.SkipDir
				}
			} else {
				note(p)
			}
		}
		return nil
	})
	return paths
}

func (s *Server) syncLease(l *MmapLease) error {
	err := l.file.Sync()
	for _, rel := range l.names() {
		s.b.RefreshUpperStat(l.checkout, rel)
		p := path.Join(l.checkout, rel)
		s.ep.BumpFile(l.slot, p)
		s.export.Recall(l.fid, p)
		s.mark(p)
	}
	return err
}
func (s *Server) dropLease(id uint64) error {
	s.leaseMu.Lock()
	l := s.leases[id]
	l.refs--
	last := l.refs == 0
	if last {
		delete(s.leases, id)
	}
	s.leaseMu.Unlock()
	if last {
		err := s.syncLease(l)
		cerr := l.file.Close()
		if err != nil {
			return err
		}
		return cerr
	}
	return nil
}
func (j *session) releaseLeases() {
	for id := range j.mapped {
		j.s.dropLease(id)
	}
}
func (j *session) mmapReq(p []byte) ([]byte, *os.File, error) {
	if len(p) < 40 || uint64(le.Uint32(p[32:]))+40 != uint64(len(p)) {
		return nil, nil, unix.EINVAL
	}
	id, fid := le.Uint64(p[8:]), le.Uint64(p[16:])
	prot, flags := le.Uint32(p[24:]), le.Uint32(p[28:])
	writable := prot&unix.PROT_WRITE != 0 && flags&unix.MAP_SHARED != 0
	var o *ofd
	var err error
	name := string(p[40:])
	if id != 0 {
		o, err = j.acquire(id)
		if err != nil {
			return nil, nil, err
		}
		defer j.s.ofds.drop(id, 1)
		// fcopyfile can borrow an O_WRONLY host descriptor; the kernel
		// rejects shared writable mmap on that same descriptor.
		oflags := o.flags.Load()
		if acc := oflags & oAccess; oflags&oPath != 0 || writable && acc == oRDOnly || !writable && acc == oWROnly {
			return nil, nil, unix.EACCES
		}
		if !o.mode.IsRegular() {
			return nil, nil, unix.ENODEV
		}
		name = o.path
		fid = o.fid
	} else {
		if writable {
			return nil, nil, unix.EACCES
		}
		name, err = j.address(0, fid, name)
		if err != nil {
			return nil, nil, err
		}
	}
	var release func()
	if writable {
		release, err = j.s.admit(j.ctx, true)
		if err != nil {
			return nil, nil, err
		}
		defer j.s.leave(release)
	} else {
		if err = j.s.observe(j.ctx); err != nil {
			return nil, nil, err
		}
		defer j.s.allow()
	}
	a, err := j.attr(name, o, true)
	if err != nil {
		return nil, nil, err
	}
	f := o
	if f == nil {
		file, err := j.openChecked(name, os.O_RDONLY)
		if err != nil {
			return nil, nil, err
		}
		defer file.Close()
		f = &ofd{file: file, fid: a.Ino}
	}
	host, rel, co, slot, rw, err := j.s.b.OpenMmapBacking(f.file, name, writable)
	if errors.Is(err, overlay.ErrNeedMaterialize) && !writable {
		var p string
		p, err = j.cachedMaterial("blobs", a, io.NewSectionReader(f.file, 0, int64(a.Size)), 0400)
		if err == nil {
			host, err = os.Open(p)
		}
	}
	if err != nil {
		return nil, nil, err
	}
	if rw != writable {
		host.Close()
		return nil, nil, unix.EACCES
	}
	rep := make([]byte, 152)
	le.PutUint32(rep[4:], mmapBackingRO)
	le.PutUint64(rep[16:], a.Size)
	put(rep[24:], &a)
	if rw {
		real, err := export.HostFilePath(host)
		if err != nil {
			host.Close()
			return nil, nil, err
		}
		suffix := string(os.PathSeparator) + filepath.FromSlash(rel)
		root, ok := strings.CutSuffix(real, suffix)
		if !ok || rel == "" {
			host.Close()
			return nil, nil, unix.ESTALE
		}
		fd, err := unix.FcntlInt(host.Fd(), unix.F_DUPFD_CLOEXEC, 0)
		if err != nil {
			host.Close()
			return nil, nil, err
		}
		l := &MmapLease{id: j.s.ids.Add(1), refs: 1, slot: slot, checkout: co, root: root, original: rel, file: os.NewFile(uintptr(fd), real), fid: f.fid}
		j.s.leaseMu.Lock()
		j.s.leases[l.id] = l
		j.mapped[l.id] = true
		j.s.leaseMu.Unlock()
		le.PutUint32(rep[4:], mmapBackingUpperRW)
		le.PutUint64(rep[8:], l.id)
	}
	return rep, host, nil
}
func (j *session) handoff(op uint16, p []byte) ([]byte, *os.File) {
	switch op {
	case ctrlGetMmap:
		defer j.s.mmapTimer.Since(j.s.mmapTimer.Start())
		rep, f, err := j.mmapReq(p)
		if err != nil {
			return response(152, err), nil
		}
		return rep, f
	case ctrlMmapSync, ctrlMmapRelease:
		if (op == ctrlMmapSync && len(p) != 32) || (op == ctrlMmapRelease && len(p) != 16) {
			return response(8, unix.EINVAL), nil
		}
		id := le.Uint64(p[8:])
		if !j.mapped[id] {
			return response(8, unix.EBADF), nil
		}
		if op == ctrlMmapRelease {
			delete(j.mapped, id)
			return response(8, j.s.dropLease(id)), nil
		}
		j.s.leaseMu.Lock()
		l := j.s.leases[id]
		j.s.leaseMu.Unlock()
		return response(8, j.s.syncLease(l)), nil
	case ctrlExec:
		if err := j.s.observe(j.ctx); err != nil {
			return response(8, err), nil
		}
		defer j.s.allow()
		defer j.s.execTimer.Since(j.s.execTimer.Start())
		if len(p) < 32 || uint64(le.Uint32(p[28:]))+32 != uint64(len(p)) {
			return response(8, unix.EINVAL), nil
		}
		var real, name string
		var host bool
		var err error
		if id := le.Uint64(p[8:]); id != 0 {
			o, e := j.acquire(id)
			if e != nil {
				return response(8, e), nil
			}
			defer j.s.ofds.drop(id, 1)
			a, e := j.attr(o.path, o, true)
			if e != nil {
				return response(8, e), nil
			}
			if !regular(a) || a.Mode&0111 == 0 || o.file == nil {
				return response(8, unix.EACCES), nil
			}
			real, err = j.cachedMaterial("exec", a, io.NewSectionReader(o.file, 0, int64(a.Size)), 0500)
			host = true
		} else {
			name, err = j.address(le.Uint64(p[8:]), le.Uint64(p[16:]), string(p[32:]))
			if err == nil {
				name, err = j.realpath(name)
				if err == nil {
					real, host, _, err = j.s.b.ResolveExecPath(name)
				}
			}
		}
		if err != nil {
			return response(8, err), nil
		}
		if !host {
			a, e := j.attr(name, nil, true)
			if e != nil {
				return response(8, e), nil
			}
			f, err := j.openChecked(name, os.O_RDONLY)
			if err != nil {
				return response(8, err), nil
			}
			defer f.Close()
			real, err = j.cachedMaterial("exec", a, f, 0500)
			if err != nil {
				return response(8, err), nil
			}
		}
		var f *os.File
		if le.Uint32(p[24:])&1 != 0 {
			f, err = os.Open(real)
			if err != nil {
				return response(8, err), nil
			}
		}
		rep := make([]byte, 8+len(real))
		le.PutUint32(rep[4:], uint32(copy(rep[8:], real)))
		return rep, f
	}
	return response(8, unix.ENOSYS), nil
}
func (s *Server) materialize(sub string, src io.Reader, mode os.FileMode) (string, error) {
	dir := filepath.Join(s.dir, sub)
	if err := os.MkdirAll(dir, 0700); err != nil {
		return "", err
	}
	f, err := os.CreateTemp(dir, ".materialize-*")
	if err != nil {
		return "", err
	}
	tmp := f.Name()
	defer os.Remove(tmp)
	h := sha256.New()
	_, err = io.Copy(io.MultiWriter(f, h), src)
	if err == nil {
		err = f.Chmod(mode)
	}
	cerr := f.Close()
	if err != nil {
		return "", err
	}
	if cerr != nil {
		return "", cerr
	}
	out := filepath.Join(dir, hex.EncodeToString(h.Sum(nil)))
	if err = os.Link(tmp, out); err != nil && !errors.Is(err, os.ErrExist) {
		return "", err
	}
	return out, nil
}

// Executing processes and existing mappings pin their vnodes independently of cache names.
func (s *Server) cleanMaterialized() {
	for _, sub := range [...]string{"exec", "blobs"} {
		dir := filepath.Join(s.dir, sub)
		entries, err := os.ReadDir(dir)
		if err != nil {
			continue
		}
		for _, e := range entries {
			name := e.Name()
			if !e.Type().IsRegular() || len(name) != sha256.Size*2 {
				continue
			}
			if _, err := hex.DecodeString(name); err == nil {
				if err = os.Remove(filepath.Join(dir, name)); err != nil && s.opts.Logf != nil {
					s.opts.Logf("shmfs: remove materialization: %v", err)
				}
			}
		}
	}
}

// materialKey includes the pre-read epoch: a concurrent mutation can invalidate
// a copy but cannot make later callers reuse it for the post-write generation.
type materialKey struct {
	id, epoch uint64
	life      uint32
	mode      os.FileMode
}
type materialWait struct {
	done chan struct{}
	path string
	err  error
}

func (j *session) cachedMaterial(sub string, a OvnfsAttr, src io.Reader, mode os.FileMode) (string, error) {
	s := j.s
	k := materialKey{a.Ino, a.SlotAnyEpoch, a.CheckoutLife, mode}
	s.materialMu.Lock()
	if p := s.materialCache[k]; p != "" {
		s.materialMu.Unlock()
		return p, nil
	}
	if wait := s.materializing[k]; wait != nil {
		s.materialMu.Unlock()
		select {
		case <-wait.done:
			return wait.path, wait.err
		case <-j.ctx.Done():
			return "", j.ctx.Err()
		}
	}
	if s.materializing == nil {
		s.materializing = make(map[materialKey]*materialWait)
		s.materialCache = make(map[materialKey]string)
	}
	w := &materialWait{done: make(chan struct{})}
	s.materializing[k] = w
	s.materialMu.Unlock()
	p, err := s.materialize(sub, src, mode)
	s.materialMu.Lock()
	delete(s.materializing, k)
	if err == nil {
		if len(s.materialCache) >= 4096 {
			clear(s.materialCache)
		}
		s.materialCache[k] = p
	}
	w.path, w.err = p, err
	close(w.done)
	s.materialMu.Unlock()
	return p, err
}
