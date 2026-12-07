package overlay

import (
	"errors"
	"os"
	"path"
	"path/filepath"
	"syscall"

	"github.com/go-git/go-billy/v5"
	"github.com/stencil-hq/ovnfs/internal/durable"
	"github.com/stencil-hq/ovnfs/internal/hostfile"
	"github.com/stencil-hq/ovnfs/internal/ident"
)

// SyncFile makes a regular file's data and namespace durable. name is the
// last known path of id, and opened may be a descriptor in this overlay.
// Unlike handle Sync, this always spills a memory file, without affecting
// other files in the overlay or copying up an unchanged lower file.
func (f *FS) SyncFile(name string, id ident.ID, opened billy.File) error {
	p := Clean(name)
	f.await(p)
	err := f.rlockPaths(p)
	var src source
	if err == nil {
		p, src, err = f.syncSource(p, id)
	}
	for err == nil {
		if f.files[p] != nil {
			f.mu.RUnlock()
			if p, err = f.spillForSync(p, id); err != nil {
				return err
			}
		} else if op := f.busy(p); op != nil {
			// The entry moved to a name a host operation is changing.
			f.mu.RUnlock()
			f.mu.Lock()
			err = f.waitOp(op)
			f.mu.Unlock()
			if err != nil {
				return err
			}
		} else {
			break
		}
		if err = f.rlockPaths(p); err == nil {
			p, src, err = f.syncSource(p, id)
		}
	}
	defer f.mu.RUnlock()
	if err != nil {
		return err
	}
	if src.upper {
		// The directories synced below carry the times the index shows.
		if err := f.settleAncestors(p); err != nil {
			return err
		}
		var h *file
		switch v := opened.(type) {
		case *file:
			h = v
		case *memHandle:
			h = v.disk
		}
		var fd *os.File
		if h != nil && h.fs == f && h.id == id {
			fd = h.File
		}
		return syncHostFile(f.upper, p, fd)
	}
	if src.layer != nil {
		return src.layer.Content(src.path, func(_, blob string) error {
			if blob != "" {
				// A completed snapshot may still live in an unsynced pack.
				return src.layer.blobs.SyncBlob(blob)
			}
			return syncHostFile(src.layer.dir, src.path, nil)
		})
	}
	return nil // The bottom received no writes.
}

// SyncDir makes the namespace of directory id durable, including direct
// children not yet on disk. Immutable directories need only their upper
// ancestors synced (a rename may have redirected a tree there).
func (f *FS) SyncDir(name string, id ident.ID) error {
	p := Clean(name)
	f.await(p)
	f.staging.RLock()
	defer f.staging.RUnlock()
	f.mu.Lock()
	defer f.mu.Unlock()
	if err := f.loadIndex(); err != nil {
		return err
	}
	for {
		if err := f.idleOps(p); err != nil {
			return err
		}
		at, _, info, err := f.syncEntry(p, id)
		if err != nil {
			return err
		}
		if !info.IsDir() {
			return syscall.ENOTDIR
		}
		if at != p {
			p = at
			continue
		}
		if f.upper == "" {
			return nil
		}
		if len(f.files) != 0 {
			for n := range f.index.children[p] {
				child := path.Join(p, n)
				if m := f.files[child]; m != nil {
					if err := f.spillAs(m, child); err != nil {
						return err
					}
				}
			}
			if f.queuedOn(p) != nil {
				continue // spilled aliases must reach the host before fsync
			}
		}
		break
	}
	for p != "" && f.index.entries[p].Kind != KindDir {
		p = parent(p)
	}
	if _, ok := f.unsettled[p]; ok {
		if err := f.settleDir(p, f.up(p)); err != nil {
			return err
		}
	}
	if err := f.settleAncestors(p); err != nil {
		return err
	}
	if err := syncIdentityTable(f.upper); err != nil {
		return err
	}
	return syncHostDirs(f.upper, p)
}

// syncSource verifies the path hint or finds the current name of a moved
// entry. The caller holds f.mu at least shared.
func (f *FS) syncSource(p string, id ident.ID) (string, source, error) {
	p, src, info, err := f.syncEntry(p, id)
	if err != nil {
		return "", source{}, err
	}
	if info.IsDir() {
		return "", source{}, syscall.EISDIR
	}
	if !info.Mode().IsRegular() {
		return "", source{}, syscall.EINVAL
	}
	return p, src, nil
}

func (f *FS) syncEntry(p string, id ident.ID) (string, source, os.FileInfo, error) {
	src, info, err := f.lookupRead(p)
	if err != nil && !missing(err) {
		return "", source{}, nil, err
	}
	if err != nil || handleID(info) != id {
		var ok bool
		p, ok = f.locate(id)
		if !ok {
			return "", source{}, nil, syscall.ESTALE
		}
		src, info, err = f.lookupRead(p)
	}
	return p, src, info, err
}

// spillForSync takes the exclusive lock only for the spill, not for the
// host sync. Recheck the identity since the name may have moved meanwhile.
func (f *FS) spillForSync(p string, id ident.ID) (string, error) {
	err := f.lockPaths(p)
	defer f.mu.Unlock()
	if err != nil {
		return p, err
	}
	p, _, err = f.syncSource(p, id)
	if err == nil {
		if m := f.files[p]; m != nil {
			err = f.spillAs(m, p)
		}
	}
	return p, err
}

func syncHostFile(root, p string, fd *os.File) (err error) {
	if fd == nil {
		host := filepath.Join(root, filepath.FromSlash(p))
		fd, err = hostfile.OpenFile(host, os.O_WRONLY, 0)
		if errors.Is(err, os.ErrPermission) {
			fd, err = hostfile.Open(host)
		}
		if err != nil {
			return err
		}
		defer func() {
			if closeErr := fd.Close(); err == nil {
				err = closeErr
			}
		}()
	}
	if err := syncIdentityTable(root); err != nil {
		return err
	}
	if err := syncHostDirs(root, parent(p)); err != nil {
		return err
	}
	return fd.Sync()
}

func syncIdentityTable(root string) error {
	// Where xattrs are unavailable, the handle's identity lives in a log,
	// not on the data inode. Directory fsync alone does not flush that log.
	table, err := hostfile.OpenFile(filepath.Join(root, tableName), os.O_RDWR, 0)
	if err == nil {
		err = errors.Join(durable.Sync(table), table.Close())
	}
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	return nil
}

// syncHostDirs flushes dir and every ancestor through the parent of the upper.
func syncHostDirs(root, dir string) error {
	for ; ; dir = parent(dir) {
		if err := durable.Dir(filepath.Join(root, filepath.FromSlash(dir))); err != nil {
			return err
		}
		if dir == "" {
			break
		}
	}
	return durable.Dir(filepath.Dir(root))
}
